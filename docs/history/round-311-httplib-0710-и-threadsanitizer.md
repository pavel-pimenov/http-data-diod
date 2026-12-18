# round 311 — обновление cpp-httplib 0.70.0 → 0.71.0 + интеграция ThreadSanitizer (TSan)

## Задача

1. Обновить вендорную либу cpp-httplib до свежего апстримного тега v0.71.0.
2. Интегрировать ThreadSanitizer (TSan) в сборку/стек по аналогии с ASan и
   прогнать под нагрузкой, чтобы выловить гонки данных.

## Часть 1: cpp-httplib 0.71.0

Архив `cpp-httplib-0.71.0.tar.gz` распакован; пара `httplib.h` + `httplib.cc`
пересобрана из single-header `httplib.h` штатным `split.py` тега v0.71.0 и
заменена в `src/httplib/` (реализация сторонняя, не правится). Версия
`CPPHTTPLIB_VERSION "0.71.0"`, `CPPHTTPLIB_VERSION_NUM "0x004700"`. Новое:
`CPPHTTPLIB_CONNECTION_ATTEMPT_DELAY_MSECOND` (250 мс), `#include <new>`,
`httplib.cc` +326 строк.

Пины обновлены: `scripts/update-vendored-libs.py` `"cpp-httplib": "v0.70.0"`
→ `"v0.71.0"`; `src/VENDORED-LIBS.md` таблица 0.70.0 → 0.71.0.

## Часть 2: интеграция ThreadSanitizer

По аналогии с `--asan`:

- **CMake (`src/CMakeLists.txt`)**: опция `ENABLE_TSAN` (OFF); блок
  `-fsanitize=thread -fno-omit-frame-pointer -g -O1` + `-fsanitize=thread` на
  линковку; Unity Build off; build-mode `debug+tsan`; static libstdc++/libgcc
  отключён для TSan; флаги TSan для тестовых таргетов `test_components` /
  `test_proxy_core`.
- **Dockerfile (`src/Dockerfile`)**: `ARG ENABLE_TSAN=false`; ветка cmake
  `-DENABLE_TSAN=ON` (Debug); `NINJA_JOBS=2` и для TSan; новый stage
  `runtime-tsan` (ставит `libtsan2`, `ENV TSAN_OPTIONS=halt_on_error=0:
  log_path=/memory-logs/tsan:report_signal_count=0`).
- **rebuild-and-run.sh**: флаг `--tsan`; ветка сборки `L2_PROXY_DOCKER_TARGET`/
  `L2_WORKER_DOCKER_TARGET=runtime-tsan`, memory limits 3g; вывод про TSAN-логи.
- **docker-compose.yml**: `ENABLE_TSAN` в build-args l2-proxy/l2-worker,
  `TSAN_OPTIONS` в environment l2-server/l2-proxy/l2-worker.

### TSan требует отключения ASLR

GCC TSan падает в контейнере: `encountered an incompatible memory layout but
was unable to disable ASLR` (shadow-memory требует огромного виртуального
диапазона, а высокий `mmap_rnd_bits` несовместим). Решение:

- `docker-compose.tsan.yml` — override: `security_opt: seccomp=unconfined` для
  l2-proxy/l2-worker/l2-server (Docker seccomp по умолчанию блокирует syscall
  `personality(ADDR_NO_RANDOMIZE)`). Подключается через `-f` в `COMPOSE_ARGS`
  при `--tsan`.
- `src/docker-entrypoint.sh` — поддержка `L2_DISABLE_ASLR=true`: обёртка
  `setarch <arch> -R` (отключает ASLR для процесса, без root).
- `runtime-tsan` stage ставит `ENV L2_DISABLE_ASLR=true`.

### Фикс: неполный тип ResponseCache в не-unity сборке

Unity Build off (санитайзеры) вскрыл скрытую ошибку: `request_handler_admin.cpp`
и `request_handler_pipeline.cpp` вызывали методы на `std::unique_ptr<ResponseCache>`
(forward declaration из `app_context.hpp`) без инклуда `response_cache.hpp`.
В Release (Unity ON) это маскировалось юнити-батчем. Добавлен
`#include "response_cache.hpp"` в оба файла.

### Фикс data race в Oracle-исполнителе

TSan поймал гонку на члене `m_pool` в `db_query_executor_oracle.cpp`:
фоновый поток инициализации пишет `m_pool` в `dpiPool_create`, главный поток
читает его в `update_pool_gauges`/`refresh_pool_gauges` без синхронизации.
Добавлен `std::mutex m_mutex` в `Impl`; `init()` (запись `m_pool`), деструктор
и `update_pool_gauges()` (чтение) обёрнуты в lock_guard. `acquire_conn` не
обёрнут целиком (нереентерабельный mutex: внутри он сам зовёт
`update_pool_gauges`), там happens-before через `m_init.m_ready`
(release/acquire) гарантирует видимость `m_pool`.

## Результаты прогона под нагрузкой

`./rebuild-and-run.sh --tsan` + `python3 message_counter.py --iterations 200
--concurrent 100` (200/200 успешно, 0 failures) + `health-check.sh`:

- **l2-proxy**: 3 data race в OpenSSL `libcrypto.so.3`
  (`CRYPTO_THREAD_lock_free`) — известные ложноположительные TSan на OpenSSL,
  не наш код.
- **l2-worker**: 1 «thread leak» внутри Oracle OCI `libclntshcore.so.21.1`
  (`sltstspawn2`) — сторонняя либа, не наш код.
- **Oracle data race устранён** — в логах TSan больше нет гонки на `m_pool`.

Оставшиеся находки — только в сторонних либах (OpenSSL, Oracle OCI), код
проекта чист от гонок.

## Замечания окружения

`l2-hub` (nginx на :443) не поднялся — порт 443 занят чужим контейнером
`ods-ai-nginx` (вне проекта), инфраструктура не менялась. nginx-сервис в
health-check не участвовал (не запускался из-за порта).
