# Раунд 281: настройка под большую нагрузку (дубли-детектор + воркер)

## Цель

По просьбе пользователя снизить задержку сервера при большой нагрузке: на
дашборде панель «Вытеснения детектора дублей» показывала `body_cap` до 15–20,
что сигнализировало о переполнении кэша тел дубликатов и холде мьютекса.
Заодно — повысить отзывчивость воркера в общении с upstream (DataHub/GantPool).

## Изменения (только дефолты в docker-compose.yml и .env.example)

### l2-proxy — детектор дублей

`DUPLICATE_DETECTION_MAX_ENTRIES` 1000 → **5000**: выше потолок уникальных тел
в TTL-окне, меньше `body_cap`-вытеснений (каждое молча отключает детект дублей
для выкинутого тела).

`DUPLICATE_DETECTION_TTL_MS` 60000 → **30000**: кэш тел чистится в 2 раза чаще,
под `m_state.m_mutex` держится меньше записей → меньше холд мьютекса на hot path.

### l2-worker — отзывчивость

`L2_WORKER_THREADS` 128 → **256**: больше параллельной обработки NATS-запросов;
хвост задержки (queueing) растёт, когда concurrency превышает пул воркера.

`HTTP_POOL_SIZE` 128 → **256**: больше параллельных HTTP-соединений к upstream
(DataHub/GantPool); при 256 потоках пул не становится узким местом.

## Проверки

- `./rebuild-and-run.sh` — rc=0: health зелёные, golden 102/102, Perses 10/10.
- `./health-check.sh all` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1 --dup-check` — rc=0:
  потерь нет, бинарный GET и duplicate-WARN ок.
- `./scripts/ci-gate.sh offline` — rc=0 (env-consistency 105/105, docker-context).
- В логах подтверждено применение: `l2-worker` — `HTTP_POOL_SIZE overridden: 256`,
  `L2_WORKER_THREADS overridden: 256`; `l2-proxy` — `max_entries=5000 ttl_ms=30000`.

## Что не менялось

`NATS_TIMEOUT_MS` (30000) и `HTTP_TIMEOUT_SECONDS` (10) оставлены: уменьшение
NATS-таймаута рискованно отсекать медленные ответы DataHub (HTTP_TIMEOUT 10 с
уже ниже NATS_TIMEOUT). `MAX_RETRIES=1` не трогался.
