# Раунд 278: баги запуска HTTP-серверов и мелкие правки кода/документации

## Цель

По просьбе пользователя исправить два найденных аудитом бага в `src/main.cpp`,
а также разделы 3 и 4 предыдущего анализа (небольшие правки кода и
документационный долг). `.gitlab-ci.yml` **не трогался**: GitLab — контур
другого проекта, здесь используется только GitHub Actions. Дубли корневых
скриптов не удалялись (решение раунда 249), Oracle и покрытие по нему не
трогались, l2-server и вендорные либы не менялись.

## Баг (а): процесс висел при неудачном `listen()`

`run_server()` запускал `server.listen()` в отдельном потоке; при `false`
(занятый порт) и при исключении он только писал в лог через `handle_error()`,
а основной поток бесконечно ждал `g_shutdown_flag` в `wait_for`. Сервис
оставался «healthy» по Docker, но не слушал порт и не получал SIGTERM.

Исправлено:

- добавлен глобальный `g_server_start_failed` (`std::atomic<bool>`);
- поток при `!listen_result` и в обоих `catch` вызывает `mark_start_failed()`
  (флаг + `notify_all()` на `g_shutdown_cv`), логирование причин сохранено;
- цикл ожидания теперь проверяет оба флага; при неудаче пишется отдельное
  сообщение об ошибке вместо «Received signal …»;
- `main()` после dispatch по режиму возвращает `1`, если старт не удался —
  контейнер корректно падает/перезапускается по restart policy.

## Баг (б): рассинхрон счётчика in-flight

`on_request_start()` вызывался только в `Get`/`Post`-хендлерах, а
`on_proxy_response()` — в `set_post_routing_handler()`, который в cpp-httplib
вызывается для всех запросов. HEAD/PUT/DELETE/404 уменьшали
`l2_proxy_in_flight_requests` без предыдущего инкремента → отрицательные
значения метрики.

Инкремент перенесён в `set_pre_routing_handler()`; хендлер возвращает
`HandlerResponse::Unhandled`, поэтому маршрутизация и `count_response_status()`
не изменились. Декремент остался в post-routing — каждая заявка теперь
считается ровно один раз.

## Раздел 3: мелкие правки кода

- `DbQueryHandler`: `resolve_executor()` и `resolve_limits()` вынесены в
  приватные хелперы, три дублирующих блока в `handle_request()` /
  `stream_request()` убраны. Тела ошибок 400/404 и ping-ветка остались на
  вызывающей стороне, комментарий про `max_rows == -1` перенесён в хелпер.
- `main()`: сообщение о неверном режиме дополнилено `l2-db-spider`.
- `RequestHandler`: удалена теневая копия `m_config` (использовалась в одном
  месте), таймаут читается напрямую из `m_ctx.m_config.m_proxy`;
  `poll_for_response()` стала `const`, цепочка `const` продолжена в
  `NatsPollService::poll_response()` и её хелперах, метод помечен `[[nodiscard]]`.
- `src/constants.hpp`: восстановлено форматирование блока `service_port`.

## Раздел 4: документация и процесс

- `TODO.md`: снята устаревшая «передача дежурства» раунда 276 и кандидат
  «round 277» (раунд 277 уже закрыт).
- `docs/autonomy-backlog.md`: пункты 218/219 закрыты/сняты, добавлены round 278
  и два новых кандидата (покрытие PostgreSQL и гейт против дублей скриптов).
- `.github/workflows/ci.yml`: удалён комментарий «Grafana was removed from the
  compose stack in round 204» — Grafana снова в стеке, синк через sidecar.
- `network-architecture.md`: добавлены `l2-db-spider` и порты 19094/19095 в
  схему и таблицу портов.
- `scripts/pre-commit.sh`: `run_metrics_check()` переименован в
  `run_ci_gates()` — функция давно гоняет все гейты через `ci-gate.sh`.

## Проверка

- `./rebuild-and-run.sh` — rc=0: gate=0, health=0, все сервисы healthy,
  Perses 10/10. Container startup занял ~2.6 ч из-за медленного повторного pull
  образов (не компиляция).
- `./health-check.sh all` — rc=0, 15 эндпоинтов OK.
- `python3 message_counter.py --iterations 1 --concurrent 1 --dup-check` — rc=0:
  потерь и пересечений ответов нет, бинарный GET и duplicate-WARN ок.
- `./scripts/ci-gate.sh offline` — rc=0: 122 метрики, 36 алертов, 105 env,
  build-context, Python/JS-синтаксис.
- `docker compose --profile databases up -d postgres` +
  `python3 scripts/db-gateway-e2e-test.py` — 7/7 (read-only gate, ping, query);
  `metrics-golden-check.py --traffic --db` — 113/113 семейств.
- `l2-db-spider` поднят с dummy `DB_SPIDER_USER_*`: без них шаблоны `%VAR%` в
  `spider-config.ini` не подставляются и сервис уходит в restart-loop. `vmalert`
  перезапущен для сброса накопленного `vmalert_execution_errors_total` (ошибки
  были от раннего старта, когда VM ещё не резолвился, и от таймаутов на
  холодном стеке).
- `./scripts/ci-gate.sh runtime` — rc=0: message counter, DB e2e, golden,
  метрики и алерты в runtime.
- `./scripts/run-coverage.sh` — 3332 assertions/659 test cases + 999/135;
  gcovr-гейты зелёные, production 97 файлов, **7689/8715 = 88.23%** строк.
- Per-file gate сначала показал две «регрессии» в файлах, которые раунд 278 не
  трогал: `l2_worker.cpp` −2 строки, `proxy_init.cpp` −5. Свежий прогон с
  `--no-cache` дал те же цифры — это не флейк. Причина: baseline был зафиксирован
  в `d71ecfc`, а следующий коммит `fa28220` (cpp-httplib 0.67.0 → 0.69.0)
  coverage не гонял; расходятся 18 файлов, в основном на ±1–4 строки. Файлы,
  изменённые в round 278 (`db_query_handler.cpp`, `request_handler_pipeline.cpp`,
  `nats_poll_service.cpp`), покрытие не потеряли. Baseline обновлён осознанно
  через `coverage-regression-check.py --update`; повторная проверка — OK.
- `./scripts/run-cppcheck.sh` — без замечаний; `./scripts/run-clang-tidy.sh` —
  только не блокирующие предупреждения (известное `db_query_utils.hpp:51` и
  include-cleaner в не тронутых местах). `git diff --check` чистый.
