# Round 302: Неблокирующий enqueue воркера (фикс блокировки NATS delivery thread) + мультисерверные дашборды

## Проблема (инцидент)

На проде глубины очередей `l2_proxy_task_queue_size` / `Task queue (enqueued/rejected)` поднялись до ёмкости (1000) и после этого работа сервиса остановилась — в логах NATS «ничего не было», воркер не показывал работу по клиенту.

### Корень — блокирующий enqueue из NATS delivery thread воркера

Цепочка остановки (метрики с l2-proxy):

1. Воркер насыщается: все 128/256 потоков пула заняты медленными HTTP-вызовами в L2/ODS (`HTTP_TIMEOUT_SECONDS=30`).
2. Очередь пула воркера (`ThreadPool`, bounded, capacity = threads × 8 = 2048) заполняется.
3. NATS delivery callback (`subscribe_nats_subject` → `m_thread_pool->enqueue(...)`) **блокируется** на `m_not_full` (bounded queue, `thread_pool.hpp`).
4. NATS C-библиотека читает из сокета именно этим delivery thread-потоком: пока он застрял в `enqueue`, воркер **перестаёт читать новые сообщения** из NATS-сервера. Логи NATS молчат — delivery thread заблокирован, а не логирует.
5. Proxy делает NATS request, висит до `NATS_TIMEOUT_MS=30000`; все proxy-worker-потоки заняты ожиданием → очередь задач прокси (`TimedTaskQueue`, bounded) заполняется до 1000 → `enqueue` блокирует → сервис «остановился».

### Существующая метрика worker queue (глубина) не ловила это

`l2_worker_queue_size`/`l2_worker_queue_capacity` показывают глубину, но не факт отклонения. Нужен счётчик rejected + быстрый ответ 503, чтобы прокси освобождала свой worker-слот без ожидания таймаута.

## Решение

### 1. `ThreadPool::try_enqueue` — неблокирующий вариант

`src/thread_pool.hpp`:
- добавлен `try_enqueue(F&&, Args&&...) -> bool`: при полной bounded-очереди или остановленном пуле **сразу возвращает false** (задача отбрасывается) вместо блокировки продюсера на `m_not_full`.
- `thread_pool_wrapper.hpp`: проброшен `try_enqueue` для `ThreadPoolWrapper` (для `Type::NONE` — inline-выполнение и `true`).

### 2. Воркер: reject + 503 вместо блокировки delivery thread

`src/l2_worker_nats.cpp`, `subscribe_nats_subject`:
- блокирующий `enqueue(...)` заменён на `try_enqueue(...)`;
- при отказе (очередь полна):
  - инкремент новой метрики `l2_worker_queue_rejected_total`;
  - `Logger::warn` с `error_context`, `queue_size`, `queue_capacity`, `reply_to`;
  - отправляется NATS error reply `503` (`make_nats_error_reply_body("Worker overloaded", ...)`) — прокси быстро освобождает worker-поток, не дожидаясь 30-сек таймаута;
- delivery thread никогда не блокируется на полной очереди → воркер продолжает читать из NATS.

### 3. Метрика + диагностика + дашборд + алерт

- **C++** (`src/app_context.{hpp,cpp}`): `WorkerMetrics::m_queue_rejected_total` — `l2_worker_queue_rejected_total` (counter).
- **README.md**: описание в списке метрик воркера и в таблице «Метрики Prometheus (полный каталог)».
- **Дашборд** (`scripts/generate-grafana-dashboards.py`): панель «Очередь воркера» дополнена серией `rate(l2_worker_queue_rejected_total[1m])` — «отклонено/с».
- **Алерт** (`alerts/l2-alerts.yml`): новый `L2WorkerTaskQueueRejected` (warning, `sum(rate(...[5m])) > 0`, for 5m).
- **Golden** (`scripts/metrics-golden-check.py`): метрика в каталоге.

### 4. Мультисерверные дашборды Grafana (фикс фильтров)

Пользователь вручную поправил прод-контур: при нескольких серверах дашборды не работали, т.к. метрики несут label `host`, а фильтры и переменная использовали label `vm`.

