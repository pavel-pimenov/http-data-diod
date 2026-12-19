# Схема сетевых взаимодействий сервисов http-data-diod

## Транспорт сообщений

Система использует **NATS** для обмена сообщениями между `l2-proxy` и `l2-worker`:

- `l2-proxy` отправляет запрос в `nats-server`
- `l2-worker` подписан на NATS subject и получает запрос
- `l2-worker` отвечает через NATS request/reply
- `l2-proxy` получает ответ и возвращает его клиенту

---

## Сетевая схема с разделением сегментов

```mermaid
flowchart LR
    %% Корпоративная сеть
    subgraph CORP ["Корпоративная сеть"]
        user[Пользователь/Сервис]
    end

    %% DMZ зона
    subgraph DMZ ["DMZ"]
        nginx[nginx]
        proxy[l2-proxy]
        nats[nats-server]
    end

    %% Технологический сегмент l2
    subgraph L2_NET ["Технологический сегмент (l2)"]
        worker[l2-worker]
    end

    %% Сегмент ODS (DataHub/GantPool)
    subgraph ODS_NET ["ОДС КЦ-1/2"]
        datahub-gantpool[DataHub-GantPool]
    end

    %% Сегмент баз данных (HTTP DB Gateway)
    subgraph DB_NET ["Сегмент СУБД (HTTP DB Gateway)"]
        postgres[postgres 17]
        oracle[oracle-xe 21c<br/>profile: oracle]
    end

    %% Основной клиентский маршрут
    user -- "HTTPS →443" --> nginx
    nginx -- "HTTP" --> proxy
    worker -- "HTTPS 8181" --> datahub-gantpool

    %% Messaging
    proxy -- "NATS TCP 4222" --> nats
    worker -- "NATS TCP 4222" --> nats

    %% HTTP DB Gateway: воркер держит пулы соединений с СУБД
    worker -- "libpq 5432" --> postgres
    worker -- "ODPI-C 1521" --> oracle
```

**Обозначения:**  
- Направление стрелки: всегда КЛИЕНТ 👉 СЕРВЕР.
- Надписи на стрелках = используемый протокол и порт.

---

## Визуальная схема взаимодействий

```mermaid
flowchart TD
    user[Пользователь/Сервис]
    nginx[nginx]
    proxy[l2-proxy]
    worker[l2-worker]
    nats[nats-server]
    nginxExporter[nginx-exporter]
    natsExporter[nats-exporter]
    vmagent[vmagent]
    victoriaMetrics[victoria-metrics]
    vmalert[vmalert]
    jaeger[jaeger]
    datahub-gantpool[DataHub-GantPool]
    server[l2-server]
    postgres[postgres 17]
    oracle[oracle-xe 21c]
    glitchtip[glitchtip]
    glitchtipDb[glitchtip-db]
    grafana[grafana]
    perses[perses]
    swaggerUi[swagger-ui]
    natsGui[nats-gui]

    user -- "HTTPS 443" --> nginx
    nginx -- "HTTP" --> proxy
    proxy -- "HTTP" --> server
    worker -- "HTTP" --> server

    proxy -- "NATS TCP 4222" --> nats
    worker -- "NATS TCP 4222" --> nats

    subgraph DBGATE ["HTTP DB Gateway (NATS subject service.db.query, queue group db_workers)"]
        worker -- "libpq 5432" --> postgres
        worker -- "ODPI-C 1521 (profile databases)" --> oracle
    end

    subgraph ODS_SEG ["ОДС КЦ-1/2"]
        worker -- "HTTPS 8181" --> datahub-gantpool
    end

    nginxExporter -- "metrics" --> nginx
    natsExporter -- "HTTP 8222 / metrics" --> nats

    vmagent -- "scrape 19090" --> proxy
    vmagent -- "scrape 19092" --> server
    vmagent -- "scrape 19091" --> worker
    vmagent -- "scrape 9113" --> nginxExporter
    vmagent -- "scrape 7778" --> natsExporter
    vmagent -- "remoteWrite" --> victoriaMetrics

    victoriaMetrics -- "read/query" --> grafana
    victoriaMetrics -- "read/query" --> perses
    victoriaMetrics -- "remoteRead" --> vmalert
    vmalert -- "alerts" --> victoriaMetrics

    glitchtip -- "Sentry-compatible DSN" --> proxy
    glitchtip -- "Sentry-compatible DSN" --> worker
    glitchtip -- "SQL 5432" --> glitchtipDb

    natsGui -- "HTTP 8222" --> nats
    swaggerUi -- "HTTP DB Gateway spec" --> nginx

    proxy -- "tracing" --> jaeger
    worker -- "tracing" --> jaeger
    server -- "tracing" --> jaeger
```

---

## Путь доставки запросов между proxy и worker

```text
client -> nginx -> l2-proxy -> NATS -> l2-worker -> DataHub/GantPool
client <- nginx <- l2-proxy <- NATS <- l2-worker <- DataHub/GantPool

HTTP DB Gateway (read-only SQL over NATS):
client -> nginx -> l2-proxy -> NATS (service.db.query) -> l2-worker -> PostgreSQL / Oracle
client <- nginx <- l2-proxy <- NATS (service.db.query) <- l2-worker <- PostgreSQL / Oracle
```

Особенности:
- ближе к классическому messaging/request-reply
- меньше логики хрнения промежуточного состояния в proxy/worker
- проще строить лёгкий messaging-only контур
- хорошо подходит для событийной и message-driven архитектуры
- требует корректной настройки subject/request-reply semantics и доступности messaging-сервера

---

## Здоровье стека и диска

`./health-check.sh all` проверяет не только прикладные сервисы, но и
наблюдаемость: `victoria-metrics`, `vmagent`, `vmalert`, `nats-server`,
`nats-exporter`, `perses`, плюс свободное место на диске. При падении
`victoria-metrics`/`vmagent`/`vmalert`/`nats-server` выполняется попытка
рестарта (включая остановленные контейнеры), `perses` и `nats-exporter`
считаются некритичными.

```bash
./health-check.sh all        # всё, включая метрики и диск
./health-check.sh metrics    # только VictoriaMetrics/vmagent/vmalert/NATS/Perses
./health-check.sh disk       # только свободное место
```

Порог диска: предупреждение ниже `DISK_WARN_MB` (по умолчанию 2048 МБ),
ошибка ниже `DISK_CRIT_MB` (1024 МБ). Причина появления проверки — инцидент
2026-10-27: VictoriaMetrics упал с `no space left on device` и оставался
мёртвым ~43 часа, пока `docker ps` показывал `Up (healthy)`.

## Внешний сторож: cron + лимиты логов

`health-check.sh` — это проверка, а не сторож: без регулярного запуска она не
работает, а `vmalert` не может сообщить о падении VictoriaMetrics, потому что
сам спрашивает тот же VictoriaMetrics. Поэтому проверка ставится в **пользовательский
crontab** (sudo на хосте нет):

```bash
./scripts/install-health-cron.sh            # поставить/обновить (идемпотентно)
./scripts/install-health-cron.sh --print    # показать строку crontab
./scripts/install-health-cron.sh --status   # стоит ли + последние строки лога
./scripts/install-health-cron.sh --remove   # снять
```

По умолчанию — каждые 15 минут `./health-check.sh all 2`, лог
`/tmp/http-data-diod-health.log` (усекается при превышении 1 МиБ), `flock -n`
не даёт прогонам наслаиваться. Параметры переопределяются переменными
`HEALTH_CRON_INTERVAL`, `HEALTH_CRON_LOG`, `HEALTH_CRON_RETRIES`,
`HEALTH_CRON_MAX_LOG`, `HEALTH_CRON_LOCK`.

Вторая часть раунда — лимиты логов Docker: у всех долгоживущих сервисов
`docker-compose.yml` теперь общий якорь `x-logging` (`json-file`, `20m` × `5`,
то есть не более ~100 МБ на контейнер). Раньше лимит был только у
`l2-proxy`/`l2-worker`/`l2-server`, а логи `nats-server`, `nginx`, `jaeger`,
`victoria-metrics` и остальных росли без ограничения — это один из путей к
`no space left on device`.

---

## Практическая рекомендация

Текущая реализация и деплой-конфигурация ориентированы на **NATS-only** сценарий.  
Все упоминания ранее использовавшегося Redis/Valkey пути удалены из актуальной документации и конфигурации.

---

## HTTP DB Gateway (шлюз к базам данных)

`l2-proxy` и `l2-worker` реализуют опциональный **HTTP DB Gateway**: SQL-запросы (read-only) к СУБД проксируются через тот же NATS-транспорт, что и основной трафик, но по отдельному subject `service.db.query` (queue group `db_workers`). Воркер держит пулы соединений с СУБД и исполняет запросы, не затрагивая основной HTTP-маршрут к DataHub/GantPool.

Поддерживаемые СУБД:

| Драйвер | Образ / протокол | Статус по умолчанию | Включение |
|---|---|---|---|
| PostgreSQL | `postgres:17.12-alpine`, libpq, порт 5432 | **включён** драйвер (`DB_POSTGRES_ENABLED=true`), сервис не стартует | profile `databases` или внешний `DB_POSTGRES_HOST` |
| Oracle | `gvenzl/oracle-xe:21.3.0-slim`, ODPI-C / OCI client (из XE-образа, встроен в общий `runtime-base`), порт 1521 | **отключён** (`DB_ORACLE_ENABLED=false`) | profile `databases` + `DB_ORACLE_ENABLED=true` |

Весь шлюз включается/выключается флагом `DB_QUERY_ENABLED` (default `true`). Подробный пример с командами и выводом — в `docs/http-db-gate-example.md`.

СУБД (`postgres`, `oracle`) вынесены в compose-profile `databases` и по умолчанию не
поднимаются вместе со стеком — они обычно живут на выделенном узле-БД. Там они
стартуют через `docker compose --profile databases up -d`, а воркер на
прикладном узле ходит к ним по адресам из `DB_POSTGRES_HOST` / `DB_ORACLE_HOST`
(см. `.env.example`). Если СУБД нужны на том же хосте, достаточно добавить
профиль при старте: `docker compose --profile databases up -d`.
Oracle OCI-клиент встроен в общий `runtime-base`, поэтому Oracle доступен
всем режимам единого бинарника (proxy/worker/server) без отдельного таргета;
`runtime-db` сохранён как алиас `runtime` для обратной совместимости.

Ключевые переменные окружения см. в `docker-compose.yml` (`DB_QUERY_*`, `DB_POSTGRES_*`, `DB_ORACLE_*`); метрики воркера по шлюзу эмитируются через `l2_worker_*` (см. дашборд `L2 Воркер`).

### l2-db-spider — опрос баз по расписанию

> **Отключено.** Сервисы `l2-db-spider` и `l2-spider-ai` закомментированы в `docker-compose.yml` — робот больше не сканирует базы. Этот функционал планируется вынести в отдельный проект. Определения сервисов сохранены в compose (закомментированы) для последующего переноса.

Отдельный сервис `l2-db-spider` (режим `MODE=l2-db-spider`, тот же бинарник) опрашивает базы данных произвольными read-only `SELECT`-запросами и пишет результат в JSON-файлы на диске — **по одному файлу `<db>_<query>.json` на каждый запрос**. В отличие от HTTP DB Gateway, spider **не принимает клиентских запросов** — он работает по собственному расписанию (`DB_SPIDER_INTERVAL_SECONDS`, по умолчанию 24 часа) и выполняет полный опрос сразу при старте. Ручной запуск — перезапуск контейнера (`docker restart l2-db-spider`), что исключает риск DoS-атаки с частыми запросами к СУБД. Клиенты читают готовые JSON-файлы.

- Конфиг — **INI-файл** `spider-config.ini` (путь через `DB_SPIDER_CONFIG_FILE`, монтируется в контейнер read-only). Структура:
  - `[spider]` — глобальные настройки (`interval_seconds`, `output_dir`);
  - `[db:<имя>]` — коннект к базе (`driver`, `host`, `port`, `service`/`database`, `user`, `password`, `pool_min`, `pool_max`);
  - `[query:<имя>]` — запрос (`db=<имя базы>`, `sql`, `timeout_ms`, `max_rows`); привязывается к базе через `db=`.
- Пример (`spider-config.ini`) — 3 базы (ccm2/ccm4/ccm5), общий пользователь
  `l2common`, выгрузка shared pool, таблспейсов и размеров таблиц. Пароль не
  хранится в файле — подставляется из env `DB_SPIDER_PASSWORD` через
  placeholder `%DB_SPIDER_PASSWORD%`:
  ```ini
  [db:ccm2]
  driver = oracle
  host = ccm2.nlmk
  port = 1521
  service = ccm2.nlmk
  user = l2common
  password = %DB_SPIDER_PASSWORD%
  pool_min = 1
  pool_max = 2

  [query:ccm2_shared_pool]
  name = shared_pool
  db = ccm2
  sql = SELECT name, SUM(bytes) AS bytes FROM v$sgastat GROUP BY name ORDER BY bytes DESC
  timeout_ms = 5000
  max_rows = 500

  [query:ccm2_tablespaces]
  name = tablespaces
  db = ccm2
  sql = SELECT ts.name AS tablespace_name, COALESCE(SUM(df.bytes),0) AS bytes FROM v$tablespace ts LEFT JOIN v$datafile df ON df.ts# = ts.ts# GROUP BY ts.name ORDER BY bytes DESC
  timeout_ms = 10000
  max_rows = 1000

  [query:ccm2_table_sizes]
  name = table_sizes
  db = ccm2
  sql = SELECT segment_name, segment_type, SUM(bytes) AS bytes FROM user_segments GROUP BY segment_name, segment_type ORDER BY bytes DESC
  timeout_ms = 15000
  max_rows = 5000
  ```
  Имена секций запросов должны быть уникальны (префикс `<база>_<имя>`), а реальное
  имя запроса (для файла `<db>_<query>.json`) задаётся через `name=`.
