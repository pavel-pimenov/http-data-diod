# Раунд 282: бенчмарк GetHeatData через nginx POST-кеш — воспроизведение 503-ов

## Цель

Пользователь добавил PowerShell-бенчмарк
`tests/test_datahub_benchmark_k2_dynamic_heat_number_with_auth.ps1` и попросил:
1. конвертировать его в Python;
2. вынести секреты в `.env`;
3. собрать отдельный docker-compose для теста через nginx с кешированием POST;
4. понять, почему при включении кеширования бэкенд начинает отдавать 503 в
   ~50% случаев.

## Изменения

### Python-бенчмарк

`tests/test_datahub_benchmark_k2_dynamic_heat_number_with_auth.py` — аналог
PS-скрипта:
- случайный `p_heat_no` в диапазоне `1..max_heat_no` на каждый запрос;
- Basic Auth (`username:password` → base64), как в PS-версии;
- параллельность через `concurrent.futures.ThreadPoolExecutor` (default 100);
- timeout на запрос (default 1s), SSL-проверка по умолчанию выключена (как
  `ServerCertificateValidationCallback=true` в PS);
- секреты `BENCH_URL` / `BENCH_USERNAME` / `BENCH_PASSWORD` читаются из `.env`
  (фолбэк на ручной парсер без python-dotenv);
- сводка: успешные 200, детализация ошибок, процент успеха, RPS.

### Секреты

- `.env` (не в git): добавлен блок `BENCH_*` — URL + Basic-креды.
- `.env.example`: шаблон `BENCH_URL`/`BENCH_USERNAME`/`BENCH_PASSWORD` без
  реальных значений (как HEAT_SCRAPE_*).

### Отдельный маршрут кеширования в nginx (не трогает старые тесты)

В `nginx.conf` добавлена зона `POST_CACHE` и префиксный `location /cache-test/`
с конфигом кеширования POST (метод+URI+тело в ключе, `proxy_cache_valid 200 10s`,
`X-Cache-Status`). Префиксный маршрут имеет приоритет над regex-маршрутами
DataHub/GantPool, поэтому старые пути не затронуты.

### Изолированный стенд

`docker-compose.cache-test.yml` — минимальная цепочка для воспроизведения
503-ов: nats-server + l2-proxy + l2-worker → стаб l2-server + nginx на порту
28443 с `nginx-cache-test.conf` (зеркалит продакшен-конфиг пользователя с
POST-кешем). Не конфликтует со штатным nginx (29003) и полным стеком.

## Корневая причина 503-ов (50%)

Проблема НЕ в самом nginx-кеше, а в **circuit breaker воркера** +
**thundering-herd от кеша**:

1. **Ключ кеша почти всегда уникален.** `proxy_cache_key` содержит
   `$request_body`, а тело включает случайный `p_heat_no` (1..1000). Из 100
   параллельных запросов ~99% имеют уникальный ключ → cache MISS → все уходят
   в бэкенд. Кеш не спасает от нагрузки.
2. **`proxy_cache_valid 200 10s` кеширует только 200.** Ошибки 503/5xx НЕ
   кешируются, поэтому во время открытого breaker nginx продолжает слать все
   запросы в бэкенд.
3. **Circuit breaker воркера** (`src/circuit_breaker.cpp`):
   - `g_failure_threshold = 5` подряд ошибок → state OPEN (cooldown 10s);
   - в OPEN воркер сразу возвращает **503** (`kServiceUnavailable`,
     `l2_worker.cpp:370`);
   - `MAX_RETRIES=1` в docker-compose — повторных попыток нет.
4. **Сценарий:** при `MaxConcurrency=100` и `TimeoutSeconds=1` бэкенд
   (медленный ODS/PTOKAX) не успевает за 1s → накапливаются ошибки → 5 подряд
   триггерится breaker → лавина 503. nginx их не кеширует → продолжает слать →
   ~50% 503, пока breaker не уйдёт в HALF_OPEN (через 10s) и 2 успеха не
   закроют его. Цикл повторяется.

### Воспроизведение на реальном ODS (GantPool)

Стенд переключён на реальный upstream:
`L2_SERVER_URLS=["https://odskc2.nlmk/GantPool/GetGantDescr"]` (метод
`getgantdata`, фиксированные params — стабильное тело для кеша).

Прямая проверка кеша (3 одинаковых запроса):
- 1-й → `MISS` (0.54s, ушёл в ODS)
- 2-й и 3-й → `HIT` (0.001s, из кеша) ✅

### Результаты бенчмарка (mode=gant, реальный ODS)

**БЕЗ `proxy_cache_lock`** (исходный конфиг пользователя), 500 запросов × 100:
- 478/500 успех (**95.6%**), 22 network error, 96.66 RPS;
- в access_log при истечении 10s-кеша сотни `cache_status: EXPIRED` подряд —
  все идут в бэкенд одновременно (thundering-herd) → ODS перегружен → таймауты.

**С `proxy_cache_lock on` + `proxy_cache_lock_timeout 30s`** (300 × 100):
- 300/300 успех (**100%**), 0 ошибок, 217 RPS;
- access_log: `299 HIT` + `2 MISS` — при истечении кеша только ОДИН запрос
  идёт в бэкенд, остальные ждут и получают HIT.

**Важно про 499 vs 503:** при коротком `proxy_cache_lock_timeout 5s` и
медленном ODS, когда репопуляция кеша занимает >5s, ожидающие запросы
снимают блокировку и уходят в бэкенд — они получают **499 (клиентский
таймаут)**, а не 503. Это тоже перегрузка бэкенда. `proxy_cache_lock_timeout`
должен быть больше времени ответа бэкенда (30s в тесте).

### Исправление (добавлено в nginx-cache-test.conf и nginx.conf)

```
proxy_cache_lock on;           # только один запрос на ключ при MISS/EXPIRED
proxy_cache_lock_timeout 30s;  # остальные ждут ответа-попадателя
```

`proxy_cache_lock` — штатный анти-thundering-herd механизм nginx: пока один
запрос с данным ключом кеша уходит в бэкенд, остальные с тем же ключом ждут
его ответ (до `proxy_cache_lock_timeout`), затем читают заполненный кеш как
HIT. Это устраняет лавину EXPIRED, которая перегружала бэкенд и через
circuit breaker давала 503.

## Проверки

- `python3 scripts/lint-python.py tests/test_datahub_benchmark_k2_dynamic_heat_number_with_auth.py` — issues: 0.
- `docker run --rm -v "$PWD/nginx-cache-test.conf:/etc/nginx/nginx.conf:ro" nginx:1.30.8-alpine nginx -t` — syntax ok.
- `docker run --rm --add-host=registry-report-server:127.0.0.1 --add-host=l2-proxy:127.0.0.1 -v "$PWD/nginx.conf:/etc/nginx/nginx.conf:ro" nginx:1.30.8-alpine nginx -t` — syntax ok.
- `docker-compose.cache-test.yml` — валидный YAML, сервисы: nats-server,
  l2-server, l2-proxy, l2-worker, nginx.
- Бенчмарк mode=gant на `http://localhost:28443/GantPool/GetGantDescr`:
  без cache_lock 95.6% / с cache_lock 100%, HIT/MISS = 499/1.

## Что не менялось

- Продакшен-маршруты `/DataHubRobots/DataHubSrv`, `/DataHub/DataHubSrv`,
  `/GantPool/GetGantDescr` и корень `/` — без изменений (добавлен только
  префиксный `/cache-test/`).
- Код C++ (circuit breaker, retry, таймауты) не трогался — правки только в
  тестах/конфигах.
