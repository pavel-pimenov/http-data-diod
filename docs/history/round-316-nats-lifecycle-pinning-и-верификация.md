# Раунд 316: NATS lifecycle pinning, bounded ping/close wait, тесты error-path и env-gate

Продолжение аудита после проверки вендорных либ (обновления не потребовалось: все пины совпадают с апстримом, кроме расхождения метаданных `nats.c`, которое намеренно не меняли). Выполнены пункты 1–4 предложенного плана (+ мелкий рефактор из прошлого шага).

## 1. Устранение окна UAF при жизни `natsConnection*` (`src/nats_client.hpp`, `src/nats_client.cpp`)

До фикса `acquire_connection()` возвращал сырой `natsConnection*` после отпускания `m_connection.m_mutex`: параллельный `disconnect()/drain()/cleanup()` мог закрыть/уничтожить соединение, пока `publish/request` ещё работал с указателем.

- Добавлены `std::atomic<size_t> m_active_ops{0}`, `bool m_closing = false`, `std::condition_variable_any m_op_cv` в `NatsClient::Connection`.
- `acquire_connection()` под `m_connection.m_mutex` проверяет `m_closing`/`m_conn` и инкрементирует `m_active_ops`; `release_connection()` декрементирует счётчик и при переходе к нулю под mutex уведомляет `m_op_cv` (исключает lost wakeup, не держит mutex на время cnats-вызова и не дедлокится с ожидателем).
- RAII `ConnPinGuard` (в `NatsClient`) guarantees балансировку pin на всех путях возврата, включая исключения и ошибки `natsMsg_Create`/`set_msg_headers` (дополнительный `release_connection()` в `prepare_message_with_headers()`).
- `destroy_connection_locked(std::unique_lock<std::mutex>&)` выставляет `m_closing = true`, ждёт `m_active_ops == 0` под `m_op_cv`, затем `Close/Destroy` и сбрасывает `m_closing`. `disconnect_locked()`/`cleanup()`/`drain()`/деструктор передают `unique_lock`.
- `connect()` переведён на `unique_lock`; добавлен повторный `m_shutdown`-чек под mutex (устранение TOCTOU fast-path); перед `sleep_for` между ретраями mutex отпускается.

## 2. Верификация и покрытие error-path (`src/test_nats_live.cpp`)

- Удалены три хвостовых «сырых» cnats-теста, дублировавших earlier Coverage и не использовавших `NatsClient`.
- Добавлены live-тесты:
  - rejection ответа с неизвестным `X-Compression` (соединение остаётся живым);
  - rejection битомного сжатого payload (заголовок `lz4`, невалидные данные);
  - конкурентный стресс `request`/`publish` на двух потоках + `disconnect`/`connect` на третьем (bounded, с финальным request для проверки переиспользуемости клиента) — эмпирическая проверка отсутствия UAF/краша.
- Существующие live-тесты уже покрывают `request` timeout (включая счётчик `timeouts`), `publish_with_headers_status` → `NATS_MAX_PAYLOAD`, empty reply, invalid subject/header key.

## 3. Семантика закрытия и ping (`src/nats_client.hpp`, `src/nats_client.cpp`)

- `ping()` вместо no-op статусного чека делает реальный bounded round-trip через `natsConnection_FlushTimeout` с pin соединения (таймаут = `m_connect_timeout_ms`, fallback 1000 мс); при ошибке вызывает `mark_disconnected`.
- `wait_for_closed_callback()` переведён с polling (5 мс) на `std::condition_variable` (`m_state.m_closed_mutex`/`m_closed_cv`, будится из `on_closed()`); при таймауте теперь пишется `Logger::warn` с `expected/delivered`.
- `disconnect()` не логирует «Disconnected from NATS server» при no-op (только `Logger::debug`); деструктор логирует «NATS client destroyed».

## 4. Env↔docker-compose гейт (`scripts/env-consistency-check.py`)

Гейт уже подключён в `scripts/ci-gate.sh offline`. Добавлен явный allowlist для `DB_SPIDER_CONFIG_FILE`, `DB_SPIDER_ENABLED`, `DB_SPIDER_INTERVAL_SECONDS`, `DB_SPIDER_OUTPUT_DIR`: код читает эти переменные, но сервис `l2-db-spider` в `docker-compose.yml` намеренно закомментирован (раунд 308), а чекер игнорирует комментарии — без allowlist был бы ложный fail.

## 5. Техдолг (`src/json_utils.hpp`)

Function-local `static const json g_empty_body` / `static const std::string g_empty` заменены на `inline const g_empty_json_object` / `g_empty_string` по правилам именования и без смены семантики/копий.

## Проверки

- `./rebuild-and-run.sh` — зелёная сборка и запуск контейнеров (актуальный код).
- `./health-check.sh all` — все проверки OK (после очистки dangling images/build cache: 5.2Г свободно на `/`).
- `python3 message_counter.py --iterations 1 --concurrent 1` — 1/1, потерь и перепутанных ответов нет.
- `./scripts/run-cppcheck.sh` — без finding в файлах проекта.
- `./scripts/run-clang-tidy.sh` — без ошибок/предупреждений в проектных файлах.
- `python3 scripts/metrics-consistency-check.py --offline` — 130/130.
- `python3 scripts/env-consistency-check.py` — OK (114/114).

Метрики/PromQL/дашборды/README не менялись; vendored-либы, Oracle-исполнитель и l2-server не трогались.