- Каждый запрос пишется в файл `<output_dir>/<db>_<query>.json` с метаданными:
  ```json
  {"generated_at": 1750000000000000, "db": "ccm3t", "query": "shared_pool",
   "status": "ok", "result": {"columns": [...], "rows": [...]}}
  ```
  `result` содержит только данные запроса (`columns` + `rows`), без служебных полей ответа БД-шлюза.
- Переиспользует те же пулы соединений и executor'ы, что и HTTP DB Gateway (ODPI-C для Oracle, libpq для PostgreSQL); Oracle-клиент встроен в общий `runtime-base`.
- Результат пишется в `DB_SPIDER_OUTPUT_DIR` (по умолчанию `/spider`, монтируется в `./spider-output` на хосте).
- Метрики: `l2_spider_*` (см. каталог метрик и дашборд `L2 DB Spider`), health-эндпоинт на `:19095`, метрики на `:19094`.

### Переменные окружения гейтвея (defaults из docker-compose)

| Переменная | Default | Сервис | Описание |
|---|---|---|---|
| `DB_QUERY_ENABLED` | `true` | proxy, worker | Выключает весь шлюз |
| `DB_QUERY_NATS_SUBJECT` | `service.db.query` | proxy, worker | Subject запросов шлюза |
| `DB_QUERY_NATS_QUEUE_GROUP` | `db_workers` | worker | Queue group |
| `DB_QUERY_NATS_TIMEOUT_MS` | `30000` | proxy, worker | Окно ожидания ответа воркера (504) |
| `DB_QUERY_DEFAULT_TIMEOUT_MS` | `5000` | worker | Дефолтный бюджет исполнения SQL |
| `DB_QUERY_DEFAULT_MAX_ROWS` | `1000` | worker | Дефолтное ограничение строк ответа |
| `DB_POSTGRES_ENABLED` | `true` | proxy, worker | Регистрация драйвера postgres |
| `DB_POSTGRES_HOST`/`PORT`/`DB`/`USER`/`PASSWORD` | `postgres`/`5432`/`app_db`/`app_user`/`app_password` | worker | Подключение к postgres (libpq); `postgres` — имя compose-сервиса, для внешнего узла-БД задайте его адрес |
| `DB_POSTGRES_POOL_MIN` / `DB_POSTGRES_POOL_MAX` | `1` / `5` | worker | Размер пула сессий postgres |
| `DB_ORACLE_ENABLED` | `false` | proxy, worker | Регистрация драйвера oracle (profile `databases`; Oracle-клиент встроен в общий `runtime-base`) |
| `DB_ORACLE_HOST`/`PORT`/`SERVICE`/`USER`/`PASSWORD` | `oracle`/`1521`/`XEPDB1`/`app_user`/`app_password` | worker | Подключение к Oracle (ODPI-C) |
| `DB_ORACLE_POOL_MIN` / `DB_ORACLE_POOL_MAX` | `1` / `5` | worker | Размер пула сессий Oracle |

### Переменные окружения NATS (defaults из docker-compose)

| Переменная | Default | Сервис | Описание |
|---|---|---|---|
| `NATS_HOST` | `nats-server` | proxy, worker | Хост NATS; для внешнего узла-сервера задайте его адрес (например `k2-datahub-dev.k2.ia.nlmk`) |
| `NATS_PORT` | `4222` | proxy, worker | Порт NATS |
| `NATS_SUBJECT` | `service.proxy` | proxy, worker | Subject запросов прокси/воркера |
| `NATS_QUEUE_GROUP` | `proxy_workers` | proxy, worker | Queue group |
| `NATS_TIMEOUT_MS` | `30000` | proxy, worker | Общий таймаут операций NATS (мс) |
| `NATS_CONNECT_TIMEOUT_MS` | `5000` | proxy, worker | **Connect-timeout (мс)**. Передаётся в `natsOptions_SetTimeout()` **как миллисекунды** — nats.c ожидает мс (дефолт `2*1000`=2000 мс). Не конвертируйте в секунды: баг `ms_to_seconds` делал connect-timeout ~0 мс, из-за чего кросс-хостовый connect мгновенно уходил в Timeout (round 261) |
| `NATS_USERNAME` / `NATS_PASSWORD` | — | proxy, worker | Авторизация user/password (опционально) |
| `NATS_TOKEN` | — | proxy, worker | Токен-авторизация (опционально) |
| `NATS_CREDENTIALS_FILE` | — | proxy, worker | Файл кредов NKeys (опционально) |
| `NATS_ENABLE_TLS` | `false` | proxy, worker | Включает TLS |
| `NATS_TLS_CA_CERT_FILE` | — | proxy, worker | Путь к CA для проверки серверного серта (самоподписанный CA) |
| `NATS_TLS_CERT_FILE` / `NATS_TLS_KEY_FILE` | — | proxy, worker | Клиентский серт/ключ (опционально, НЕ требуется если сервер не настроен на mTLS) |

Пул ограничивает суммарное число соединений сверху (`POOL_MAX`):
соединения создаются по требованию и возвращаются в пул idle; при всплеске
количество растёт до `POOL_MAX`, при исчерпании лимита запросы не вешаются
в очередь — им сразу возвращается 503 `DB_UNAVAILABLE`. Сценарий
`--parallel N` в `scripts/db-gateway-e2e-test.py` проверяет рост пула и
отсутствие потерь/перепутывания ответов.

Сатурацию пула видно по `l2_worker_db_pool_capacity` (это `POOL_MAX`),
`l2_worker_db_pool_connections{state}` и всплеску
`l2_worker_db_pool_exhausted_total` («все соединения заняты»);
`l2_worker_db_pool_acquire_duration_seconds` показывает, сколько стоит
получить соединение — взять готовое из пула или открыть новое. Так же ведёт себя
сценарий `--parallel N` в `scripts/db-gateway-e2e-test.py`: при `N`, близком к
`POOL_MAX` (`--parallel 5..8`), все помеченные запросы возвращаются 1:1, а при
заметном превышении (`--parallel 25`) часть законно получает 503 — это и есть та
сатурация, которую считает `l2_worker_db_pool_exhausted_total`.

### Контракт ответов

| HTTP | `error.code` | Когда |
|---|---|---|
| `200` | — | `GET /v1/sql` (список БД), `GET /v1/sql/{db}/ping`, `POST /v1/sql/{db}/query` (SELECT/WITH) |
| `400` | `BAD_REQUEST` | SQL не начинается с `SELECT`/`WITH` (read-only гейт), невалидный JSON-запрос/параметры/лимит |
| `404` | `UNKNOWN_DATABASE` | БД не зарегистрирована (напр. oracle при `DB_ORACLE_ENABLED=false`) |
| `404` | `NOT_FOUND` | Неизвестное действие (`/v1/sql/{db}/bogus`) |
| `405` | `METHOD_NOT_ALLOWED` | `GET` на `query` / `POST` на `ping` |
| `422` | `SQL_ERROR` | Ошибка исполнения в СУБД |
| `503` | `DB_UNAVAILABLE` | Пул БД не готов/СУБД недоступна |
| `504` | `TIMEOUT` | Воркер не ответил за `DB_QUERY_NATS_TIMEOUT_MS` (завис/недостижим) |

Автоматизированный E2E-гейт по контракту (включая параллельный маркерный прогон) — `python3 scripts/db-gateway-e2e-test.py [--parallel N]`.

---

## Rate limiting

Rate limiting применяется **только к `l2-proxy`** (в режиме `MODE=proxy`); воркер и l2-server не лимитируются. Два независимых уровня:

- **Глобальный** — на все запросы прокси (token bucket на процесс).
- **Per-IP** — на запросы с одного IP (token bucket на IP + LRU-кэш с TTL-очисткой).

При превышении лимита возвращается `429 Too Many Requests` с заголовками `Retry-After`, `X-RateLimit-Limit`, `X-RateLimit-Remaining`.

### Настройка (переменные окружения)

| Переменная | Default | Описание |
|---|---|---|
| `ENABLE_GLOBAL_RATE_LIMITING` | `true` | Полное включение/отключение глобального лимитера |
| `GLOBAL_RATE_LIMIT_MAX_TOKENS` | `10000` | Burst-ёмкость глобального бакета (макс. мгновенный всплеск до 429) |
| `GLOBAL_RATE_LIMIT_REFILL_RATE` | `1000` | Sustained rate: пополнение токенов/сек = допустимый постоянный req/s |
| `ENABLE_PER_IP_RATE_LIMITING` | `true` | Включение per-IP лимитера (в compose — `true`;) |
| `PER_IP_MAX_TOKENS` | `10000` (compose) | Burst-ёмкость бакета на IP |
| `PER_IP_REFILL_RATE` | `1000` (compose) | Sustained req/s per IP |
| `PER_IP_MAX_IPS` | `10000` | Максимум отслеживаемых IP; при превышении новые IP получают 429 |
| `PER_IP_CLEANUP_TTL_SECONDS` | `300` | Idle-время до вытеснения IP из кэша |
| `PROXY_RESPONSE_CACHE_ENABLED` | `false` | Прокси-кеш POST-ответов (C++-аналог nginx proxy_cache) |
| `PROXY_RESPONSE_CACHE_TTL_MS` | `10000` | Время жизни записи кеша |
| `PROXY_RESPONSE_CACHE_MAX_ENTRIES` | `1000` | Потолок записей (LRU-вытеснение); 0 = без лимита (но суммарный объём тел ограничен 64 МиБ) |
| `PROXY_RESPONSE_CACHE_PATH_FILTER` | `` | POSIX-регэксп: кешируются только соответствующие пути (пример `GantPool/GetGantDescr`) |
| `PROXY_RESPONSE_CACHE_LOG_REQUESTS` | `false` | Логировать каждый POST: path, body_sha256, body_size (для настройки кеша) |

### Метрики Prometheus

- `l2_rate_limiter_tokens` — доступные токены глобального бакета (gauge).
- `l2_rate_limiter_rejected_total` — запросы, отброшенные глобальным лимитером (counter).
- `l2_per_ip_rate_limiter_rejected_total` — запросы, отброшенные per-IP лимитером (counter).
- `l2_proxy_per_ip_rate_limiter_ips_tracked` — число отслеживаемых IP (gauge).
 - `l2_proxy_per_ip_requests_total{ip="..."}` — запросы по каждому IP (gauge; label `ip`, native `Family<Gauge>` со снапшот-провайдером из per-IP лимитера).
 - `l2_proxy_per_ip_rejected_total{ip="..."}` — отказы по каждому IP (gauge; label `ip`, native `Family<Gauge>` со снапшот-провайдером из per-IP лимитера).
 - `l2_proxy_per_client_id_requests_total{client_id="..."}` — запросы по значению заголовка `X-DataHub-Client-Id` (counter; label `client_id`, native `Family<Counter>`). Позволяет различать клиентов, работающих из-под одного IP.
 - `l2_proxy_per_client_id_rejected_total{client_id="..."}` — отказы по каждому клиенту `X-DataHub-Client-Id` (counter; label `client_id`, native `Family<Counter>`).
 - `l2_proxy_per_client_id_latency_seconds{client_id="..."}` — задержка обработки запроса по каждому клиенту `X-DataHub-Client-Id` (histogram; label `client_id`, native `Family<Histogram>`) — p50/p95/p99 по клиентам в Perses.

#### Насыщенность и доступность (observability-обогащение)

