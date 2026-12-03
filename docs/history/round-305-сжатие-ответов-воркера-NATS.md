# Round 305: сжатие ответов воркера через NATS

## Что сделано

Добавлена опция сжатия NATS-ответов воркера (payload, который воркер
публикует обратно по reply-субжекту). Сжатие включается env-переменной
`NATS_COMPRESSION` и применяется только к ответам, чей размер превышает
порог `NATS_COMPRESSION_THRESHOLD` (по умолчанию 256 байт) — мелкие payload
сжимать невыгодно (накладные расходы).

## Параметры

- `NATS_COMPRESSION=none|gzip|zstd` (default `none` — сжатие выключено).
- `NATS_COMPRESSION_THRESHOLD` (default `256`) — минимальный размер payload
  (байт), начиная с которого применяется сжатие.
- Алгоритм выбирается строкой: `gzip` (через `zlib` `compress2`/`uncompress`)
  и `zstd` (через `libzstd`).

## Реализация

- Новый header-only модуль `src/nats_compression.hpp`: `from_string`,
  `to_label`, `compress`/`decompress` для gzip и zstd. На `Algorithm::kNone`
  и пустом входе — passthrough.
- В `L2Worker::send_nats_response_impl` (`l2_worker_nats.cpp`) сжатие
  применяется перед публикацией:
  - если алгоритм != `none` и `response_json.size() >= threshold` — сжимаем;
  - если сжатый payload меньше исходного — добавляем заголовок
    `X-Compression: gzip|zstd` и шлём через `publish_with_headers_status`;
  - если сжатие дало размер >= исходного (невыгодно) — шлём исходный без
    заголовка;
  - ошибка сжатия — warn-лог и отправка исходного payload.
- В `NatsClient::request_impl` (`nats_client.cpp`) reply распаковывается, если
  присутствует заголовок `X-Compression`: по алгоритму из заголовка
  `decompress` возвращает исходный JSON. Сбой распаковки — warn-лог, данные
  оставляются как есть.
- Константа заголовка `kCompressionHeader = "X-Compression"` в
  `NatsContract` (`json_utils.hpp`).

## Конфиг / env / compose

- `config.hpp`: `Worker` получил `m_nats_compression` ("none") и
  `m_nats_compression_threshold` (256).
- `config.cpp`: чтение `NATS_COMPRESSION` / `NATS_COMPRESSION_THRESHOLD` +
  валидация (`one_of {"none","gzip","zstd"}`).
- `docker-compose.yml`: `NATS_COMPRESSION` / `NATS_COMPRESSION_THRESHOLD`
  прокинуты в `l2-worker`.

## Наблюдаемость

- Новая метрика `l2_worker_nats_compressed_responses_total` (counter):
  ответы воркера, реально сжатые (payload превысил порог и сжатие дало
  выигрыш). Регистрация в `app_context.cpp`, каталог в README, PromQL-rate
  в панель «Очередь воркера» дашборда, список в `metrics-golden-check.py`.
- `scripts/metrics-consistency-check.py --offline` — OK (129 метрик
  согласованы).

## Сборка / зависимости

- `src/Dockerfile`: установлен `libzstd-dev` в builder-слой (раньше zstd
  приходил транзитивно через libssl3t64 только как runtime-либа).
- `src/CMakeLists.txt`: `find_package(zstd)` + линковка `zstd::libzstd_shared`
  в `l2-proxy` и `test_components`.

## Тесты

- `src/test_nats_compression.cpp` (Catch2): map-функции `from_string`/`to_label`,
  passthrough для `kNone`, round-trip gzip/zstd, сжатие повторяющегося payload
  (размер уменьшается), пустой payload, отказ на битых данных.

## Проверка

- `./rebuild-and-run.sh` — сборка зелёная (образы собраны).
- health: `l2-worker`/`l2-proxy`/`l2-server`/`nats-server` healthy.
- smoke: `message_counter.py --iterations 1 --concurrent 1` — success
  (нет потерь и пересечений ответов).
- Включённое сжатие (zstd, порог 64) — smoke success, метрика
  `l2_worker_nats_compressed_responses_total = 2` — сжатие реально работает,
  приёмная сторона корректно распаковала ответы.
- `scripts/metrics-consistency-check.py --offline` — OK.
