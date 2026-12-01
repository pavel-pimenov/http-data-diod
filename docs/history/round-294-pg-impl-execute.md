# Раунд 294: PG — общий Impl::execute() для execute_query/stream_query

## Цель

`execute_query` и `stream_query` в `db_query_executor_postgres.cpp` дублировали
~80 строк общего префикса: set statement_timeout → bind параметров → PQexecParams
→ проверка ошибок → проверка num_fields. Хуже того, bind-конверсия параметров
была реализована **дважды по-разному** (execute через `pg_text_values`, stream —
собственной ручной петлёй). Вынести общий префикс.

## Что сделано

### `src/db_query_executor_postgres.cpp`

- `Impl::ExecOut` — `{PGresult *res; std::string error;}`.
- `Impl::execute(Impl*, conn, sql, params, timeout_ms) -> ExecOut` — общий префикс:
  - применяет `statement_timeout` (effective_timeout через resolve_positive_or);
  - биндит параметры через `pg_value_utils::pg_text_values` (единая,
    юнит-тестируемая конверсия; заменяет дублирующую ручную петлю в stream);
  - выполняет `PQexecParams`;
  - при ошибке `PGRES_TUPLES_OK` — `count_query_error(sqlstate_class)` + возврат
    сообщения; при `num_fields == 0` — «Statement returned no result set».
- `execute_query` и `stream_query` делегируют префикс `Impl::execute` и
  используют `exec.res`/`exec.error`; остались только собственные хвосты
  (сборка в DbRowCollector vs row_cb callback, разные статус-коды).

### Семантика

Поведение не изменено: тот же effective_timeout, тот же текст ошибок, та же
классификация SQLSTATE, те же статус-коды. stream_query теперь использует ту же
bind-конверсию, что и execute_query (pg_text_values), — устранено расхождение,
где stream сам перечислял типы.

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты; юнит-тесты PG
  (pg_value_utils, db-query-utils) зелёные.

## Итог

~80 строк дублирования сведены к `Impl::execute`; bind-конверсия унифицирована
на тестируемую `pg_text_values`.