- `l2_proxy_responses_total{status="..."}` — ответы прокси по HTTP-статусу (counter family). База для панелей error-rate / SLO.
- `l2_proxy_in_flight_requests` — число одновременно обрабатываемых HTTP-запросов прокси (gauge, насыщенность).
- `l2_proxy_nats_connected` — состояние связи прокси с NATS (1/0, gauge).
- `l2_proxy_health_ready` — готовность прокси по `/health/ready` (1/0, gauge).
- `l2_proxy_duplicate_tracked_clients` — число client_id, отслеживаемых duplicate-детектором (gauge; ограничено `DUPLICATE_DETECTION_MAX_CLIENTS`, idle-счётчики чистит `DUPLICATE_DETECTION_CLIENT_TTL_MS`).
- `l2_proxy_duplicate_cache_evictions_total{reason}` — что вытеснил duplicate-детектор (counter с меткой `reason`): `body_ttl`/`body_cap` (тело забыто — по TTL или по лимиту `DUPLICATE_DETECTION_MAX_ENTRIES`), `client_ttl`/`client_cap` (счётчик client_id забыт — по TTL или по лимиту `DUPLICATE_DETECTION_MAX_CLIENTS`). Каждое вытеснение **молча отключает** детектирование дублей для соответствующего тела или client_id: следующая доставка выглядит как первая. Поэтому ненулевая частота вытеснений — это не «детектор работает», а «детектор забывает» (либо память под контролем, либо дубли перестают ловиться).
- `l2_proxy_response_cache_hits_total` — POST-запросы, отданные прямо из прокси-кеша ответов (counter). Кеш выключен по умолчанию (`PROXY_RESPONSE_CACHE_ENABLED=false`); включается для идемпотентных POST (например `GantPool/GetGantDescr` с фиксированным телом), чтобы не гонять одинаковые запросы через NATS/воркера. Ключ кеша учитывает method, path, query string, отпечаток пробрасываемых заголовков (кроме изменчивых `traceparent`/`tracestate`/`X-Request-Id`/`X-Correlation-Id`) и SHA-256 тела; кешируются только ответы HTTP 200 (тело записи до 4 МиБ, суммарный объём тел до 64 МиБ, вытеснение по LRU считается как `cap`). Необязательный `PROXY_RESPONSE_CACHE_PATH_FILTER` — POSIX-регэксп: кешируются только пути, ему соответствующие (пример: `GantPool/GetGantDescr`). `PROXY_RESPONSE_CACHE_LOG_REQUESTS=true` логирует каждый POST с `path`/`body_sha256`/`body_size`, чтобы выявить одинаковые тела для точной настройки кеша.
- `l2_proxy_response_cache_misses_total` — POST-запросы, промахнувшиеся мимо прокси-кеша ответов и ушедшие в бэкенд (counter).
- `l2_proxy_response_cache_entries` — текущее число записей в прокси-кеше ответов (gauge, bound `PROXY_RESPONSE_CACHE_MAX_ENTRIES`).
- `l2_proxy_response_cache_evictions_total{reason}` — вытеснения из прокси-кеша ответов (counter с меткой `reason`): `ttl` (запись истекла по `PROXY_RESPONSE_CACHE_TTL_MS`), `cap` (достигнут `PROXY_RESPONSE_CACHE_MAX_ENTRIES`, вытеснена LRU-запись). Каждое вытеснение молча делает следующий одинаковый запрос MISS.
- `l2_worker_responses_total{status="..."}` — ответы воркера, отданные по NATS, по HTTP-статусу (counter family).
- `l2_worker_in_flight_requests` — запросы, обрабатываемые воркером прямо сейчас (gauge).
- `l2_worker_queue_size` — глубина очереди пула потоков воркера (gauge, ранний сигнал backpressure); опрашивается фоновым тикером раз в ~5с.
- `l2_worker_queue_capacity` — ёмкость той же очереди (gauge, ставится один раз при инициализации пула): без знаменателя глубина очереди не позволяет судить о насыщении. Предел либо задаётся явно (`L2_WORKER_QUEUE_SIZE`), либо выводится автоматически как 8 задач на поток (`L2_WORKER_THREADS`); воркер с `THREAD_POOL_TYPE=none` принудительно переводится на обычный пул, поэтому ёмкость всегда определена.
- `l2_worker_queue_rejected_total` — задачи, отклонённые воркером из-за переполнения очереди пула потоков (counter): воркер никогда не блокирует NATS delivery thread на полной очереди (`try_enqueue`), а сразу отвечает 503, поэтому рост этой метрики — ранний признак насыщения пула воркера, не остановивший чтение из NATS.
- `l2_worker_nats_publish_errors_total{status}` — ошибки публикации ответа воркера в NATS (counter с меткой `status` = `max_payload` или `other`): `max_payload` — ответ превышает лимит брокера и **сразу отклоняется без retry** (повторять бессмысленно, это не рвёт соединение), `other` — прочие/транзиентные сбои. Рост `max_payload` — сигнал, что ответы больше `max_payload` NATS и их нужно сжимать.
- `l2_worker_nats_compressed_responses_total` — ответы воркера по NATS, которые были реально сжаты (counter): payload превысил порог `NATS_COMPRESSION_THRESHOLD` и сжатие дало выигрыш. Метрика показывает, насколько включено сжатие (`NATS_COMPRESSION=none|gzip|zstd`); ноль при `NATS_COMPRESSION=none` — норма.
- `l2_worker_nats_compression_ratio` — степень сжатия реально сжатых ответов (histogram): отношение сжатого размера к исходному (0.1 = payload сжат до 10%, 1.0 = без выигрыша). Показывает фактическую эффективность сжатия на том трафике, где оно применено.
- `l2_worker_l2_server_call_duration_seconds{backend}` — латентность вызова L2 по каждому настроенному бэкенду (histogram с меткой `backend` = базовый URL из `L2_SERVER_URLS`). Агрегатная `l2_worker_l2_call_duration_seconds` не отвечает на вопрос «какой из бэкендов медленный», когда их несколько; число серий ограничено конфигом, одна нулевая серия на каждый URL создаётся при старте.
- `l2_proxy_task_queue_size` — глубина очереди задач HTTP-пула прокси (gauge): число принятых соединений, которые ещё не забрал воркер-тред. Считается в обёртке `TimedTaskQueue` (список задач у httplib приватный, поэтому иначе глубину не увидеть).
- `l2_proxy_task_queue_capacity` — ёмкость той же очереди (gauge, ставится один раз при создании пула): либо явный лимит из `L2_PROXY_MAX_QUEUED_REQUESTS`, либо — при `0` (значение по умолчанию) — автоматический предел «8 задач на поток» (`threads * 8`, как у пула воркера). Нулевого значения у gauge не бывает: «предела нет» означало бы неограниченный рост памяти при всплеске, причём алерт `L2ProxyTaskQueueSaturated` не сработал бы никогда (деление на ноль). При переполнении очереди httplib отклоняет соединение (`l2_proxy_task_queue_rejected_total`), то есть предел превращает неограниченное потребление памяти в явные отказы.
- `l2_worker_nats_connected` — состояние связи воркера с NATS (1/0, gauge).
- `l2_worker_health_ready` — готовность воркера по `/health/ready` (1/0, gauge).
- `l2_server_responses_total{status="..."}` — ответы L2-сервера по HTTP-статусу (counter family).
- `l2_server_health_ready` — готовность L2-сервера (1/0, gauge; выставляется при старте, т.к. у сервера нет блокирующих зависимостей).

В дашбордах `l2-proxy` / `l2-worker` / `l2-server` добавлен ряд «Статус-коды, насыщенность и доступность»: ответы по статусам (stacked), доля ошибок 4xx/5xx, in-flight, очередь воркера, NATS-связь и готовность (stat 0/1), а также производные панели RPS «успешные vs ошибки». Для алертинга (VictoriaMetrics/Prometheus) на базе этих метрик рекомендуется:

- `error_rate = sum(rate(l2_*_responses_total{status=~"4..|5.."}[5m])) / clamp_min(sum(rate(l2_*_responses_total[5m])), 0.0001)` — пороги 5% (warning) / 20% (critical);
- `nats_connected == 0` и `health_ready == 0` за >1м (недоступность/потеря связи);
- рост `in_flight_requests` / `queue_size` выше нормы (backpressure до отказов).

Панель «Хот-клиенты» в Perses (bar gauge) показывает топ client-id с нагрузкой, нормированной к самому горячему клиенту (1.0): горячие клиенты красные, длинный хвост обычных — зелёный. Эмуляцию хот-клиентов в нагрузочном тесте включают `--hot-clients N --hot-share 0.8` (доля запросов от фиксированных id `hot-client-1..N`). Для непрерывной нагрузки заданной длительности (например, чтобы наполнить 5m-окно rate) вместо `--iterations` используют `--duration <секунды>` — тест шлёт запросы без пауз с конвейером «в полёте ≤ `--concurrent`», пока не истечёт время.

### Трейсинг отказов rate limiter

Ответ `429` эмитится до основного трейсинга (`setup_tracing`), поэтому для отказов лимитера создаётся отдельный span с атрибутами:

- `rate_limit.reason` — `global` или `per_ip`;
- `rate_limit.client_ip` — IP клиента;
- `rate_limit.limit` / `rate_limit.remaining` — ёмкость бакета и остаток токенов на момент отказа.

Если клиент прислал заголовок `traceparent`, span привязывается к этому трейсу как дочерний; иначе создаётся новый трейс. Позволяет в Jaeger отличать 429-шторм глобального лимитера от per-IP.

### Тест

`python3 rate-limit-test.py` — интеграционный тест лимитера. Ожидание (`429` под нагрузкой или его отсутствие) выводится из `ENABLE_GLOBAL_RATE_LIMITING` (или флагов `--expect-429`/`--expect-zero`).

Проверка отключённого лимитера (при `ENABLE_GLOBAL_RATE_LIMITING=false`):

```bash
python3 rate-limit-test.py --expect-zero
```

---

## Отказоустойчивость (fault tolerance)

`python3 fault-tolerance-test.py` — интеграционный набор, который по очереди «роняет» одну зависимость стека через `docker compose stop`, проверяет ожидаемое поведение и восстанавливает сервис (`docker compose start`). Все сценарии в конце возвращают стек в healthy-состояние.

| Сценарий | Что делается | Что проверяется |
|---|---|---|
| `nats` | Рестарт `nats-server` | proxy/worker переходят в `not_ready` (503), после восстановления NATS возвращаются к 200; `message_counter.py` проходит без потерь |
| `server` | Остановка `l2-server` | Запросы через proxy падают **быстро** с 5xx (не виснут), после старта `l2-server` возвращаются к 200 |
| `worker` | Остановка `l2-worker` | In-flight запросы завершаются с 5xx в пределах таймаута (прокси не зависает), после рестарта воркера `message_counter.py` проходит |
| `dedup` | Остановка `nats-server` во время in-flight нагрузки (payload ~900KB) | Ответы in-flight запросов теряются; после восстановления прокси **перепосылает** их (`l2_proxy_duplicate_requests_total` растёт), воркер отвечает из кэша дедупликации (`l2_worker_duplicate_requests_total` растёт) без повторных вызовов L2 |
| `proxy` | Рестарт `l2-proxy` под нагрузкой | In-flight запросы завершаются 5xx или обрывом соединения (никогда не виснут), после восстановления прокси отвечает 200; целостность сообщений не нарушена |
| `concurrent` | Одновременный рестарт `l2-worker` + `l2-proxy` под нагрузкой | Rolling restart двух ключевых сервисов: нет зависаний, после восстановления есть 200, `message_counter.py` проходит |
| `multi-restart` | Серия из 3 быстрых рестартов `l2-worker` | Стек восстанавливается после каждого рестарта, `message_counter.py` проходит |
| `drain` | `docker compose stop` (`SIGTERM`) под нагрузкой | Graceful drain: in-flight запросы завершаются в пределах `stop_grace_period` (нет клиентских зависаний), после старта воркер снова ready |
| `reply-loss` | Рабочий получает запросы и начинает обработку, затем `docker compose stop l2-worker` (ответы теряются) | Прокси повторяет poll-запросы (росчёт `l2_proxy_duplicate_requests_total`), возвращает 504 к дедлайну poll (никогда не виснет), `message_counter.py` проходит после восстановления |

Пропуск сценария: `python3 fault-tolerance-test.py --skip nats --skip server --skip dedup --skip reply-loss`.

### Проверка «золотого набора» метрик

`python3 scripts/metrics-golden-check.py` сверяет экспонируемые метрики с
каталогом Prometheus (см. ниже): каждый семейство из README обязано
присутствовать в VictoriaMetrics (для гистограмм проверяются
`_bucket/_sum/_count`). Это защищает от регрессий, когда метрика молча
исчезает из кода. Флаги:

- `--traffic` — после `python3 message_counter.py --iterations 1 --concurrent 1`
  требует ненулевые счётчики happy-path за последние 5 минут
  (`l2_proxy_client_requests_total`, `l2_worker_requests_processed_total`,
  `l2_server_requests_total`, `l2_proxy_responses_total` и др. — только
  синхронные счётчики запросного пути; асинхронные флушеры вроде
  `l2_tracing_spans_sent_total` в строгий гейт не входят, их присутствие
  проверяется presence-частью).
- `--all` — дополнительно проверяет лениво эмитируемые семейства:
  `l2_proxy_per_client_id_duplicate_*` (появляются после дубликатного
  трафика с заголовком `X-DataHub-Client-Id`), `l2_proxy_per_ip_*`
  (регистрируются только при `ENABLE_PER_IP_RATE_LIMITING=true`) и
  семейства DB Gateway (`l2_proxy_db_*`, `l2_worker_db_*` — метрики с
  метками `db`/`type`/`status` эмитируются prometheus-cpp только после
  первой комбинации меток, то есть после реального DB-трафика).
- `--db` — проверка именно DB Gateway семейств (подмножество `--all`):
  требует, чтобы `l2_proxy_db_*`, `l2_worker_db_*` реально эмитились.
  Перед этим надо сгенерировать DB-трафик: `python3 scripts/db-gateway-e2e-test.py`
  (СУБД поднимаются через profile: `docker compose --profile databases up -d`).

После smoke-теста локально гоняется `scripts/db-gateway-e2e-test.py`, затем
`--traffic --db`; presence-проверка без флагов выполняется в конце
`./rebuild-and-run.sh`. pre-commit прогоняет DB e2e + `--traffic --db` при
живом postgres.

### Сверка имён метрик между источниками

Имена метрик описаны в четырёх местах, и раньше они расходились молча:
регистрация в C++, PromQL в дашбордах, каталог в этом README и список в
`metrics-golden-check.py`. Скрипт `scripts/metrics-consistency-check.py`
сверяет все четыре набора попарно и падает на любой асимметрии:

```bash
python3 scripts/metrics-consistency-check.py --offline   # только исходники, <1 с
python3 scripts/metrics-consistency-check.py --runtime   # + сверка живым /metrics
```

- `--offline` (по умолчанию) — разбирает `MetricsManager::create_*` и списки
  `DynamicLabeledFamily<...>::Series` в `src/*.cpp|hpp`, импортирует панели из
  `generate-grafana-dashboards.py`, таблицы каталога из этого README и
  `CATALOG`/`CONDITIONAL` из `metrics-golden-check.py`. Контейнеры и сеть не
  нужны.
