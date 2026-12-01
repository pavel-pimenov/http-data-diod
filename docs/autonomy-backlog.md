# Автономный бэклог (ночной прогон)

Правила: только first-party `src/*.cpp|hpp`; не трогать Oracle, l2-server, redis,
вендорные `httplib`/`prometheus-cpp`/`json`/`base64`; не гнать замороженные
branch-хвосты (`sentry_client`, `trace_logger`, `tracing_helpers`, `stats_page`).
Каждый пункт = отдельный раунд: код + тесты → `./rebuild-and-run.sh` →
(если меняются тесты/покрытие) `./scripts/run-coverage.sh` +
`coverage-regression-check.py --report coverage-report/cov.json --update` →
`health-check.sh all` + `message_counter.py --iterations 1 --concurrent 1` →
`ci-gate.sh all` → коммит с записью в `docs/history/round-NNN-*.md`, строкой в
`HISTORY.md` и обновлением цифр в `TODO.md`.

## Открытые

0. **268 — закрыт.** Аргументы зеркал контура в обоих Kaniko-job'ах
   `.gitlab-ci.yml`, шесть новых юнит-тестов по коду после merge и исправление
   невалидного spider JSON (лишние скобки в `src/db_spider.cpp`); детали —
   `docs/history/round-268-ci-args-and-spider-tests.md`.
1. **267 — закрыт.** Два профиля сборки образов (`BUILD_PROFILE=public` /
   `contour`) с общим резолвером `scripts/build-profile.sh`; публичные дефолты
   в Dockerfile/compose и безопасный разбор `.env` в `contour-build-args.sh`,
   описание в `docs/history/round-267-*.md`.
2. **266 — закрыт.** Слияние архива другой ветки (round 265) с текущей
   (round 217) через 3-way merge от общего предка `3b9bdba`; обе линии
   сохранены, 7 конфликтов разрешены, инфраструктурные адаптации
   (`PIP_INDEX_URL`, `nats-notls.conf`, exec-биты, lazy-метрика spider,
   gcovr-фильтры fmt/spdlog) описаны в `docs/history/round-266-*.md`.
3. **213 — закрыт.** Унификация JSON-ошибок (`set_json_error_response`),
   убрана двойная установка `status` в DB-gateway, константы `kNotReady*`
   для причин not-ready, тест `DuplicateDetector::eviction_reason_name`.
4. **214 — закрыт.** Оценка готовности NATS вынесена в `readiness::evaluate_nats`
   (`src/readiness.hpp`), обработчик только логирует и пишет ответ; кейсы на
   все комбинации флагов ping/health/connected в тестах.
5. **215 — закрыт.** Строгий разбор TCP-порта (`port_utils::parse_tcp_port`)
   в `parse_url` и `SENTRY_DSN`, чистый разбор DSN в `crash_dsn.hpp`.
6. **216 — закрыт.** Обновление вендорных либ по просьбе пользователя: `nats.c`
   3.14.0→3.15.0, `cpp-httplib` 0.63.0→0.67.0, `odpi` 26.0.0→26.1.0
   (остальные три уже на последних апстримных пинах); пины в скрипте и версии
   в `src/VENDORED-LIBS.md` обновлены, сборка/health/smoke/ci-gate зелёные.
   Пуш в origin — по отдельной просьбе пользователя.
7. **217 — закрыт.** Решения reconnect-цикла `L2Worker::run_with_nats()`
   вынесены в `src/worker_reconnect_state.hpp`: `WorkerReconnectState`
   (край восстановления, флаги подписок, `backoff_failed`) и
   `db_init_retry_due()`; table-driven тесты в `test_l2_worker.cpp`. Новый
   хелпер 22/22 строк и ветвей, production 7203/7830 = 91.99%. Изначально
   запланированный `db_gateway_routing` (34/34 строк, ветви 404/405 уже
   покрыты) заменён как бессмысленный.
8. **218 — снят с повестки.** `utf8_utils` не менялся: раунды 219–277 ушли в
   рефакторинг и стабилизацию, тема краевых ветвей санитайзера потеряла
   приоритет. При возврате — отдельный раунд с новой нумерацией.
9. **219 — закрыт в round 278.** `clang-tidy`/`cppcheck` прогнаны по изменённым
   файлам; замечаний, требующих правки поведения, нет.
10. **278 — закрыт.** Баги старта в `main.cpp` (висение при неудачном `listen()`
    и рассинхрон in-flight счётчика), дублирование в `DbQueryHandler`, теневая
    копия конфига в `RequestHandler`, форматирование `constants.hpp`, описание
    режимов и документация. Детали — `docs/history/round-278-*.md`.

## Новые открытые

11. **279** — покрытие PostgreSQL-слоя: `db_query_executor_postgres.cpp` 68.3%
    строк, `db_spider.cpp` 72.7% (baseline), только чистые хелперы и юнит-тесты
    без live Oracle и без новых метрик.
12. **280** — гейт против повторного появления дублей корневых скриптов
    (`foo_test.py` рядом с `foo-test.py`) без удаления самих файлов: раунд 249
    запретил удалять старые копии, но они несут устаревшие порты 8890/7777.

## Правила выбора следующего пункта

Берётся первый невыполненный пункт. Если он упирается в окружение (нет Docker
и т.п.) — пропустить и перейти к следующему, записав причину. Если все пункты
закрыты — провести короткий анализ кода (grep дублей, длинные функции) и
добавить 2–3 новых пункта.
