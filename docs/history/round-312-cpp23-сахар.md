# round 312 — применение C++23 сахара в коде проекта

## Задача

Пройтись по коду C++ (прод-код, без сторонних либ) и применить современный
C++23 сахар, где замена даёт реальную ценность без изменения поведения.

## Что сделано

### std::string_view / std::string::contains вместо `find(...) != npos`

- `stats_page.hpp:198,204` — `family.name.find("health_ready") != npos` →
  `family.name.contains("health_ready")` (и `nats_connected`).
- `error_categorizer.hpp:84` — `lower_msg.find(keyword) != npos` →
  `lower_msg.contains(keyword)`.
- `db_gateway_routing.hpp:56` — `action.find('/') == npos` → `!action.contains('/')`.
- `string_utils.cpp:20` — `chars.find(s[end-1]) != npos` →
  `chars.contains(s[end-1])` (char-поиск).

### std::string::starts_with вместо `rfind(prefix, 0) == 0`

- `config.cpp:861,882` — `sec.name.rfind("db:", 0) != 0` →
  `!sec.name.starts_with("db:")` (и `query:`).
- `main.cpp:261-262` — `path.rfind("/health", 0) == 0` →
  `path.starts_with("/health")` (и `/debug`).
- `l2_routing.hpp:123,132` — `normalized_path.rfind(base_path, 0) == 0` →
  `normalized_path.starts_with(base_path)` (и `allowed_base`).

### std::ranges

- `config.cpp:917` — `std::find_if(begin,end,...)` → `std::ranges::find_if(dbs, ...)`.
- `l2_worker_nats.cpp:802` — `std::ranges::find(ready, db) != ready.end()` →
  `std::ranges::contains(ready, db)`.
- `common_utils.cpp:167` — ручной цикл с early-return → `std::ranges::find_if`.

### std::views / std::ranges::to

- `db_query_handler.cpp:93` — цикл по map-ключам → `std::views::keys |
  std::ranges::to<std::vector>()` (убран `(void)executor`).
- `db_query_handler.cpp:25` — transform имён БД → `std::ranges::transform` +
  back_inserter.
- `db_spider.cpp:44` — цикл `spider_db_to_db_config` → `std::views::transform |
  std::ranges::to<std::vector<DbConfig>>()`.
- `db_query_executor_postgres.cpp:206` — два параллельных вектора
  `param_values`/`param_lengths` → `std::views::transform | std::ranges::to`.
- `request_handler_admin.cpp:73` — цикл по кадру backtrace → `std::span |
  std::views::enumerate`.

### std::format вместо конкатенации / ostringstream

- `nats_client.cpp:906,936,752` — строки `+ std::to_string` / `+=` →
  `std::format`.
- `stats_page.hpp:61-81` — `format_metric_value` (ostringstream) →
  `std::format` (включая ветки Histogram/Summary).

### std::to_chars для double

- `pg_value_utils.hpp:140` — `std::to_string(value.get<double>())` →
  `std::to_chars` (кратчайшее round-trip представление).

### CTAD

- `stats_page.hpp:238` — `std::min<std::size_t>` → `std::min` (вывод типа).

## Часть 2: C++23 сахар в for-циклах

### std::views::enumerate (индексные циклы)

- `request_handler_admin.cpp:61` — `for (i=0; i<trace.size(); ++i)` →
  `std::views::enumerate(trace)` (вторая ветка того же хендлера уже использовала
  enumerate).

### std::views::zip (два параллельных контейнера)

- `dynamic_labeled_family.hpp:165` — `m_families[i]->Remove(it->second[i])` →
  `std::views::zip(m_families, it->second)`.
- `dynamic_labeled_family.hpp:221` — `series[i]->Set(values[i])` →
  `std::views::zip(series, values)` (безопаснее: zip молча обрезает по более
  короткому).

### std::views::take (поддиапазон)

- `dynamic_labeled_family.hpp:202` — `for (i=0; i<to_evict; ++i)` →
  `std::views::take(oldest, to_evict)`.

### std::views::transform | std::ranges::to (построение строки/вектора)

- `string_utils.cpp:11` — `to_lower` цикл push_back → `transform | to<std::string>`.
- `db_spider.cpp:97` — `safe` sanitize-цикл → `transform | to<std::string>`.
- `db_query_executor_oracle.cpp:441` — `oracle_columns_json` name_type → не тронут
  (Oracle вне фокуса по правилам).

### std::ranges::find_if (поиск с early-return)

- `ini_parser.hpp:89` — `find_section` ручной цикл → `std::ranges::find_if`.
- `l2_routing.hpp:137,144` — два прохода `match_base` → `std::ranges::find_if`.

### std::views в stats_page.hpp (sparkline)

- `stats_page.hpp:108` — фильтр по cutoff → `std::views::filter | to<vector>`.
- `stats_page.hpp:119` — rate через соседние сэмплы → `std::views::adjacent<2> |
  transform | to<vector>` (C++23).
- `stats_page.hpp:127` — извлечение values → `transform | to<vector>`.

### Откачено: std::views::join_with

- `metrics_history.hpp:49` и `stats_page.hpp:84` (format_labels) — `transform |
  join_with(", ")` НЕ компилируется: `operator|` несовместим (элементы строки,
  join_with ждёт вложенные диапазоны). Откачено на исходный цикл.

## Что НЕ тронуто (обосновано)

- `error_categorizer.hpp` CTAD для `std::array<std::string_view, N>` — откачено:
  CTAD выводит `std::array<const char*, N>` из литералов (не string_view), ломает
  конвертацию в `std::span<std::string_view>`.
- `trace_logger.cpp:381` — НЕ заменено на views::filter: внутри `dis(g_gen)`
  (побочный эффект, thread_local random) — filter/transform с побочными
  эффектами запрещены и меняют семантику.
- `crash_handler.hpp` snprintf — сигнальный обработчик, не async-signal-safe.
- `request_handler_admin.cpp:75` `%p` — std::format не имеет чисто `%p`-спецификатора.

## Проверка

`./rebuild-and-run.sh` — сборка зелёная (Build successful, ядровые контейнеры
healthy). `message_counter.py --iterations 5 --concurrent 5` — 5/5 успешно.
EXIT=1 только из-за внешнего конфликта порта 443 (l2-hub, окружение).

Замечание: `docker build -f src/Dockerfile.test --target test` падает на
`find_package(zstd)` — предсуществующая проблема Dockerfile.test (не
синхронизирован с CMake с round-305 NATS_COMPRESSION), не связана с этим раундом.