- `--runtime` — дополнительно скрапит `/metrics` каждого сервиса (proxy `:19090`,
  worker `:19091`, l2-server `:19092`) и сверяет экспортируемые имена с
  регистрациями в C++. Семейства, чьи метки заполняются только под нагрузкой
  (`l2_proxy_per_client_id_*`, `l2_proxy_per_ip_*`, `l2_*_db_*`), попадают в
  отчёт как `lazy`, а не `missing`. Сверка идёт в обе стороны:
  - каждый сервис обязан экспортировать то, что регистрирует (плюс общие
    семейства `l2_common` — tracing/sentry лежат на всех экспозерах);
  - каждая метрика из дашбордов обязана экспортироваться хотя бы одним
    сервисом (иначе найденная «панель с несуществующей метрикой» ловится и на
    живых данных, а не только статикой).
  Если ни один `/metrics` не отвечает, падение — одно сообщение «подними стек
  (./rebuild-and-run.sh) или используй --offline», а не три «cannot scrape».

Offline-режим (без контейнеров) запускается в pre-commit, `--runtime` — в
pre-commit при поднятом стеке и в CI после smoke-теста. Пропуск:
`SKIP_METRICS_CHECK=1`.

Парсер источников и чистая логика сверки покрыты юнит-тестами
(`tests/test_metrics_consistency.py`, запускаются через
`python3 -m unittest discover -s tests` в pre-commit и CI; сеть и контейнеры
не нужны).

### Поведение при простое NATS (потери / reconnect)

Что происходит, когда `nats-server` недоступен:

- **NATS-клиент (proxy и worker)** настроен на бесконечный reconnect: `natsOptions_SetAllowReconnect(true)` + `SetMaxReconnect(-1)`. Колбэк `SetDisconnectedCB` сразу переводит `m_connected=false`, поэтому health-endpoint `/health/ready` отвечает 503 и балансировщик перестаёт слать новый трафик.
- **In-flight запросы** не теряются молча: `poll_response()` в цикле активно форсирует `connect()` с экспоненциальным backoff (250 мс → 2 с) и перепосылает request/reply до исчерпания бюджета `REQUEST_TIMEOUT_SECONDS`. Если NATS поднялся в этом окне — запрос завершается успешно; нет — клиент получает 504.
- **Буферизации нет**: запросы, пришедшие во время простоя, не ставятся в очередь (нет JetStream). Исход для них — либо 503 на входе (пока health `not_ready`), либо 504 по дедлайну. Потери как таковой нет — отказ отдаётся клиенту явно.
- **Перепосылка и дедупликация**: каждый реальный повторный запрос прокси (первый ответ потерян на reconnect/простое) инкрементирует `l2_proxy_duplicate_requests_total` (в `poll_response`, на второй и последующих попытках `request_with_headers`). В `l2-worker` работает кэш ответов `DedupCache` (header-only, до 4096 записей, TTL 60 с, thread-safe): повторная доставка с тем же `request_id` отдаётся из кэша (`l2_worker_duplicate_requests_total`), **без повторного вызова L2-сервера** (at-most-once на стороне L2). На cache-hit в Jaeger логируется спан с атрибутом `dedup.cached=true`.
- **Worker** после reconnect пересоздаёт подписку на subject с queue-group — новые запросы снова распределяются по воркерам.

Итог: при простое NATS наблюдается окно ошибок 503/504 (до `REQUEST_TIMEOUT_SECONDS`), но не тихие потери. Для гарантии доставки (например, retry-очередь или JetStream) нужно отдельное решение — в текущей архитектуре его нет.

---

## Метрики Prometheus (полный каталог)

Все метрики имеют префикс `l2_`. Ниже — полный перечень эмитируемых метрик
сгруппированный по сервисам (имена совпадают с теми, что генерирует
`scripts/generate-grafana-dashboards.py`). Типы: `counter` (нарастающий итог),
`gauge` (мгновенное значение), `histogram` (с _bucket/_sum/_count).

### Распределённая трассировка (общий реестр `l2_common`)

Метрики трассировки регистрируются в общем (observability) реестре
`l2_common` и экспонируются на всех трёх портах метрик — l2-proxy (`19090`),
l2-worker (`19091`) и l2-server (`19092`). В каждом режиме реестр `l2_common`
подмешивается к собственному реестру режима.

| Метрика | Тип | Описание |
|---|---|---|
| `l2_tracing_spans_sent_total` | counter | Спаны, отправленные в Jaeger |
| `l2_tracing_spans_failed_total` | counter | Спаны, не отправленные в Jaeger |
| `l2_tracing_spans_dropped_total` | counter | `reason` | Потерянные спаны по причине: `queue_full` / `breaker_open` / `export_error` / `shutdown_flush` |
| `l2_tracing_traceparent_invalid_total` | counter | — | Клиентские заголовки `traceparent`, которые не удалось разобрать |
| `l2_worker_sentry_events_dropped_total` | counter | `reason` | Потерянные события Sentry (до попытки доставки): `queue_full` |

`l2_tracing_spans_failed_total` смешивает два разных события — «экспортёр не
отвечает» и «очередь спанов переполнилась», — поэтому по нему нельзя понять,
где именно теряются трассы. `l2_tracing_spans_dropped_total{reason}` разделяет
потери: `queue_full` (очередь переполнена — приложение создаёт спаны быстрее,
чем экспортёр отправляет), `breaker_open` (партию сбросил брейкер во время
кулдауна), `export_error` (отправка не удалась после всех попыток) и
`shutdown_flush` (не успели на финальном сбросе при остановке). Все четыре
причины предсоздаются при старте, поэтому семейство есть в `/metrics` и без
единой потери; на дашборде «Распределённая трассировка» панель спанов показывает
разрез `sum by (reason)`.
| `l2_tracing_queue_size` | gauge | Текущий размер очереди спанов |
| `l2_tracing_last_send_duration_seconds` | gauge | Длительность последней отправки партии спанов |
| `l2_tracing_send_latency_seconds` | histogram | Латентность отправки партии спанов |
| `l2_tracing_queue_time_seconds` | histogram | Время спана в очереди перед отправкой |
| `l2_tracing_sentry_transactions_sent_total` | counter | Спаны, доставленные на Sentry/GlitchTip performance-эндпоинт как транзакции (при заданном `SENTRY_DSN`) |
| `l2_tracing_sentry_transactions_failed_total` | counter | Спаны, не доставленные на Sentry/GlitchTip performance-эндпоинт (при заданном `SENTRY_DSN`) |

### Идентификация сборки (общий реестр `l2_common`)

| Метрика | Тип | Метки | Описание |
|---|---|---|---|
| `l2_common_build_info` | gauge | `version`, `mode` | Информация о сборке: значение всегда `1`, версия и режим — в метках |
| `l2_common_metrics_render_duration_seconds` | histogram | — | Стоимость рендера экспозиции `/metrics` (растёт с кардинальностью метрик) |
| `l2_common_stats_page_render_duration_seconds` | histogram | — | Стоимость рендера страницы `/stats` (сбор метрик + сборка HTML; растёт с числом семейств и длиной истории спарклайнов) |
| `l2_common_stats_history_samples_total` | counter | `outcome` | Раунды семплирования истории метрик: `ok` / `error` (сбор бросил) / `no_registry` |
| `l2_common_stats_history_buffer_size` | gauge | `history` (`proxy`/`worker`/`server`/`common`) | Заполнение буфера истории: сколько точек хранится для спарклайнов `/stats` (растёт до «серий × 240» и выходит на плато) |
| `l2_common_crash_dumps` | gauge | — | Сколько файлов `crash_*.txt` лежит в каталоге дампов (обновляется на каждом скрейпе `/metrics`) |
| `l2_proxy_not_ready_total` | counter | `reason` | Как часто прокси отвечал «не готов» и почему (`nats_unavailable` / `ping_failed` / `health_check_failed`) |
| `l2_proxy_per_client_id_dropped_labels_total` | counter | — | Значения меток, выброшенные per-client-id семействами (лимит или TTL) |
| `l2_worker_not_ready_total` | counter | `reason` | Как часто воркер отвечал «не готов» и почему |

> Регистрируется в том же общем реестре `l2_common` (рядом с tracing/sentry),
> поэтому серия есть в `/metrics` любого режима. Константа `1` плюс метки
> позволяют показать версию в панели/алерте без relabel'инга: панель
> «Версия сборки» на дашборде L2 Прокси рисует `l2_common_build_info` с
> легендой `{{version}} ({{mode}})`.
>
> Две метрики стоимости рендера отвечают на разные вопросы:
> `l2_common_metrics_render_duration_seconds` — сколько стоит скрейп
> `/metrics` (растёт с кардинальностью метрик, то есть с числом семейств и
> серий), а `l2_common_stats_page_render_duration_seconds` — сколько стоит
> открыть страницу `/stats` в браузере (сбор метрик + сборка HTML + спарклайны
> по истории; страница пересобирается на каждый запрос). Обе — в общем
> реестре, обе видны в дашборде трассировки (линии «Рендер P95» и
> «Рендер /stats P95»).
>
> `l2_common_stats_history_buffer_size` — вторая половина ответа про историю:
> счётчик `..._samples_total{outcome="ok"}` показывает, что сэмплер работает, а
> gauge — сколько точек реально лежит в кольцевых буферах (метка `history`
> отличает реестры proxy/worker/server/common). Линия выходит на плато, когда
> все серии заполнили свои 240 точек; плоская линия ниже плато при растущем
> `outcome="ok"` означает, что история не наполняется.
>
> `l2_common_crash_dumps` — не счётчик, а gauge-снимок каталога дампов:
> процесс, записавший дамп, сразу завершается (обработчик сигнала делает
> `raise()`), поэтому инкремент в момент падения никто бы не успел соскрейпить.
> Значение читается с диска прямо перед сбором экспозиции, поэтому оно всегда
> актуально. Каталог `./crash-dumps` смонтирован во **все** сервисы, так что
> один и тот же дамп виден в `/metrics` каждого из них — в панелях и алертах
> берите `max()` (или `max by (...)`), иначе один крах посчитается трижды.

### Отслеживание ошибок (Sentry/GlitchTip)

В стеке живёт **GlitchTip** (`http://localhost:8000`) — self-hosted
Sentry-совместимый сервер (аналог Sentry, порт 8000, сервис `glitchtip` +
выделенный PostgreSQL `glitchtip-db`). C++-клиент без внешнего SDK: события
собираются в асинхронную очередь и отправляются через встроенный HTTP-клиент
(cpp-httplib) на ingest-эндпоинт Sentry/GlitchTip (`POST /api/{project}/envelope/`,
content-type `application/x-sentry-envelope`). Hot-path не блокируется:
`capture()` только ставит событие в очередь (лимит `SENTRY_MAX_QUEUE_SIZE`, при
переполнении сбрасывается самое старое). Отправка идёт в фоновом потоке;
ошибки сети подсчитываются метриками и не пробрасываются в обработку запросов.

Включение — переменная окружения `SENTRY_DSN` формата
`https://PUBLIC[:SECRET]@HOST[:PORT][/PATH]/PROJECT` (пустой DSN = выключено).
После первого запуска GlitchTip зарегистрируй юзера в `http://localhost:8000`,
создай организацию + проект и подставь DSN проекта в `.env`:
`SENTRY_DSN=http://<public-key>@glitchtip:8000/<project-id>`.
Дополнительно: `SENTRY_ENVIRONMENT`, `SENTRY_RELEASE`, `SENTRY_TIMEOUT_MS`
(по умолчанию 3000), `SENTRY_MAX_QUEUE_SIZE` (по умолчанию 256).
Клиент создаётся во всех режимах (l2-proxy, l2-server, l2-worker), тег
`service` = режим (`MODE`).

Performance-транзакции (спаны трассировки → GlitchTip Performance)
включаются тем же `SENTRY_DSN` при `ENABLE_TRACING=1`. Работают через тот же
envelope-эндпоинт, по одной `transaction`-записи на спан (метрики
`l2_tracing_sentry_transactions_sent/failed_total`). Семплирование независимо
от Jaeger: `SENTRY_SAMPLE_RATE` (по умолчанию 1.0, диапазон 0.0-1.0);
`SENTRY_RELEASE` попадает в события при задании.

Один бинарь работает в режимах l2-proxy / l2-worker / l2-server (`MODE`),
поэтому transaction groups в GlitchTip разделяются по продукту: имя
транзакции получает префикс режима (`proxy: HTTP INCOMING /`,
`worker: HTTP NATS_consume /nats`, `l2-server: GET /`), сам режим дублируется
тегом `mode`, а `service`-тег/контекст остаётся пер-спановым.

Точки интеграции сейчас:
- воркер: ошибки валидации запроса (`fingerprint = ["worker_validation_error",
  "schema"]`) и исчерпание попыток вызова L2-сервера
  (`fingerprint = ["l2_server_call_error", url]`);
- воркер (DB-гейтвей): операционные сбои запросов к БД — 503/500 от
  исполнителя (`fingerprint = ["db_query_error", code]`, теги `db`/`type`,
  `request_id`; 4xx/SQL_ERROR намеренно не захватываются);
- прокси: сбои обращения к бэкенду — постановка в NATS-очередь, таймаут ответа,
  пустой/невалидный ответ (`fingerprint = ["proxy_backend_error", category]`,
  тег `request_id`);
- сервер: ошибки валидации тела запроса
  (`fingerprint = ["server_validation_error", "schema"]`).
Метрики доставки — `l2_worker_sentry_events_sent_total` /
`l2_worker_sentry_events_failed_total` / `l2_worker_sentry_queue_size`

> Видимость метрик: `l2_worker_sentry_*` (как и `l2_tracing_*`)
> регистрируются в общем реестре `l2_common`, экспонируемом на всех портах
> метрик — l2-proxy (`19090`), l2-worker (`19091`) и l2-server (`19092`).
> Клиент Sentry создаётся во всех режимах, поэтому в каждом процессе счётчики
> доставки отражают активность именно этого процесса (tag `service` = режим).

