# Round 307 — Осмысленный ответ 503 при открытом circuit breaker

## Проблема

В проде l2-server не деплоится: вместо него upstream выступает другой http-сервер.
Когда circuit breaker уходил в OPEN, воркер отдавал клиенту захардкоженное сообщение
`"L2 server circuit breaker open, service temporarily unavailable"`, которое:
- упоминает внутренние термины («L2 server», «circuit breaker») без смысла для клиента,
- скрывает первопричину (таймаут, 5xx, 4xx, сетевой обрыв),
- не отражает реальный источник (другой http-сервер).

## Изменения

### `src/circuit_breaker.{hpp,cpp}` — захват причины отказа
- `record_failure()` принимает опциональную строку `reason` (default `{}` — старые вызовы не ломаются).
- Причина запоминается в `m_last_failure_reason` под `m_reason_mutex` (thread-safe) независимо от ветки state-machine.
- Новый геттер `last_failure_reason()` для чтения причины из 503-ответа.

### `src/l2_worker.{hpp,cpp}` — обогащённый 503 fast-fail
- `record_failure()` теперь получает осмысленные причины:
  - не-2xx/3xx ответ: `"upstream returned HTTP <code> for url <url>"`;
  - исчерпание ретраев: `"exhausted <n> retries calling url <url>: <error>"`.
- При OPEN новый хелпер `build_circuit_breaker_rejection()` строит JSON-тело 503:
  ```json
  {
    "error": "circuit breaker open, service temporarily unavailable",
    "url": "<url>",
    "cause": "<последняя причина отказа>",
    "attempts_made": 0,
    "elapsed_ms": <мс ожидания>,
    "request_timeout_seconds": <HTTP_TIMEOUT_SECONDS>,
    "timeout_param": "HTTP_TIMEOUT_SECONDS",
    "max_retries": <MAX_RETRIES>
  }
  ```
- Имя параметра таймаута (`HTTP_TIMEOUT_SECONDS`) отдаётся прямо в теле, чтобы клиент знал, какой env подкрутить.
- Путь исчерпания ретраев при CLOSED-прерывателе сохранён: по-прежнему 500 `"Failed to call L2 server ..."` (тест не ломается).

### Тесты
- `test_components.cpp`: `CircuitBreaker: last failure reason is captured and surfaced` — захват/обновление причины, сохранение после CLOSED.
- `test_l2_worker.cpp`: проверка обогащённого 503 тела (cause, attempts_made, elapsed_ms, request_timeout_seconds, timeout_param).

## Проверка
- Сборка в контейнерах зелёная: `circuit_breaker.cpp`, `l2_worker.cpp` скомпилировались и собрались.
- Запуск контейнеров упёрся во внешний конфликт: порт 443 хоста занят чужим `ods-ai-nginx`, `l2-hub` не стартует, compose останавливается до l2-proxy/l2-worker (инфраструктура не менялась по решению пользователя).
