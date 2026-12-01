# Раунд 296: Oracle — общий oracle_columns_json()

## Цель

Хвосты `execute_query` и `stream_query` Oracle дублировали цикл построения
`name_type` (имя + тип колонки) → `make_db_columns_json` (8 строк). Вынести.

## Что сделано

### `src/db_query_executor_oracle.cpp`

- `oracle_columns_json(const std::vector<ColumnPlan> &columns) -> json` — общий
  цикл name_type + `make_db_columns_json`.
- `execute_query` (возвращает в `build_query_response`) и `stream_query`
  (присваивает `columns_out`) делегируют хелперу.

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты.

## Итог

8 строк дублирования сведены к хелперу.