Self-hosted Sentry-совместимый сервер GlitchTip всегда часть compose-стека
(сервисы `glitchtip` + `glitchtip-db`, UI `http://localhost:8000`), поднимается
автоматически при `./rebuild-and-run.sh` и `docker compose up -d`.

Регистрация первого пользователя, создание организации и проекта — в UI
`http://localhost:8000`. DSN проекта имеет вид
`http://<public-key>@glitchtip:8000/<project-id>` (hostname `glitchtip`
разрешается внутри compose-сети). Направить реальный трафик стека на glitchtip:

```bash
SENTRY_DSN="http://<public-key>@glitchtip:8000/<project-id>" \
    docker compose up -d --force-recreate l2-server l2-proxy l2-worker
```

Для быстрого включения glitchtip **без полной пересборки** (уже запущенный стек):

```bash
SENTRY_DSN="http://<public-key>@glitchtip:8000/<project-id>" \
    ./scripts/run-glitchtip-stack.sh        # включить glitchtip + пересоздать сервисы
./scripts/run-glitchtip-stack.sh --stop      # выключить glitchtip + восстановить SENTRY_DSN=''
```

`glitchtip` использует выделенный Postgres (`glitchtip-db`, образ уже есть в
стеке), основной `postgres` сервис остаётся нетронутым. Файлы конфигурации —
`docker-compose.yml` (профиль `glitchtip`), переменные `GLITCHTIP_*`.

Проверка реальной доставки — E2E-скрипты (запускаются вручную):
`python3 scripts/sentry-e2e-test.py` поднимает локальный mock-приёмник
(`scripts/sentry-mock-receiver.py`, `POST /api/1/envelope/`), пересоздаёт
сервисы с `SENTRY_DSN=http://sentry-e2e@<gateway-ip>:9001/1`, останавливает
`l2-worker` и отправляет запрос в прокси — ожидается, что mock получит
событие `["proxy_backend_error", "empty_response"]` (тег `service=proxy`),
и это подтверждает доставку через асинхронную очередь и httplib на реальный
HTTP-эндпоинт.

### l2-proxy

| Метрика | Тип | Метки | Описание |
|---|---|---|---|
| `l2_proxy_client_requests_total` | counter | — | Клиентские запросы, полученные прокси |
| `l2_proxy_nats_requests_total` | counter | — | NATS-запросы, отправленные прокси |
| `l2_proxy_client_request_errors_total` | counter | `type` | Ошибки входных клиентских запросов, разобранные по причине |
| `l2_proxy_rejections_total` | counter | `reason` | Отказы прокси до отправки в воркер, разобранные по причине |
| `l2_proxy_nats_errors_total` | counter | — | Ошибки операций NATS |
| `l2_proxy_nats_connection_creates_total` | counter | — | Созданные NATS-соединения |
| `l2_proxy_nats_connection_errors_total` | counter | — | Ошибки создания NATS-соединений |
| `l2_proxy_nats_timeouts_total` | counter | — | Таймауты NATS-запроса (request/reply) |
| `l2_proxy_nats_reconnects_total` | counter | — | Успешные переподключения к NATS после потери соединения |
| `l2_proxy_nats_subscriptions` | gauge | — | Число активных NATS-подписок |
| `l2_proxy_nats_request_duration_seconds` | histogram | — | Длительность NATS request/reply (весь poll-цикл) |
| `l2_proxy_nats_poll_attempts_total` | counter | — | Число request/reply-попыток poll-цикла (1 на запрос = чистый round-trip, >1 = ретраи после пустого/потерянного ответа) |
| `l2_proxy_nats_poll_attempt_duration_seconds` | histogram | — | Длительность одной NATS-попытки внутри poll-цикла (без backoff-пауз) |
| `l2_proxy_nats_poll_retry_wait_seconds` | histogram | — | Backoff-пауза между попытками poll-цикла (ненулевая только при ретраях) |
| `l2_proxy_task_queue_wait_seconds` | histogram | — | Ожидание HTTP-запроса в очереди задач прокси до старта воркер-треда |
| `l2_proxy_task_queue_enqueued_total` | counter | — | Принято задач пулом прокси |
| `l2_proxy_task_queue_rejected_total` | counter | — | Отклонено задач пулом прокси (лимит очереди) |
| `l2_proxy_task_queue_size` | gauge | — | Глубина очереди задач прокси (принятые соединения, которые ещё не забрал воркер-тред) |
| `l2_proxy_task_queue_capacity` | gauge | — | Предел очереди задач прокси (`L2_PROXY_MAX_QUEUED_REQUESTS`; при 0 — автоматически 8 задач на поток) |
| `l2_proxy_bytes_received_total` | counter | — | Байт, получено от клиентов |
| `l2_proxy_bytes_sent_total` | counter | — | Байт, отправлено клиентам |
| `l2_proxy_request_duration_seconds` | histogram | — | Длительность обработки запроса |
| `l2_proxy_request_size_bytes` | histogram | — | Размер тела запроса |
| `l2_proxy_response_size_bytes` | histogram | — | Размер тела ответа |
| `l2_proxy_duplicate_requests_total` | counter | — | Перепосылки NATS-запроса после потери ответа (reconnect) |
| `l2_proxy_duplicate_posts_detected_total` | counter | — | Дубликаты POST-тел от клиентов (тот же хэш) |
| `l2_proxy_responses_total` | counter | `status` | HTTP-ответы прокси по статусу |
| `l2_proxy_db_requests_total` | counter | `db`,`type`,`status` | Запросы HTTP DB Gateway по БД/типу/статусу |
| `l2_proxy_db_request_duration_seconds` | histogram | `db` | Длительность запроса DB Gateway (прокси) |
| `l2_proxy_db_nats_request_duration_seconds` | histogram | `db` | NATS round-trip DB Gateway (прокси) |
| `l2_proxy_in_flight_requests` | gauge | — | Одновременно обрабатываемые HTTP-запросы |
| `l2_proxy_nats_connected` | gauge | — | Связь с NATS (1/0) |
| `l2_proxy_health_ready` | gauge | — | Готовность `/health/ready` (1/0) |
| `l2_proxy_duplicate_tracked_clients` | gauge | — | Число client_id, отслеживаемых duplicate-детектором (ограничено `DUPLICATE_DETECTION_MAX_CLIENTS`, idle-счётчики чистит TTL) |
| `l2_proxy_duplicate_cache_evictions_total` | counter | `reason` | Вытеснения из duplicate-детектора: `body_ttl`/`body_cap` (тело забыто по TTL/лимиту), `client_ttl`/`client_cap` (счётчик client_id забыт) |
| `l2_proxy_response_cache_hits_total` | counter | — | POST-запросы, отданные из прокси-кеша ответов |
| `l2_proxy_response_cache_misses_total` | counter | — | POST-запросы, промахнувшиеся мимо прокси-кеша и ушедшие в бэкенд |
| `l2_proxy_response_cache_entries` | gauge | — | Число записей в прокси-кеше ответов (bound `PROXY_RESPONSE_CACHE_MAX_ENTRIES`) |
| `l2_proxy_response_cache_evictions_total` | counter | `reason` | Вытеснения из прокси-кеша ответов: `ttl` (истекла по TTL), `cap` (LRU по лимиту) |

`l2_proxy_rejections_total{reason}` — umbrella-счётчик отказов прокси *до*
передачи запроса воркеру, с закрытым набором причин:
`rate_limit_global` (исчерпан глобальный rate-limit), `rate_limit_per_ip`
(исчерпан лимит на IP), `duplicate` (дубликат POST-тела, отказ 409),
`invalid_json` (тело не разобралось как JSON, отказ 400). Он отвечает на
вопрос «почему мы отказываем» одним графиком, тогда как по каждой причине
счётчики разбросаны по разным семействам (`l2_rate_limiter_rejected_total`,
`l2_per_ip_rate_limiter_rejected_total`, `l2_proxy_duplicate_posts_detected_total`,
`l2_proxy_client_request_errors_total{type="CLIENT_ERROR"}`). Все причины
предсоздаются при старте, поэтому семейство есть в `/metrics` и без единого
отказа.

Разбор `l2_proxy_client_request_errors_total{type}`: тип берётся из HTTP-статуса отказа
и текста ошибки (классификатор `src/error_categorizer.hpp`, общий с воркером). Для 4xx
решает статус: `400` → `CLIENT_ERROR`, `429` → `RATE_LIMIT_ERROR`. Для 5xx, где статус
одинаков у разных причин, решают ключевые слова текста — `504 Timeout waiting for
response` → `TIMEOUT_ERROR`, `500 Invalid response format` → `PROTOCOL_ERROR` — а при
отсутствии совпадений остаётся `SERVER_ERROR`. Все девять значений enum
предсоздаются при старте (как у circuit breaker и у `l2_worker_l2_call_errors_total`),
поэтому семейство есть в `/metrics` и без единой ошибки; на дашборде L2 Прокси панель
«Запросы в секунду» показывает разрез `sum by (type)`, так что по графику видно,
отказываем мы из-за клиента, из-за лимита или из-за воркера.

Наблюдаемость дубликатов POST-тел: когда клиент часто шлёт один и тот же body,
прокси пишет WARN-сообщение со статистикой (`client_id`, `client_ip`, счётчик
дублей). Логирование срабатывает каждые `DUPLICATE_LOG_THRESHOLD` дублей от
одного `client_id` (по умолчанию `5`, `0` = отключено; счётчик — это общее
число дублей клиента, инкрементируемое вкл. по разным телам). Карта
per-client счётчиков ограничена: `DUPLICATE_DETECTION_MAX_CLIENTS` (по
умолчанию `1000`, `0` = без ограничения) и TTL-эvикцией простаивающих клиентов
`DUPLICATE_DETECTION_CLIENT_TTL_MS` (по умолчанию 30 мин, `0` = без TTL) —
защита памяти долго живущего прокси.

HTTP-пул клиентов (gauge/counter, реестр прокси):

| Метрика | Тип | Описание |
|---|---|---|
| `l2_http_pool_active_clients` | gauge | Активные HTTP/SSL-клиенты в пуле |
| `l2_http_pool_available_clients` | gauge | Свободные HTTP/SSL-клиенты в пуле |
| `l2_http_pool_client_acquisitions_total` | counter | Взятий клиента из пула |
| `l2_http_pool_client_releases_total` | counter | Возвратов клиента в пул |
| `l2_http_pool_stale_evictions_total` | counter | Вытеснено устаревших соединений |
| `l2_http_pool_client_acquisition_timeouts_total` | counter | Таймауты получения соединения из пула (все соединения заняты) |
| `l2_http_pool_client_acquisition_duration_seconds` | histogram | Время ожидания свободного соединения в пуле |

Rate limiter (прокси, режим `MODE=proxy`):

| Метрика | Тип | Метки | Описание |
|---|---|---|---|
| `l2_rate_limiter_tokens` | gauge | — | Доступные токены глобального бакета |
| `l2_rate_limiter_rejected_total` | counter | — | Отказы глобального лимитера |
| `l2_per_ip_rate_limiter_rejected_total` | counter | — | Отказы per-IP лимитера |
| `l2_proxy_per_ip_rate_limiter_ips_tracked` | gauge | — | Число отслеживаемых IP |
| `l2_proxy_per_ip_requests_total` | gauge | `ip` | Запросы по IP |
| `l2_proxy_per_ip_rejected_total` | gauge | `ip` | Отказы по IP |
| `l2_proxy_per_client_id_requests_total` | counter | `client_id` | Запросы по `X-DataHub-Client-Id` |
| `l2_proxy_per_client_id_rejected_total` | counter | `client_id` | Отказы по `X-DataHub-Client-Id` |
| `l2_proxy_per_client_id_latency_seconds` | histogram | `client_id` | Латентность по `X-DataHub-Client-Id` |
| `l2_proxy_per_client_id_duplicate_requests_total` | counter | `client_id` | Дубликаты POST-тел по `X-DataHub-Client-Id` |
| `l2_proxy_per_client_id_duplicate_rejected_total` | counter | `client_id` | Отклонённые дубли POST-тел (ответ 409 при `DUPLICATE_REJECT_ENABLED=true`) |

### l2-worker

