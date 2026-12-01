# Раунд 283: прокси-кеш POST-ответов (C++-аналог nginx proxy_cache)

## Цель

В раунде 282 разобрали, почему nginx `proxy_cache` для POST дал 100% HIT на
`GantPool/GetGantDescr` (299 HIT / 2 MISS) и убрал thundering-herd при истечении
кеша. Этот раунд переносит ту же идею **внутрь l2-proxy**: повторные идентичные
POST-запросы (тот же method+path+body) должны отдаваться прямо из кеша, не
гоняя одинаковые тела через NATS/воркера к upstream.

## Что сделано

### Новый модуль `src/response_cache.{hpp,cpp}`

Бounded TTL-кеш на стороне прокси:

- Ключ — `method | path | sha256(body)`: хеширование тела держит ключ ограниченным
  даже для больших payload-ов, префикс method/path разделяет разные маршруты.
- В кеш кладётся **только HTTP 200** (зеркалит nginx `proxy_cache_valid 200`):
  транзиентные ошибки бэкенда (503) не замораживаются в кеше.
- LRU-вытеснение при достижении `m_max_entries` (0 = без лимита), TTL-истечение
  по steady-clock.
- Thread-safe: все состояние под мьютексом; `get` констентный, но может
  вытеснять истёкшие записи (TTL) и обновлять LRU-позицию.
- Синк вытеснений по причине (`ttl`/`cap`) — для метрик.

### Конфигурация (`config.hpp/cpp`, `.env.example`, `docker-compose.yml`)

- `PROXY_RESPONSE_CACHE_ENABLED=false` — выключен по умолчанию.
- `PROXY_RESPONSE_CACHE_TTL_MS=10000` — время жизни записи.
- `PROXY_RESPONSE_CACHE_MAX_ENTRIES=1000` — потолок записей (LRU).

### Интеграция в pipeline (`request_handler_pipeline.cpp`)

В `process_request` перед push в бэкенд:

- Для `POST` при включённом кеше — сначала `get()`: HIT отдаётся сразу без
  NATS-круга (счётчик `hits`); MISS — инкремент `misses` и обычный push.
- После успешного ответа (HTTP 200, не бинарный) — `put()` в кеш.

### Метрики (регистрация `app_context.cpp`, каталог README, дашборды)

- `l2_proxy_response_cache_hits_total` / `_misses_total` (counter).
- `l2_proxy_response_cache_entries` (gauge).
- `l2_proxy_response_cache_evictions_total{reason="ttl"|"cap"}` (counter family).

Две панели в дашборд l2-proxy: HIT/MISS rate и записи+вытеснения.

### Debug-эндпоинт

`GET /debug/cache` — JSON-отчёт `{enabled, entries, ttl_ms, max_entries}`; в
не-прокси-режиме или при выключенном кеше отвечает 404.

### Фильтр путей (nginx-like) и лог запросов

- `PROXY_RESPONSE_CACHE_PATH_FILTER` — необязательный POSIX-regex: кешируются
  только пути, ему соответствующие; остальные всегда MISS. Компилируется один
  раз при старте (`std::regex` в `ProxyContext::m_response_cache_path_regex`),
  валидируется при загрузке конфига (`is_valid_regex`). Пример для идемпотентного
  чтения: `GantPool/GetGantDescr`.
- `PROXY_RESPONSE_CACHE_LOG_REQUESTS` — когда `true`, каждый POST логируется с
  `path`/`body_sha256`/`body_size`/`cacheable`, чтобы выявить одинаковые тела и
  точно настроить кеш (какие клиенты шлют один и тот же GantPool-body).

### Юнит-тесты (`test_components.cpp`)

HIT/MISS по идентичному телу, различие по method/path, не-200 не кешируются,
TTL-истечение, LRU-вытеснение по capacity, выключенный кеш, отчёт по причинам
вытеснений, JSON-отчёт.

## Проверки

- `./rebuild-and-run.sh` — rc=0: сборка, health зелёные, golden 106/106,
  Perses 10/10, Grafana 10/10.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0 (потерь нет).
- `scripts/metrics-consistency-check.py --offline` — OK: registered=126
  dashboards=126 perses=126 readme=126 golden=126.
- `scripts/metrics-golden-check.py` — OK (106/106 families).
- Живой `/metrics` — 4 новые `l2_proxy_response_cache_*` присутствуют с нулевыми
  сериями; `/debug/cache` отвечает `{"enabled": false, ...}`.
