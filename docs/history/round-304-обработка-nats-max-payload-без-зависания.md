# Round 304: Обработка NATS_MAX_PAYLOAD без зависания воркера

## Проблема (инцидент 2.0.10)

Разбор трёх логов (воркер, прокси, NATS) показал механизм отказа:

1. Gant-запросы возвращают огромные ответы (средний 234 KB, до 942 KB).
2. Ответы публикуются в NATS **без сжатия**.
3. Прод-NATS (max_payload < 16 MB, вероятно дефолт 1 MB) отклоняет их: `Maximum Payload Exceeded`.
4. Воркер делал **3 retry** на мёртвый payload (`kSendMaxRetries=3`) → `NATS connection lost` → `NATS connection closed permanently` → `Worker lost connection to NATS`.
5. NATS-сервер **сам отключает воркера как Stale** (не отвечает на PING из-за reconnect loop).
6. Переподключившийся воркер **не подписывается заново** на `service.proxy` → прокси публикует 154K запросов в пустоту → `No responders available` → клиенты висят → сервис мёртв.

**Корень**: повторная отправка (retry) ответа, который **никогда не поместится** (NATS_MAX_PAYLOAD), плюс разрыв соединения из-за отклонённого payload.

## Решение

### 1. `NatsClient` — методы, возвращающие код статуса без разрыва соединения

`src/nats_client.{hpp,cpp}`:
- добавлены `publish_status(subject, data)` и `publish_with_headers_status(subject, data, headers)`, возвращающие `natsStatus` **без** `mark_disconnected` (отклонённый oversize-пакет не должен рвать здоровое соединение).
- существующие `publish`/`publish_with_headers` (bool + mark_disconnected) сохранены для остальных мест.

### 2. Воркер: NATS_MAX_PAYLOAD обрабатывается отдельно, без retry

`src/l2_worker_nats.cpp`, `send_nats_response_impl`:
- публикация переведена на `publish_status`/`publish_with_headers_status`.
- `NATS_OK` → успех.
- **`NATS_MAX_PAYLOAD`** → `Logger::error` «NATS response rejected: payload exceeds the broker max_payload limit, dropping message», инкремент метрики `{status="max_payload"}`, **return без retry и без разрыва**.
- прочие ошибки (транзиентные) → bounded retry как раньше.

### 3. Метрика `l2_worker_nats_publish_errors_total{status}`

- C++ (`src/app_context.{hpp,cpp}`): `WorkerMetrics::m_nats_publish_errors_total` (family counter, label `status` = `max_payload`/`other`).
- README.md (описание воркера + таблица каталога).
- `scripts/metrics-golden-check.py`.
- Дашборд `scripts/generate-grafana-dashboards.py`: серия `sum(rate(...{status="max_payload"}[1m]))` в панели «Очередь воркера».
- Алерт `L2WorkerNatsPublishMaxPayload` (warning, `sum(rate(...{status="max_payload"}[5m])) > 0`, for 5m).

### 4. Тестовый endpoint `/test-big` на l2-server

`src/server_handler.cpp`, `handle_post`: `/test-big` возвращает 2 MiB body — для эмуляции payload-exceeded end-to-end. Не доступен ни одним продакшен-маршрутом.

### 6. Русификация дашбордов Grafana

`scripts/generate-grafana-dashboards.py`: переведены на русский и сделаны понятнее легенды и заголовки панелей:
- легенды: `queue`→«задач в очереди», `capacity`→«ёмкость очереди», `ready`→«готов», `in-flight`→«в обработке», `enqueued/s`→«принято задач/с», `rejected/s`→«отклонено/с», `HIT/с`→«попадание в кеш/с», `MISS/с`→«промах кеша/с», `wait p99`→«ожидание в очереди, p99», `poll p99`→«ожидание NATS, p99», `attempts/req`→«попыток на запрос», `drain, c`→«время дренажа, с», `healthy`→«здоров»;
- новая серия метрики `l2_worker_nats_publish_errors_total{status="max_payload"}` в панели «Очередь воркера» — легенда «сброшено ответов (больше max_payload)/с»;
- заголовки: `Task queue wait (proxy)`→«Ожидание в очереди задач (прокси)», `Task queue (enqueued/rejected)`→«Очередь задач (принято/отклонено)», `Task queue depth (proxy)`→«Глубина очереди задач (прокси)», `NATS poll attempt duration`→«Длительность попытки запроса NATS», `NATS poll retry wait`→«Пауза перед повтором запроса NATS», `Per-IP отслеживаемые IP`→«Отслеживаемые IP».

### 5. Тесты (`src/test_nats_live.cpp`)

- `NatsClient: oversized publish returns NATS_MAX_PAYLOAD and keeps the connection alive`: тестовый nats-server (стоковый max_payload 1 MiB) отклоняет 2 MiB publish через `publish_with_headers_status` → `NATS_MAX_PAYLOAD`, после чего маленький publish успешен (соединение живо).
- `L2Worker: an oversized NATS reply is dropped without stalling the worker`: backend `/api/big` возвращает 2 MiB, воркер сбрасывает ответ, затем продолжает обслуживать `/api/value`.

## Эмуляция (реальный NATS 1 MB + l2-server /test-big)

Временный конфиг nats-server с `max_payload: 1048576` (1 MB), запрос через прокси `:29002/test-big`:

- `/test-big` → воркер получил 2 MB от l2-server, NATS отклонил → воркер **сбросил** ответ (лог `payload exceeds the broker max_payload limit, size=2097664`), прокси получила `504 Timeout waiting for response`.
- метрика `l2_worker_nats_publish_errors_total{status="max_payload"}` = 1.
- **следующий `/api/value` → HTTP 200** — воркер не вешается.

## Тесты

- `rebuild-and-run.sh` — сборка зелёная (l2-worker/l2-proxy/l2-server/nats-server healthy).
- `message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `metrics-consistency-check.py --offline` — 128 метрик согласованы.
- `run-clang-tidy.sh` — чисто.
- `run-cppcheck.sh` — чисто.
- Эмуляция payload-exceeded (выше) — воркер жив.

Примечание: юнит-тесты `test_nats_live.cpp` не собраны (Catch2 отсутствует в builder-образе для продакшен-сборки; тестовый Dockerfile.test требует отдельного окружения). Код-тесты добавлены для последующего CI-прогона.