| Метрика | Тип | Метки | Описание |
|---|---|---|---|
| `l2_worker_requests_processed_total` | counter | — | Обработано запросов воркером |
| `l2_worker_l2_calls_total` | counter | — | Вызовы L2-сервера |
| `l2_worker_l2_errors_total` | counter | — | Ошибки вызовов L2-сервера |
| `l2_worker_l2_call_errors_total` | counter | `type` | Ошибки вызова L2 по причине (`L2ErrorType`: CONNECTION_ERROR / TIMEOUT_ERROR / RESPONSE_ERROR / RETRY_EXHAUSTED / OTHER_ERROR); серии всех причин предсозданы со значением 0 |
| `l2_worker_retries_total` | counter | `outcome` | Повторы вызова L2: `retried` (повтор выполнен) / `exhausted` (попытки исчерпаны) |
| `l2_worker_bytes_received_total` | counter | — | Байт, получено воркером |
| `l2_worker_bytes_sent_total` | counter | — | Байт, отправлено воркером |
| `l2_worker_request_duration_seconds` | histogram | — | Длительность обработки запроса |
| `l2_worker_l2_call_duration_seconds` | histogram | — | Длительность вызова L2-сервера |
| `l2_worker_l2_server_call_duration_seconds` | histogram | `backend` | Длительность вызова L2-сервера по каждому настроенному бэкенду (метка — базовый URL из `L2_SERVER_URLS`) |
| `l2_worker_processing_json_errors_total` | counter | — | Ошибки разбора JSON |
| `l2_worker_processing_validation_errors_total` | counter | — | Ошибки валидации запроса |
| `l2_worker_request_validation_errors_total` | counter | `field` | Ошибки валидации по отвергнутому полю запроса (`method` / `path` / `body` / обязательное поле) |
| `l2_worker_l2_response_size_bytes` | histogram | — | Размер ответа L2 |
| `l2_worker_circuit_breaker_state` | gauge | — | Состояние CB (0=closed,1=open,2=half-open) |
| `l2_worker_circuit_breaker_transitions_total` | counter | `to` | Переходы CB по целевому состоянию (open/half_open/closed) |
| `l2_worker_circuit_breaker_rejected_total` | counter | — | Запросы, отброшенные открытым CB (fast-fail) |
| `l2_worker_duplicate_requests_total` | counter | — | Ответы из кэша дедупликации |
| `l2_worker_db_requests_total` | counter | `db`,`type`,`status` | Запросы DB Gateway (воркер) |
| `l2_worker_db_query_errors_total` | counter | `error_class` | Неудачные запросы БД по классу SQLSTATE (`08` — соединение, `22` — данные, `23` — целостность, `42` — синтаксис, `53` — ресурсы, …) |
| `l2_worker_db_query_duration_seconds` | histogram | `db` | Длительность SQL-запроса (воркер) |
| `l2_worker_db_pool_connections` | gauge | `db`,`state` | Соединения пула СУБД (active/idle) |
| `l2_worker_db_pool_capacity` | gauge | `db` | Настроенный лимит соединений пула СУБД (`pool_max`) |
| `l2_worker_db_pool_exhausted_total` | counter | `db` | Отказы получить соединение: пул выжат (все соединения заняты) |
| `l2_worker_db_pool_acquire_duration_seconds` | histogram | `db` | Длительность получения соединения из пула (из пула или новое подключение) |
| `l2_worker_db_gateway_ready` | gauge | `db` | Готовность экзекутора DB Gateway (1=жив, 0=стартует) |
| `l2_worker_responses_total` | counter | `status` | Ответы воркера по NATS по статусу |
| `l2_worker_in_flight_requests` | gauge | — | Обрабатываемые запросы |
| `l2_worker_queue_size` | gauge | — | Глубина очереди пула потоков |
| `l2_worker_queue_capacity` | gauge | — | Ёмкость очереди пула потоков (знаменатель для насыщения) |
| `l2_worker_queue_rejected_total` | counter | — | NATS-задачи отклонены из-за полной очереди (delivery thread не блокируется) |
| `l2_worker_nats_publish_errors_total` | counter | `status` | Ошибки публикации ответа в NATS (`max_payload`/`other`); `max_payload` — без retry, соединение не рвётся |
| `l2_worker_nats_compressed_responses_total` | counter | — | Ответы воркера по NATS, реально сжатые (payload превысил порог и уменьшился) |
| `l2_worker_nats_compression_ratio` | histogram | — | Степень сжатия реально сжатых ответов (сжатый/исходный размер, 0.1 = 10%, 1.0 = без выигрыша) |
| `l2_worker_active_workers` | gauge | — | Воркеры пула потоков, занятые задачей сейчас |
| `l2_worker_nats_connected` | gauge | — | Связь с NATS (1/0) |
| `l2_worker_health_ready` | gauge | — | Готовность `/health/ready` (1/0) |
| `l2_worker_sentry_events_sent_total` | counter | — | Sentry-события успешно доставлены |
| `l2_worker_sentry_events_failed_total` | counter | — | Sentry-события не доставлены или сброшены при заполненной очереди |
| `l2_worker_sentry_queue_size` | gauge | — | Sentry-события в асинхронной очереди |
| `l2_worker_graceful_shutdown_seconds` | gauge | — | Длительность drain при graceful shutdown (от SIGTERM до выхода), `0` в работе |

> Строки `l2_worker_sentry_*` в этой таблице и блок `l2_tracing_*` выше
> регистрируются не в реестре воркера, а в общем реестре `l2_common` и
> экспонируются на всех трёх портах метрик (19090/19091/19092).

### l2-server

| Метрика | Тип | Метки | Описание |
|---|---|---|---|
| `l2_server_requests_total` | counter | — | Запросы, полученные сервером |
| `l2_server_request_errors_total` | counter | — | Ошибки запросов сервера |
| `l2_server_bytes_received_total` | counter | — | Байт, получено сервером |
| `l2_server_bytes_sent_total` | counter | — | Байт, отправлено сервером |
| `l2_server_request_duration_seconds` | histogram | — | Длительность обработки |
| `l2_server_responses_total` | counter | `status` | Ответы сервера по статусу |
| `l2_server_health_ready` | gauge | — | Готовность `/health/ready` (1/0) |

### l2-db-spider

> **Сервис отключён** (см. «l2-db-spider — опрос баз по расписанию»): метрики не
> эмитируются, пока контейнер не запущен. Определение сервиса и дашборд сохранены.

| Метрика | Тип | Метки | Описание |
|---|---|---|---|
| `l2_spider_polls_total` | counter | `outcome` | Циклы опроса баз (ok/error) |
| `l2_spider_queries_total` | counter | `db`, `query`, `status` | Выполненные запросы по базе, имени и статусу |
| `l2_spider_last_poll_duration_seconds` | gauge | — | Длительность последнего цикла опроса (все базы) |
| `l2_spider_last_success_timestamp` | gauge | — | Unix-время последней успешной записи JSON |
| `l2_spider_healthy` | gauge | — | Здоровье spider (1 = последний цикл успешен, 0 = ошибка) |

> Метрики l2-db-spider экспонируются на порту `19094` (метрики) и `19095`
> (health). Режим опционален (`DB_SPIDER_ENABLED`), поэтому в golden-check
> они в `CONDITIONAL` (обязательны только при запущенном spider).

> Метрики наблюдаемости уровня «насыщенность и доступность» (per-status
> ответы, in-flight, очередь, NATS-связь, health-готовность) и метрики
> rate limiter подробно разобраны в разделах выше — они являются базой для
> алертинга (см. «Насыщенность и доступность» в разделе Rate limiting).

---

## Статус-страница сервисов (`/stats`, без веб-GUI)

Для оперативной оценки состояния без веб-GUI у `l2-proxy` и `l2-worker`
есть самодостаточная HTML-страница, сгенерированная прямо из Prometheus-
реестра текущего процесса (`build_stats_html` в `src/stats_page.hpp`):

| Сервис | URL | Порт |
|---|---|---|
| `l2-proxy` | `http://localhost:29002/stats` (или через nginx `:28443/stats`) | 29002 (внутри сети — 8888) |
| `l2-worker` | `http://localhost:19093/stats` | 19093 |

Особенности:

- **Баннер состояния** — `OPERATIONAL` (зелёный) / `DEGRADED` (красный),
  выводится из gauge `*.health_ready` и `*.nats_connected` (1/0): если любой
  `health_ready != 1` или (при наличии) `nats_connected != 1` — страница
  помечается как DEGRADED.
- **Плиточная сетка (tiles)** — каждая family реестра отображается компактной
  карточкой (название + help + до 6 серий значений gauge/counter, для
  histogram/summary — `count`/`sum`, с метками `ip`, `db`, `status`, …).
  Плитки свёрстаны через CSS-grid с `height:100vh; overflow:hidden`, поэтому
  вся страница влезает на экран **без вертикального скроллера**; у плотных
  family (per-IP, per-client-id) лишние серии скрываются пометкой `+N more`.
- **Спарклайны активности** — под значениями каждой плитки мини-график
  за последние N минут (по умолчанию 30, параметр `?window=N`, до 120). Данные
  берутся из **внутрипроцессного кольцевого буфера** (`MetricsHistory`):
  фоновый сэмплер раз в 15 с снимает значения registry, `/stats` лишь читает
  буфер — это дёшево и не зависит от числа открытий страницы (без обращений к
  VictoriaMetrics). Для counter и histogram/summary рисуется **скорость**
  (дельта/сек), для gauge — сырое значение. Представительная серия плитки —
  ненаклейменная (total) либо самая активная из размеченных.
- **Автообновление** каждые 5 c (`<meta http-equiv="refresh">`), офлайн-friendly
  (inline CSS, без внешних ресурсов).
- Источник данных — тот же реестр, что и у `/metrics`, поэтому страница и
  дашборды Perses никогда не расходятся.

> Сторонний доступ к `:19093` ограничьте сетью — на порту отдаётся только
> `/health/*` и `/stats` (без аутентификации).

---

## Дашборды (Grafana + Perses, генерация скриптом)

Оба UI читают **одни и те же** определения панелей из
`scripts/generate-grafana-dashboards.py` — это источник структуры панелей и
PromQL. Вручную панели не правятся — правится генератор:
- **Grafana** на `http://localhost:3000` (порт 3000, логин `admin/admin`) — дашборды
  заливаются через `scripts/generate-grafana-dashboards.py --correct-dashboards`;
- **Perses** на `http://localhost:8089` — нативный конвертер
  `scripts/generate-perses-dashboards.py` строит Perses-дашборды из тех же определений.

### Отчёты по Docker-реестрам (`http://localhost:8083`)

Сервис `registry-report-server` (`docker-compose.yml`, образ на базе Ubuntu 26.04,
порт 8083) — веб-UI для сбора и просмотра отчётов о **Artifactory Docker-реестрах**
(размеры, теги). Генерирует отчёт по выбранному repo-ключу (или его подмножеству),
сохраняет его на волюм `registry-reports` и показывает список проверенных с датой
плюс диаграммы распределения по размерам и числу тегов.

- Список проверяемых Artifactory repo-ключей — в `config/registries.json` (в git).
- Креды — из `.env` по `user_env`/`password_env` из конфига (одна read-only учётка
  `datp-replication-ro`, полный доступ к реестрам).
- Доступ к реестрам: `https://repos.dp.nlmk.com/artifactory/api/docker/<key>/v2/`.
- Имя файла отчёта = имя repo-ключа + дата (`<key>-<timestamp>.html`).
- Отчёты сохраняются в `REPORT_DIR` (default `/data`, волюм `registry-reports`).
- Диаграмма «Распределение по размерам» строится по всем repo-ключам из конфига
  (`/api/summary`), галочка «Показать все» добавляет репозитории вне конфига.
- Скрипт: `scripts/registry-report-server.py` (Dockerfile-стадия `registry-report-server`),
  CLI: `scripts/registry-report.py`.

> **Датасорс** (VictoriaMetrics, URL `http://victoria-metrics:8428`) создаётся
> обоими синк-скриптами: Grafana через API (`VictoriaMetrics`), Perses как
> глобальный `prometheus` (HTTP-прокси).

Дашборды и их UID:

| Дашборд | UID | Покрываемые метрики |
|---|---|---|
| Распределённая трассировка | `l2-distributed-tracing` | `l2_tracing_*` |
| Доставка ошибок в Sentry | `l2-sentry-delivery` | `l2_worker_sentry_events_sent_total` / `l2_worker_sentry_events_failed_total` / `l2_worker_sentry_queue_size` |
| Алерты (оповещения) | `l2-alerts` | `ALERTS` (состояние алертов, пишет `vmalert`) |
| L2 Прокси | `l2-proxy` | proxy + NATS + http-pool + rate limiter (global + per-IP) |
| L2 Воркер | `l2-worker` | все `l2_worker_*` |
| L2 Сервер | `l2-server` | все `l2_server_*` |
| SLO (уровень обслуживания) | `l2-slo-tracking` | availability / error budget |
| NATS-сервер | `nats-dashboard` | `gnatsd_*` (генерируется скриптом) |
| NGINX Метрики | `nginx-metrics` | nginx `stub_status` (из `grafana-nginx.json`) |

Скрипт генерирует панели для **всех** метрик, эмитируемых C++ (`l2_*`), и не ссылается на несуществующие метрики. Заголовки дашбордов и панелей — на русском. Проверка структуры без сети: `python3 scripts/generate-grafana-dashboards.py --check`.

### Perses-дашборды (`http://localhost:8089`)

Perses — статичный контейнер, файловая БД, без залогина: проект `l2`,
глобальный Prometheus-датасорс `prometheus` (HTTP-прокси на
`http://victoria-metrics:8428`). Дашборды строятся **нативно** — конвертер
`scripts/generate-perses-dashboards.py` берёт те же определения, что и
генератор, поэтому панели, PromQL и метрики не расходятся (это проверяется в
offline-гейте и в `scripts/metrics-consistency-check.py`):

```bash
python3 scripts/generate-perses-dashboards.py              # нативный конвертер + синк на :8089
python3 scripts/generate-perses-dashboards.py --check      # offline-проверка конвертера (без сети)
python3 scripts/generate-perses-dashboards.py --output-dir ./monitoring/perses/generated  # GitOps-экспорт
```

### Grafana-дашборды (sidecar, `GRAFANA_URL` может указывать на другой хост)

Grafana (порт 3000, образ `grafana/grafana:13.3.2`, логин `admin/admin`, named
volume `grafana-storage`) — один из UI. Дашборды и Prometheus-датасорс
(proxy на VictoriaMetrics) накатывает **sidecar-контейнер**
`grafana-dashboards-sync` (сервис в `docker-compose.yml`, стадия `grafana-sync`
в `src/Dockerfile`): при старте ждёт готовность Grafana по `GRAFANA_URL`,
запускает `generate-grafana-dashboards.py --correct-dashboards` и завершается
(`restart: on-failure`). Grafana может находиться **на другом хосте** — просто
укажите `GRAFANA_URL` (например `http://grafana-host:3000`).

Ручной синк с хоста — так же, как делает sidecar:

