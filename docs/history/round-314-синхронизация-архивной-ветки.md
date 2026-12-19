# Round 314. Синхронизация архивной ветки (round 281–313) в основную линию

В корень проекта был положен 7z-архив с git-репозиторием другой ветки/локации
(`http-data-diod (2).7z`). Архив распакован во временный каталог, добавлен как
remote `arc-sync`, после чего в основную ветку перенесены **все 46 коммитов**
диапазона `0653db7..arc-sync/master` в исходном порядке через `git cherry-pick`.
Авторы, даты и полные описания каждого коммита сохранены без изменений.

Импортированные блоки:

- round 281–283b: большая нагрузка, POST-кэш прокси, фильтры путей и логирование;
- round 284–297: общие хелперы (`JsonUtils`, `send_db_error`, `ini_parser::to_lower`,
  `check_rule`, `ConnGuard`, `OptMetric`, `LruTtlCache`, `Impl::execute`,
  `columns_json` для PostgreSQL/Oracle);
- бенчмарки nginx/heat, правки PowerShell-скриптов;
- NATS C-клиент 3.16.0-beta, сжатие ответов воркера (`NATS_COMPRESSION`),
  отдельная обработка `NATS_MAX_PAYLOAD`, метрика
  `l2_worker_nats_compression_ratio` и мультисерверные дашборды;
- cpp-httplib 0.69.0 → 0.70.0 → 0.71.0, ThreadSanitizer (`docker-compose.tsan.yml`);
- Spider выключен, `HTTP_TIMEOUT_SECONDS=60`, адаптация генератора дашбордов
  под удалённую Grafana, C++23-сахар и вынос дубликатов в хелперы.

Конфликты cherry-pick разрешались с приоритетом архивной стороны для
пересекающихся строк (`-X theirs`); файлы, присутствующие только в основной ветке
(`.github/workflows/ci.yml`, `dedup_test.py`, `fault_tolerance_test.py`,
`load_test_memory.py`, `rate_limit_test.py`), сохранены. Дополнительно переведён
на LF единственный импортированный файл с CRLF —
`tests/test_datahub_benchmark_k2_dynamic_heat_number_with_auth.ps1`.

Проверки: `scripts/metrics-consistency-check.py --offline` — 130 метрик совпадают
в C++, Grafana, Perses, README и golden-списке; `./rebuild-and-run.sh` rc=0;
`./health-check.sh all` rc=0; `python3 message_counter.py --iterations 1
--concurrent 1` rc=0.
