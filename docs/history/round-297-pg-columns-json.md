# Раунд 297: PG — общий Impl::columns_json()

## Цель

Хвосты `execute_query` и `stream_query` PG дублировали цикл построения
`name_type` (PQfname + pg_type_name) → `make_db_columns_json` (8 строк). Вынести.

## Что сделано

### `src/db_query_executor_postgres.cpp`

- `Impl::columns_json(PGresult*, int num_fields) -> json` — общий цикл
  name_type + `make_db_columns_json`.
- `execute_query` (возвращает в `build_query_response`) и `stream_query`
  (присваивает `columns_out`) делегируют хелперу.

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты; юнит-тесты PG зелёные.

## Итог

8 строк дублирования сведены к хелперу.