```bash
GRAFANA_URL="http://localhost:3000" GRAFANA_USER=admin GRAFANA_PASSWORD=admin \
  python3 scripts/generate-grafana-dashboards.py --correct-dashboards
python3 scripts/generate-grafana-dashboards.py --check      # offline-проверка (без сети)
python3 scripts/generate-grafana-dashboards.py --output-dir ./grafana/generated  # GitOps-экспорт
```

`rebuild-and-run.sh` после поднятия стека синкает Perses (нативно) и
запускает sidecar для Grafana. Живое сравнение `scripts/compare-grafana-perses.py`
и `scripts/test-grafana-generator.sh` оставлены в репозитории для проверки
паритета панелей между двумя UI.

Сервис `perses` в `docker-compose.yml` слушает `8089:8080` (volume `perses-data`);
сервис `grafana` слушает `3000:3000` (volume `grafana-storage`); сервис
`grafana-dashboards-sync` — одноразовый sidecar. После `./rebuild-and-run.sh`
дашборды пересоздаются сами (PUT-идемпотентно для Perses, `--correct-dashboards`
для Grafana). Режим `--mode migrate` (через `POST /api/migrate`) оставлен как
fallback.

**Замечание про «пустые» панели.** Панели используют фиксированные окна `rate[1m]`/`rate[5m]`
(как и раньше): если счётчик события не рос в окне (например, нет 4xx/5xx при здоровой
нагрузке, нет дубликатов, NATS-ретраев или per-client трафика) — панель не рисует линию. Это не
баг конвертера: при появлении соответствующего трафика панель заполняется.

### Мониторинг и алерты (VictoriaMetrics + vmalert)

Стек использует **VictoriaMetrics** (`victoria-metrics:8428`) + `vmagent` (`8429`) вместо Prometheus. Правила оповещений вычисляет **vmalert** (`victoriametrics/vmalert`, порт `8880`), поднятый в `docker-compose.yml`.

Правила лежат в **`alerts/l2-alerts.yml`** (формат Prometheus alerting rules) — 35 правил в трёх группах:

| Группа | Что покрывает | Примеры правил |
|---|---|---|
| `l2-proxy` | граница прокси: отказы, лимиты, очередь задач, NATS, латентность, сгорание бюджета ошибок | `L2ProxyErrorBudgetBurnFast`, `L2ProxyTaskQueueRejected`, `L2ProxyNatsDisconnected` |
| `l2-worker` | воркер: готовность и связь с NATS, circuit breaker, вызовы L2, ретраи, пул БД, валидация и разбор запросов | `L2WorkerNotReady`, `L2WorkerNatsDisconnected`, `L2WorkerCircuitBreakerOpen`, `L2WorkerInvalidJson` |
| `l2-common` | общие: рендер `/metrics` и `/stats`, потери и недоставка спанов/Sentry, битый `traceparent`, HTTP-пул, crash-дампы, здоровье истории метрик | `L2MetricsRenderSlow`, `L2HttpPoolAcquisitionSlow`, `L2SentryDeliveryFailing`, `L2CommonCrashDumpWritten` |

| Что | Как устроено |
|---|---|
| Вычисление | `vmalert` читает правила из файла и перечитывает его раз в минуту (`--configCheckInterval=1m`) |
| Источник данных | VictoriaMetrics (`victoria-metrics:8428`) — те же данные, что на дашбордах |
| Уведомления | `--notifier.blackhole`: Alertmanager в стеке нет, наружу ничего не отправляется |
| Видимость | `vmalert` пишет состояние алертов в VictoriaMetrics (`--remoteWrite.url`) → метрика `ALERTS` → дашборд «Алерты (оповещения)» (`l2-alerts`) |
| Активные алерты | `curl http://localhost:8880/api/v1/alerts` |

> **Почему алерты вернулись.** До раунда 196 они уже были в стеке и были удалены: правила вычислялись с `--notifier.blackhole`, а **сработавший алерт никто не видел** (Alertmanager в стеке нет). Закрыто именно это — состояние алерта теперь пишется в VictoriaMetrics и видно на дашборде (и в Perses). Для настоящих уведомлений достаточно подключить внешний Alertmanager: `vmalert` уже умеет слать в `-notifier.url`, менять в compose ничего не нужно.

Пороги правил **мягче** целей SLO (доступность 99.9%, P95 < 50 мс, P99 < 100 мс на дашборде `l2-slo-tracking`): SLO — это цель, а не «сбой». По бюджету ошибок пороги совпадают с дашбордом — сгорание ×20 к SLO это critical, ×5 — warning.

### Какие метрики намеренно без алертов

Аудит round 202: в каталоге 117 метрик, правила используют 47 семейств. Остальные — не забытые, а осознанно оставленные без правил: алерт оправдан, только если у события есть **действие** и **порог**, а не просто число на дашборде.

| Категория | Метрики | Почему без правила |
|---|---|---|
| Объёмы и размеры | `*_bytes_received_total`, `*_bytes_sent_total`, `*_request_size_bytes`, `*_response_size_bytes`, `l2_worker_l2_response_size_bytes`, `l2_worker_in_flight_requests` | это трафик, а не сбой: рост байтов — следствие нагрузки. Правило на объём срабатывает на каждом пике RPS и не имеет действия. |
| Счётчики-знаменатели и производные | `*_requests_total`, `*_responses_total`, `l2_worker_requests_processed_total`, `l2_worker_db_requests_total`, `l2_proxy_nats_requests_total`, `l2_http_pool_client_{acquisitions,releases}_total`, `l2_proxy_task_queue_enqueued_total` | сами по себе не означают проблему; их аномалии видны через ratio/P95-правила (`L2WorkerL2CallErrorRatioHigh`, `L2HttpPoolAcquisitionSlow`, `L2ProxyTaskQueueSaturated`). |
| Внутренние латентности без SLO | `l2_proxy_nats_{request,poll_attempt}_duration_seconds`, `l2_worker_db_{pool_acquire,query}_duration_seconds`, `l2_tracing_{send_latency,queue_time,last_send}_seconds` | латентность транспорта уже покрыта пользовательскими P95/P99 на границе (`L2ProxyLatencyP95High`, `L2WorkerLatencyP95High`); отдельный порог на внутренний хоп даёт шум без действия. DB-гистограммы относятся к опциональному профилю `postgres`. `l2_proxy_task_queue_wait_seconds` — исключение: это не транспортный хоп, а собственное время ожидания потока, поэтому у него есть отдельное правило `L2ProxyTaskQueueWaitP99High`. |
| Пер-клиент и пер-IP разбивки | `l2_proxy_per_client_id_*`, `l2_proxy_per_ip_*`, `l2_worker_duplicate_requests_total`, `l2_proxy_duplicate_{requests,posts_detected}_total`, `l2_proxy_duplicate_tracked_clients` | кардинальность зависит от числа клиентов: правило потребовало бы порога «на клиента» и шумело бы. Общий всплеск отказов ловит `L2ProxyRejectionSpike`, лимиты — `L2ProxyRateLimitRejections`. |
| Дубли-агрегаты | `l2_worker_l2_errors_total`, `l2_worker_processing_validation_errors_total`, `l2_worker_circuit_breaker_rejected_total`, `l2_per_ip_rate_limiter_rejected_total` | те же события уже в разбитых семействах (`l2_worker_l2_call_errors_total`, `l2_worker_request_validation_errors_total`), а fast-fail в OPEN — следствие `L2WorkerCircuitBreakerOpen`, а не отдельная причина. |
| Потеря кардинальности | `l2_proxy_per_client_id_dropped_labels_total` | TTL-эвикция — нормальный churn клиентов, а метки `reason` нет: cap и TTL не разделить, правило «счётчик вырос» горело бы постоянно. Значение видно на дашборде. |
| Готовность и жизненный цикл | `l2_common_build_info`, `*_health_ready`, `l2_proxy_not_ready_total`, `l2_worker_graceful_shutdown_seconds`, `l2_proxy_nats_subscriptions` | `/health/*` опрашивает docker healthcheck, а неготовность прокси и воркера выводят `L2ProxyNatsDisconnected` и `L2WorkerNotReady`; `build_info` — версия, `graceful_shutdown_seconds` — одно событие при остановке. |
| `l2-server` | все `l2_server_*` | режим `l2-server` — тестовый стаб для проверки воркера, не продакшен; его метрики экспонируются для отладки и в алерты не заводятся. |

Отдельно про БД-шлюз: `l2_worker_db_gateway_ready{db=...}` намеренно без алерта, потому что профили `postgres`/`oracle` опциональны — в дефолтном стеке шлюз не поднят, gauge равен `0`, и правило `min(...) < 1` горело бы всегда. Готовность шлюза проверяет e2e-гейт `scripts/ci-gate.sh`, а не алерт.

### Проверка правил оповещения

Правила — шестое место, где встречается имя метрики (C++, генератор, Perses, README, golden check), поэтому у них свой гейт:

```bash
python3 scripts/alerts-consistency-check.py --offline   # без контейнеров
python3 scripts/alerts-consistency-check.py --runtime   # + VictoriaMetrics и vmalert
```

Что проверяется:

- **каждая метрика в `expr` зарегистрирована в C++** — правило на переименованную или удалённую метрику не «молчит вечно», а валит гейт;
- **у правила есть `for`, `labels.severity`, `labels.service`, `annotations.summary/description/runbook`** — алерт без инструкции «что делать» бесполезен;
- **PromQL валидна** (в runtime-режиме — запросом в VictoriaMetrics), а `vmalert` загрузил правила и не накопил ошибок вычисления.

Гейт висит в `scripts/ci-gate.sh` (offline + runtime) и гоняется через pre-commit.

### Выбор виртуальных машин

Стек может разворачиваться на нескольких ВМ. Во всех дашбордах есть одна переменная **Виртуальная машина** (`$vm`): на каждой ВМ развёрнут один экземпляр каждого сервиса (proxy/worker/nats/nginx), поэтому **метрики на всех досках показываются только одной ВМ** — выбор узла обязателен (по умолчанию — первая ВМ из списка), мультиселекта нет.

Label `vm` добавляет **vmagent при скрейпе** из переменной окружения `VM_NAME` (placeholder `%{VM_NAME}` в `scripts/vmagent.yml`). По умолчанию `VM_NAME` берётся из hostname узла — см. `rebuild-and-run.sh`:

```bash
export VM_NAME="${VM_NAME:-$(hostname)}"   # rebuild-and-run.sh
VM_NAME=my-node ./rebuild-and-run.sh        # переопределение на конкретной ВМ
```

Все PromQL-выражения фильтруются как `{vm=~"${vm:regex}"}`.

---

## Нагрузочное тестирование (baseline)

Baseline зафиксирован 2026-08-06 на этом стеке через `python3 scripts/comprehensive-performance-test.py` (URL — через nginx, `http://localhost:28443`, запросы с payload метрик), переопределён 2026-09-08 после добавления tracing/Sentry-интеграции:

| Сценарий | Итерации × concurrency | RPS | p50 | p95 | p99 | Avg latency |
|---|---|---|---|---|---|---|
| Low Load | 20 × 5 | 346.13 | 15.90 ms | 23.54 ms | 23.54 ms | 15.43 ms |
| Medium Load | 50 × 10 | 545.43 | 28.17 ms | 53.96 ms | 55.53 ms | 31.16 ms |
| High Load | 100 × 20 | 455.89 | 50.04 ms | 90.60 ms | 114.33 ms | 51.14 ms |
| Stress Test | 200 × 50 | 415.55 | 117.91 ms | 238.53 ms | 299.75 ms | 129.04 ms |

Предыдущий baseline (2026-08-06): средний RPS ≈ 255, максимум ≈ 341; Low 204.01 / Medium 201.33 / High 275.78 / Stress 341.07. Текущий (2026-09-08): средний RPS ≈ **441**, максимум ≈ **545**, success rate **100%**, ошибок 0. Учтите: прогоны на этой машине заметно различаются (RPS по сценариям колебался от ~155 до ~545 между запусками) — сравнивайте не по одному прогону, а по тренду.

Замер 2026-09-12 (после рефакторинга proxy-init/exposer, код hot path не менялся): 2000×100 — p50 205ms, p95 324ms, p99 414ms, 0 ошибок; 5000×200 — p99 ~1s, p999 ~10s. Вывод: хвост растёт только когда concurrency превышает пул воркера (`L2_WORKER_THREADS=128`, см. `l2_worker_queue_size`/`in_flight` метрики) — это queueing, не регрессия. Держать concurrency ≤ ~100 для p99 < 500ms либо крутить `L2_WORKER_THREADS`.

Перцентили латентности измеряются **реально на клиенте** (`message_counter.py` замеряет время каждого запроса и печатает `Latency p50/p95/p99/avg/min/max`), а не оцениваются по RPS. Полные результаты каждого прогона сохраняются в машинно-читаемый отчёт `scripts/perf-report.json` — используйте его для регрессионного сравнения (например, `worst p99` по сценариям).

Для регрессионного сравнения: `scripts/performance-regression-test.sh` (см. его `--help`). После изменений кода перезапускайте baseline и сравнивайте RPS/success rate и перцентили с таблицей/`perf-report.json` выше.

---

## Юнит-тесты

Тесты компилируются и запускаются внутри Docker-контейнера на стадии `builder` (auc:
`./rebuild-and-run.sh` собирает образ и прогоняет `test_components` + `test_proxy_core`).

```bash
# Полная сборка + все тесты + e2e + health-check (≈ 5–8 мин)
./rebuild-and-run.sh

# Только e2e после поднятого стека
python3 message_counter.py --iterations 1 --concurrent 1
python3 scripts/db-gateway-e2e-test.py   # 7/7 проверок
python3 scripts/sentry-e2e-test.py       # PASS/FAIL
```

**Текущие счётчики** (после раундов 11b–13e):

