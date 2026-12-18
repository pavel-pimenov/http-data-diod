# round 313 — вынос дублирующегося кода в хелперы

## Задача

Проанализировать прод-код (без сторонних либ, тестов, Oracle-исполнителя) на
дубликаты и вынести повторяющуюся логику в общие хелперы, где это даёт ценность
без изменения поведения.

## Анализ

Проведён explore-агент по всей кодовой базе. Найдено 12 кандидатов. Кодовая база
уже прошла серьёзную дедупликацию (`json_response_utils`, `json_utils`,
`db_query_utils`, `common_utils`, RAII-гарды). Выбраны самые ценные и безопасные
(полные копии + один параметризованный цикл).

## Что сделано

### 1. `nats_client.cpp` — хелпер `nats_last_error_suffix`

Полный дубликат блока «прочитать `natsConnection_ReadLastError` и собрать
`; last error: ...`» в `connect()` и `on_async_nats_error()`. Вынесен в
анонимный namespace `nats_client.cpp` как `std::string nats_last_error_suffix(
natsConnection*)`.

### 2. `l2_worker_nats.cpp` — хелпер `publish_once` + единый try/catch

Дубликат блока publish (`publish_with_headers_status`/`publish_status`) в первом
вызове и ретрай-цикле `send_nats_response_impl`. Вынесен приватный метод
`L2Worker::publish_once(reply_to, payload, headers) -> natsStatus` в
`l2_worker.hpp`. Весь метод `send_nats_response_impl` обёрнут в единый try/catch
(исключения не ретраятся и не пробрасываются), семантика NATS_OK /
NATS_MAX_PAYLOAD / ретраи сохранена.

### 3. `request_handler_admin.cpp` — хелпер `serve_report_or_404`

Полный дубликат паттерна «если store отсутствует → 404, иначе вернуть report()»
в `handle_duplicates` и `handle_response_cache`. Вынесен приватный метод
`RequestHandler::serve_report_or_404(res, available, msg, report)` в
`request_handler.hpp`.

### 4. `main.cpp` — хелперы `make_mode_exposer` и `register_if_present`

- `make_mode_exposer(port, registry, app_ctx)` — полный дубликат
  `create_metrics_exposer(...)` + `refresh_crash_dumps` lambda во всех 4 режимах
  (proxy/worker/spider/server). Перенесён после `refresh_crash_dumps`.
- `register_if_present(exposer, collector)` — 4 почти идентичных
  `if (m_per_*_collector) { exposer->register_collectable(...) }` в `run_proxy`;
  шаблон по типу коллектора (Gauge/Counter/Histogram).

### 5. `string_utils.{hpp,cpp}` — хелпер `sanitize_filename`

Локальная lambda `safe` в `db_spider.cpp` (санитизация db/query имён в
file-safe сегменты). Вынесена в `string_utils.hpp` как
`std::string sanitize_filename(std::string_view)`; `db_spider.cpp` вызывает её.

### 6. `db_query_executor_postgres.cpp` — хелпер `build_pg_row`

Идентичный внутренний цикл построения строки (`PQgetisnull` / `PQftype` /
`pg_value`) в `execute_query` и `stream_query`. Вынесен в анонимный namespace
`build_pg_row(PGresult*, row, num_fields) -> json` (не в `db_query_utils.hpp` —
избегаем зависимости общего заголовка на libpq).

## Что НЕ тронуто (обосновано)

- Oracle `execute_query`/`stream_query` fetch-цикл — Oracle вне фокуса по
  правилам AGENTS.md.
- health-server в `run_worker`/`run_db_spider` — разные маршруты
  (`/health/ready`, `/stats`), вынос усложнит, а не упростит.
- NATS consume attrs / DB_execute span / health-ready — маргинальные, частично
  уже вынесены в `log_nats_consume_span`/`log_worker_response_span`.

## Проверка

`./rebuild-and-run.sh` — сборка зелёная (Build successful). Ядровые контейнеры
поднимаются вручную из-за известного внешнего конфликта порта 443 (l2-hub).
`message_counter.py --iterations 5 --concurrent 5` — 5/5 успешно.
