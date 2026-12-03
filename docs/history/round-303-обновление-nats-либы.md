# Round 303: Обновление NATS C-клиента 3.15.0 → 3.16.0-beta

## Что сделано

Пользователь положил свежий исходник `nats.c-main.zip` (последний master nats.c). Либа обновлена с **3.15.0** до **3.16.0-beta**.

### Замена исходников

Наш репозиторий хранит полную копию nats.c в `src/nats/` (сборка либы: `src/Dockerfile` → `COPY nats ./nats` → cmake `-DNATS_BUILD_LIB_STATIC=ON -DNATS_BUILD_EXAMPLES=OFF -DNATS_BUILD_STREAMING=OFF -DBUILD_TESTING=OFF` → установка в `/usr/local` → `ln -sf libnats_static.a libnats.a`). Прокси/воркер линкуются с найденной `find_library(nats)` системной либой.

- `src/nats/src/` — заменены все 103 файла на новые из `nats.c-main/src` (набор файлов идентичен, новых/удалённых нет — только содержимое).
- `src/nats/CMakeLists.txt` — сохранена **наша модифицированная** версия (обёртки `if(NATS_BUILD_EXAMPLES)`/`if(BUILD_TESTING)` вокруг подкаталогов, т.к. в `src/nats/` нет каталогов `test/`/`examples/` — vanilla CMakeLists на них ссылается безусловно и упал бы). Обновлены только версия и суффикс:
  - `NATS_VERSION_MINOR 15 → 16`
  - `NATS_VERSION_SUFFIX "" → "-beta"`
  - `NATS_VERSION_REQUIRED_NUMBER 0x030F00 → 0x031000`
- `src/nats/src/version.h` — 3.16.0-beta (скопирован новый).

### Совместимость API

Проверено: все NATS-функции, используемые в `nats_client.cpp`/`nats_push_service.cpp`/`nats_poll_service.cpp`/`l2_worker_nats.cpp` (`natsConnection_*`, `natsMsg_*`, `natsOptions_*`, `natsStatus_*` и др.), присутствуют в `nats.h` 3.16.0. Символы `nats_span`/`nats_consume_span`/`nats_error_reply_body`, попавшие в фильтр, — это **наши** локальные типы/функции (tracing/error-reply), не API либы.

## Что нового в 3.16.0-beta (по CMakeLists diff)

- Поддержка **QNX** (новый `NATS_OS="QNX"`, `NATS_EXTRA_LIB="socket"`).
- Версия `3.16.0-beta`.

## Тесты

- `rebuild-and-run.sh` — NATS C client 3.16.0-beta собрался и установился (`=== NATS C client build complete ===`, `/usr/local/lib/libnats.a`), l2-proxy собралась с новой либой.
- `docker compose up -d l2-worker l2-proxy` — все контейнеры (l2-worker/l2-proxy/l2-server/nats-server) **healthy** (rebuild-and-run.sh не запустил l2-worker/l2-proxy из-за известной проблемы l2-hub на порту 443; запущены вручную).
- `message_counter.py --iterations 1 --concurrent 1` — rc=0, без потерь сообщений.
- `metrics-consistency-check.py --offline` — 127 метрик согласованы.
- `run-clang-tidy.sh` — чисто (включая новые `src/nats/src/*.h`).
- `run-cppcheck.sh` — C-файлы nats не проверяются (cppcheck гоняется только по C++, NOLINT-покрытие), skip.

Примечание: `health-check.sh all` виснет на l2-hub (порт 443 занят `ods-ai-nginx`) — известное окружение-ограничение, не связано с обновлением либы.