| Тестовый бинарь | Test cases | Assertions | Фокус |
|---|---|---|---|
| `test_components` | 344 | 1 470 | Core-компоненты (см. ключевые модули ниже) |
| `test_proxy_core` | 74 | 743 | Интеграция (request lifecycle, NATS, DB) |

**Ключевые модули, покрытые юнит-тестами:**

| Модуль | Файл | Тесты (примеры) |
|---|---|---|
| `jaeger/logger.cpp` | `test_trace_logger.cpp` | Батчинг, queue-full, retry/backoff, сэмплинг, traceparent/baggage |
| `sentry_client.cpp` | `test_sentry_client.cpp` | DSN-парсинг, envelope-доставка, все уровни, транспортный flush |
| `http_client.cpp` | `test_http_pipeline.cpp` | HTTPS-путь, pool.acquire timeout, stale eviction, invalid release |
| `common_utils.cpp` | `test_components.cpp`, `test_coverage_ext.cpp` | error categorizer, log_body_preview, MetricsHistory, escape_html, sparkline SVG |
| `circuit_breaker.cpp` | `test_components.cpp` | set_gauge, set_counters, state transitions |
| `rate_limiter_per_ip.hpp` | `test_components.cpp` | per-IP burst, LRU-вытеснение, TTL-cleanup, get_per_ip_stats |
| `config.cpp` | `test_components.cpp` | Env-parsing, validations |
| `db_query_executor_postgres.cpp` | `test_db_live.cpp` | init/ping/select, DDL, типы, параметры, timeout, pool-exhaustion, broken-conn |
| `db_query_handler.cpp` | `test_db_live.cpp` | live-роутинг query/ping/implicit-db, partial init, multi-executor 404 |

Запуск clang-tidy (после изменений):

```bash
./scripts/run-clang-tidy.sh              # lint только изменённых файлов
./scripts/run-clang-tidy.sh --all        # весь проект (медленно, ~20 мин)
```

Запуск cppcheck (после изменений):

```bash
./scripts/run-cppcheck.sh                # только изменённые файлы
./scripts/run-cppcheck.sh --all          # весь проект
```

Гейтится по severity `error/warning/performance/portability` в проектных файлах.
Находки в вендорных заголовках (`httplib`, `base64`, `nats`, `odpi`, `json`,
`prometheus-cpp`) подавляются списком `src/cppcheck-suppressions.txt`. Оба
инструмента автоматически запускаются в pre-commit (пропуск:
`SKIP_CLANG_TIDY=1` / `SKIP_CPPCHECK=1`) и вручную через `--all`; в CI не
гоняются (нужен Docker daemon).

---

## Покрытие юнит-тестов (coverage)

Отчёт покрытия строится в Docker-образе (стадия `coverage` в `src/Dockerfile`): проект компилируется с `--coverage`, прогоняются `test_components`/`test_proxy_core`, затем `gcovr` рендерит HTML-отчёт. Утилиты `gcovr`/`lcov` на хосте **не нужны**.

```bash
./scripts/run-coverage.sh            # отчёт в <repo>/coverage-report/ (git-ignored)
./scripts/run-coverage.sh /tmp/cov   # указать свой каталог
```

Построчный отчёт (для анализа покрытия отдельных строк):

```bash
# Cobertura XML (gcovr внутри контейнера coverage)
docker run --rm --entrypoint gcovr http-data-diod:coverage \
  --object-directory /app/build-cov --root /app \
  --filter '/app/.*\.(cpp|hpp|h)$' \
  --exclude '/app/prometheus-cpp/.*' \
  --exclude '/app/httplib/.*' \
  --exclude '/app/base64/.*' \
  --xml --gcov-ignore-errors=all > /tmp/cov.xml
```

**Гейты покрытия** (стадия `coverage` в `src/Dockerfile`, три вызова `gcovr`;
коды выхода гейтов складываются, поэтому падает сборка coverage-образа):

| Гейт | Порог | Текущее значение |
|---|---|---|
| `--fail-under-line` — строки по проекту | 90% | **94.45%** (15908/16842) |
| `--fail-under-branch` — ветви по проекту (полный scope) | 40% | **41.21%** (30989/75193) |
| `--fail-under-branch` — ветви только production-файлы (без `test_*.cpp`) | 50% | **53.26%** (7251/13614) |
| пер-файловый гейт регрессии (см. ниже) | без снижения | 80 production-файлов в baseline |

**Пер-файловый гейт регрессии** — `scripts/coverage-regression-check.py`,
запускается из `scripts/run-coverage.sh` сразу после отчёта. Сверяет построчное
покрытие каждого production-файла с закоммиченным `docs/coverage-baseline.json`.
Гейт падает, когда в файле стало **больше непокрытых строк** — это настоящая
потеря покрытия (часть кода перестала выполняться). Просевший при этом процент
без роста непокрытых строк — это **сдвиг структуры**: строки переехали в другой
файл (например, в общий заголовок), знаменатель файла сократился, а потери
покрытия нет; такой случай печатается как `SHIFT`, но гейт не роняет (иначе
любое перемещение кода между файлами давало бы ложно-красный прогон).
Новый production-файл, которого нет в baseline, роняет гейт только если в нём
есть непокрытые строки; полностью покрытый новый файл — напоминание обновить
baseline. Тестовые TU (`test_*.cpp`) не сравниваются — их контролируют глобальные
гейты. Принять изменения нужно осознанно, вместе с кодом:

```bash
python3 scripts/coverage-regression-check.py --update   # обновить baseline
python3 scripts/coverage-regression-check.py            # только проверить
python3 scripts/coverage-regression-check.py --max-drop 0.5   # порог отчёта о сдвиге
```

**Архитектура замера покрытия.** Замер `coverage` (запускается вручную
`scripts/run-coverage.sh`, в CI не гоняется — нужен Docker daemon и arm64)
намеренно крутится на arm64 — той же архитектуре, на которой снят
`docs/coverage-baseline.json` (машина разработчика, linux/arm64, 4 vCPU). gcov
приписывает часть исполняемых строк по-разному на разных таргетах: при том же
исходнике и той же версии gcc на amd64 `http_client.cpp` давал 101 исполняемую
строку вместо 97, а `config.cpp` — 577 вместо 574. Из-за этого пер-файловый гейт
на amd64-раннере с самого появления baseline (раунд 74) показывал ложные
регрессии: пять файлов теряли ровно по одной покрытой строке
(`common_utils.cpp`, `db_query_executor_oracle.cpp`, `header_utils.hpp`,
`http_client_pool.cpp`, `in_flight_tracker.hpp`), а `config.cpp`/`http_client.cpp`
ещё и меняли общее число строк (до −1.9 п.п.). Покрытие это замер, а не проверка
поведения, и строгий пер-файловый гейт возможен только на архитектуре baseline.

**Ветвевое покрытие (branch):**

| Замер | Branch |
|---|---|
| Полный (включая инстанцирование шаблонов в тестовых файлах) | 41.20% |
| Только project-файлы (без `test_*.cpp`) | 51.73% |

```bash
# ветвевой отчёт gcovr (внутри контейнера coverage; HTML-детали в coverage-report/branch.*)
docker run --rm -v $PWD/coverage-report:/out --entrypoint gcovr http-data-diod:coverage \
  --object-directory /app/build-cov --root /app \
  --filter '/app/.*\.(cpp|hpp|h)$' \
  --exclude '/app/prometheus-cpp/.*' --exclude '/app/httplib/.*' --exclude '/app/base64/.*' \
  --branch --gcov-ignore-errors=all --html --html-details -o /out/branch.html
```

Ветвевой показатель сильно занижен тестовыми сборочными единицами
(`test_*.cpp` дают ~48k ветвей из-за инстанцирования шаблонных хедеров) и
не покрывает эвристики, недостижимые модульными тестами (таймауты, сетевые
ошибки). Буквальные БД-экзекуторы закрываются живыми СУБД: postgres-экзекутор
и handler доехали живьём в раунде 72 (`test_db_live.cpp`, временный `initdb`
кластер в builder-образе): `db_query_executor_postgres.cpp` 53.3% ветвей
(88.5% строк), `db_query_handler.cpp` 55.6% ветвей (97.6% строк). Единственный
не закрытый экзекутор — `db_query_executor_oracle.cpp` (6.6% ветвей, 14.9%
строк): живого Oracle в alpine-образе нет, нужна территория e2e. NATS-часть
уже доехана живым nats-server через `test_nats_live.cpp` (раунд 71):
`nats_poll_service.cpp` 41.2%, `nats_client.cpp` 46.2% ветвей и 84.2% строк.
Гейты по ветвям: полный scope ≥40%, production-only (без `test_*.cpp`)
≥45% — тестовые TU не маскируют дыры в боевых путях.

**Текущие цифры** (обновлено в раунде 73):

| Модуль | Строк покрыто | Комментарий |
|---|---|---|
| `logger.hpp` | 95% | JSON/Text-форматтеры, correlation-контекст, уровни, init (JSON+LOG_LEVEL) |
| `tracing_helpers.hpp` | 98% | TraceContextHelper, make_span_and_traceparent, log_incoming_span |
| `db_query_executor.hpp` | 100% | Интерфейс + default is_ready |
| `rate_limiter_per_ip.hpp` | 95% | пер-IP изоляция, LRU, TTL, max_ips=0 reject |
| `trace_logger.cpp` | 88.3% | Включая sender_loop, queue-full, retry |
| `sentry_client.cpp` | 94.3% | HTTP-доставка, DSN, все уровни |
| `http_client.cpp` | 95.7% | HTTPS/SSL-ветка, connection pool |
| `common_utils.cpp` | 96.2% | Error categorizer, trace context, MetricsHistory |
| `circuit_breaker.cpp` | 98.3% | set_gauge, set_counters, state transitions |
| `request_data_preparer.cpp` | 94.7% | |
| `config.cpp` | 97.1% | |
| `nats_client.cpp` | 84.2% | live-брокер (test_nats_live.cpp): request/reply, headers, reconnect, fail-fast; auth/TLS-ветки setup_options, connect-до-появления-брокера; флакает только 1 racing warn-строка |
| `l2_worker_nats.cpp` | 83.7% | live-брокер: run-loop, reconnect+subscription-refresh после рестарта брокера, dedup, send_nats_response_impl |
| `nats_poll_service.cpp` | 88.0% | live-брокер: round-trip, no-responders, пустой ответ, disconnected |
| `nats_push_service.cpp` | 93.1% | сериализация запроса (остаток — continuation-строки) |
| `db_query_executor_postgres.cpp` | 88.5% | live-postgres (test_db_live.cpp): init/ping/select, типы, параметры, timeout, pool-exhaustion, broken-conn |
| `db_query_handler.cpp` | 97.6% | live-роутинг query/ping/implicit-db, partial init, multi-executor 404 |
| **Общее по проекту** | **93.62%** | Гейт: строки ≥90%, ветви ≥40% (полный) и ≥45% (production-only), пер-файловая регрессия |

### Валидация под AddressSanitizer / LeakSanitizer / UBSan

Юнит-тесты и сервисы компилируются с санитайзерами через флаг `--asan`:

```bash
./rebuild-and-run.sh --asan   # ≈ 30–50 мин (ccache кэширует между запусками)
```

Это покрывает все маршруты, включая асинхронный `sender_loop` (JaegerLogger),
очередь на 10000 элементов (queue-full), HTTP-моки и thread join в деструкторах.
Логи санитайзеров пишутся в `./docker-memory-analysis/` (монтируется из контейнеров);
пустой каталог = ошибок нет.

**Важно:** после `--asan` production-образы заменяются на sanitizer-бинарники.
Для возврата запустите обычный `./rebuild-and-run.sh` (без `--asan`).

---

## Сборка образов: два профиля

Профиль задаётся переменной `BUILD_PROFILE` (в окружении или в `.env`, который
читают `rebuild-and-run.sh` и lint/coverage-скрипты):

| Профиль | Образы | apt в Ubuntu | pip | Что нужно |
|---|---|---|---|---|
| `public` (по умолчанию) | Docker Hub | стандартные источники дистрибутива | `https://pypi.org/simple` | интернет на машине, `.env` не нужен |
| `contour` | зеркало реестра (`REGISTRY`) | `APT_MIRROR` | `PIP_INDEX_URL` (зеркало PyPI) | `.env` с адресами зеркал контура |

Обычная сборка на машине с интернетом — `./rebuild-and-run.sh`: использует
публичные дефолты, даже если в `.env` остались старые адреса зеркал.

Для закрытого контура скопируйте `.env.example` в `.env`, установите
`BUILD_PROFILE=contour` и при необходимости переопределите `REGISTRY`,
`APT_MIRROR`, `PIP_INDEX_URL`, `BASE_IMAGE` (дефолты в `scripts/build-profile.sh`
соответствуют контуру dp.nlmk).

Тот же профиль автоматически используется при сборке builder-образа в
`scripts/run-clang-tidy.sh`, `scripts/run-cppcheck.sh`, `scripts/run-shellcheck.sh`
и при генерации покрытия (`scripts/run-coverage.sh`). В `Dockerfile`/`Dockerfile.test`
все ARG по умолчанию публичные; зеркала передаются только как build args.

---

## Замечание по диагностике и эксплуатации

При диагностике контейнеров и health-check'ов необходимо ориентироваться на NATS-контур:

- `nats-server` — транспорт сообщений
- `nats-exporter` — экспорт метрик NATS
- `l2-proxy` и `l2-worker` — прикладные сервисы
- `nginx`, `nginx-exporter`, `jaeger`, `perses`, `victoria-*` — сопутствующая инфраструктура

Отсутствие NATS-сервисов в активной конфигурации следует рассматривать как проблему эксплуатации, так как текущий контур работает через NATS.
