# Раунд 317: явная сигнализация ошибок NATS request, lock-инварианты drain и TSAN-прогон

Продолжение раунда 316: пункты 1–3 плана верификации (TSAN, сигнализация `request_with_headers`, аудит lock-инвариантов `subscribe/unsubscribe/drain`).

## 1. Явная сигнализация ошибок вместо пустого `NatsReply` (`src/nats_client.hpp/.cpp`, вызывающие)

`request_with_headers()` и `request_with_consume_span_id()` раньше превращали `std::nullopt` из `request_impl()` в пустой `NatsReply{}`/пару: вызывающий код не отличал «транспорт/протокольная ошибка» от «пустой ответ от респондера» и был вынужден лезть в `get_last_error()`.

- Оба метода возвращают `std::optional<NatsReply>` / `std::optional<std::pair<NatsReply, std::string>>`: `nullopt` = транспортная/протокольная ошибка, `NatsReply{.m_data=""}` = реально полученный пустой reply.
- `src/nats_poll_service.cpp`: при `nullopt` или пустом `m_data` outcome сбрасывается, дальше как и раньше работает `get_last_error()` для логирования/задержки resend.
- `src/request_handler_db_gateway.cpp`: `!nats_result || nats_result->first.m_data.empty()` → 503/504 по привычной схеме; `consume_span_id` и `reply` берутся из `*nats_result` только после проверки.
- Обновлены `src/test_nats_live.cpp` и `src/test_proxy_handlers.cpp` (включая тест с невалидным ключом заголовка: теперь проверяется `has_value() == false`).

## 2. Аудит lock-инвариантов `subscribe/unsubscribe/drain` (`src/nats_client.hpp/.cpp`)

Обнаружен реальный lock-order inverted deadlock: `drain_subscription_locked()`/`drain()` удерживали `m_connection.m_mutex` на время `natsSubscription_Drain()`/`natsConnection_DrainTimeout()`, которые ждут завершения in-flight delivery callback. Но callback может перезайти в тот же `NatsClient` (например, `NatsResponder` в `test_nats_live.cpp` вызывает `publish()` из колбэка), а `publish()` → `acquire_connection()` требует `m_connection.m_mutex`.

Исправление (без нового мьютекса, с сохранением pinning из раунда 316):
- `drain_subscriptions(lock, log_success)` под `m_connection.m_mutex` снимает снимок `{natsSubscription*, subject}`, **отпускает** mutex, вызывает `natsSubscription_Drain()` для каждого снимка и снова берёт mutex.
- `m_closing` стал эксклюзивным флагом теardown: выставляется до снятия блокировки, блокирует `acquire_connection()`, `subscribe()`, `connect()` (последний ждёт `m_op_cv` с предикатом `!m_closing`) и предотвращает рекурсивный `cleanup()` при `ensure_connected()` из колбэка во время drain.
- `destroy_connection_locked(lock, destroy_opts)` всегда сбрасывает `m_closing` и делает `notify_all()`; при `destroy_opts == true` (вызов из `cleanup()`) `natsOptions_Destroy()` выполняется до сброса `m_closing`, чтобы параллельный `connect()` не конфигурировал освобождаемый `natsOptions*`.
- `teardown_locked(lock, destroy_opts)` объединил `disconnect_locked()` и `cleanup()`; `drain()` также вызывает `natsConnection_DrainTimeout()` с отпущенным mutex.
- Добавлен live-регресс-тест «unsubscribe/disconnect do not deadlock with reentrant callback»: респондер публикует в тот же `NatsClient` из NATS delivery thread, пока другой поток шлёт сообщения и вызывается `unsubscribe()`/`disconnect()`.

## 3. Проверки

- `./scripts/run-clang-tidy.sh` — без ошибок/предупреждений в проектных файлах.
- `PROJECT_ROOT=$PWD SRC_DIR=$PWD/src ./scripts/run-cppcheck.sh` — без находок в проектных файлах.
- `./rebuild-and-run.sh` — зелёная сборка и запуск контейнеров на финальном коде (rc=0).
- `./health-check.sh all` — All health checks passed (4.8 ГБ свободно после очистки кэша сборки).
- `python3 message_counter.py --iterations 1 --concurrent 1` — 1/1, потерь и перепутанных ответов нет.
- `python3 scripts/metrics-consistency-check.py --offline` — 130/130; `python3 scripts/env-consistency-check.py` — OK (114/114); метрики/PromQL/дашборды/README не менялись.

**TSAN-прогон отложен:** `./rebuild-and-run.sh --tsan` был запущен, но прерван из-за заполнения `/` при медленной загрузке базовых образов (`docker buildx history rm --builder default --all` + `docker builder prune -af` освободили ~4.4 ГБ зависшего кэша). Локальный TSAN-прогон (`--tsan` + `message_counter.py --iterations 200 --concurrent 100`) остаётся отдельной задачей; регресс-тест на реентерабельный колбэк входит в обычный билд.

Вендорные либы, Oracle-исполнитель и l2-server не трогались.