В `scripts/generate-grafana-dashboards.py`:
- все PromQL-фильтры `vm=~"${vm:regex}"` → `host=~"${vm:regex}"` (44 + 175 + f-string паттерны);
- переменная `vm`: `type=query`, `label_values(up, host)`, `multi=true`, `includeAll=true` (автоподхват всех хостов из label `host`, без хардкода прод-имён);
- валидатор `_validate_dashboard` и комментарий: проверка label `host=` вместо `vm=`;
- исправлен pre-existing дубликат panel id 90 в l2-proxy (панель прокси-кеша POST получила id 91 вместо конфликтующего 90).

Временный `generate-grafana-dashboards-fix-host.py` (для сравнения) удалён — изменения внесены в основной файл.

### 5. Логирование зависших запросов на прокси

Нагрузочный тест (3000 concurrent, прямой вход `:29002`) показал: запросы висли в **очереди прокси** (все worker-потоки заняты), а не в NATS delivery thread воркера. Добавлена диагностика:

- `src/timed_task_queue.hpp`: `TimedTaskQueue` принимает `wait_threshold_seconds` (default 0 = выкл.); задача, прождавшая в очереди дольше порога, логирует warn `"Proxy task waited too long in the queue before a worker started it"`.
- `src/request_handler_pipeline.cpp`: в ветке пустого NATS-ответа (до `fail_backend_request` 504) — warn `"Proxy request stalled ... timed out waiting for the NATS backend response"`.
- env `L2_PROXY_TASK_QUEUE_WAIT_THRESHOLD_SECONDS` (default 10) — порог в секундах; добавлен в `config.hpp`/`config.cpp`/`docker-compose.yml`/`.env.example`. Чтение через `get_env_double` с range 0..3600 (дефолтный max=1 отрезал бы 10 — исправлено).

### 6. Потоки прокси вынесены в окружение (`L2_PROXY_THREADS`, default 512)

Воркер не блокировался (reject=0), но 128 потоков прокси + очередь 1024 не справлялись с 3000 concurrent: запросы вставали в очередь и ждали ~20 сек. Жёсткий `CPPHTTPLIB_THREAD_POOL_COUNT=128` из CMakeLists вынесен в env:

- `src/config.hpp`: `Proxy::m_threads{512}`; `src/config.cpp`: чтение `L2_PROXY_THREADS` + валидация (positive).
- `src/main.cpp`: `TimedTaskQueue` получает `m_proxy.m_threads` (вместо макроса) → capacity = 512×8 = 4096.
- `docker-compose.yml`/`.env.example`: `L2_PROXY_THREADS=512`.

Результат нагрузки 3000 concurrent: успешно 818→**2342**, failed 2182→**658**, "waited too long" warn 1144→**0**. Осталось ~658 failed — предел пропускной способности воркер→бэкенд (~95 req/s), не узкое место прокси.

## Тесты

- Юнит-тест `ThreadPool: try_enqueue rejects on a full queue and accepts after` (`test_components.cpp`) — пул 1 поток + 1 слот: заполняем воркер и слот → `try_enqueue` возвращает false (без блокировки), после освобождения — true.
- `rebuild-and-run.sh` — сборка зелёная (l2-worker/l2-proxy/nats-server/l2-server healthy).
- `message_counter.py --iterations 1 --concurrent 1` — rc=0, без потерь сообщений.
- `metrics-consistency-check.py --offline` — 127 метрик согласованы во всех 5 источниках.
- `generate-grafana-dashboards.py --check` — валидация всех дашбордов OK (включая l2-proxy 63 панели), все C++ метрики покрыты.
- `run-clang-tidy.sh` — чисто.
- `run-cppcheck.sh` — чисто.
- Нагрузочный тест `load_test.py --requests 3000 --concurrent 3000 --warmup 50 --url http://localhost:29002`:
  - до (128 потоков): 818 успешно / 2182 failed, `waited too long` warn=1144, `wait_sum=6629s` на 1529 задач;
  - после (512 потоков): 2342 успешно / 658 failed, `waited too long` warn=0, capacity=4096.

Примечание: сборка юнит-тестов `test_components` в локальном builder-контейнере упирается в pre-existing ошибку компиляции `test_http_pipeline.cpp`/`opt_metric.hpp` (не связано с этим раундом; продакшен-сборка и сервисы зелёные). `test_components.cpp` компилируется отдельно успешно.
