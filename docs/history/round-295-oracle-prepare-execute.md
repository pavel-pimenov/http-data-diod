# Раунд 295: Oracle — общие prepare_and_execute()/extract_oracle_row()

## Цель

`execute_query` и `stream_query` в `db_query_executor_oracle.cpp` дублировали
~150 строк: prepare → bind параметров → execute → column-plan/define + fetch-loop
с извлечением значений (~340 строк суммарно). Oracle не покрыт юнит-тестами
(профиль по demand), поэтому рефакторинг делался аккуратно с сохранением
статус-кодов и текстов ошибок.

## Что сделано

### `src/db_query_executor_oracle.cpp`

- `oracle_error(dpiContext*)` — свободный хелпер, повторяющий `Impl::describe_error()`,
  чтобы общие функции не зависели от приватного `Impl`.
- `PreparedStmt { dpiStmt* m_stmt; std::vector<ColumnPlan> m_columns; std::string m_error; }`.
- `prepare_and_execute(dpiContext*, dpiConn*, sql, params) -> PreparedStmt` —
  общий префикс: prepare → bind (со специфичным «Failed to bind parameter»),
  execute, проверка num_query_columns, построение/define column-плана
  (со специфичным «Failed to define column»).
- `extract_oracle_row(dpiContext*, db_name, stmt, columns, num) -> optional<json>` —
  извлечение одной строки в JSON-массив (включая LOB/base64 и форматы времени);
  nullopt при ошибке getQueryValue.
- `execute_query` и `stream_query` делегируют обоим хелперам; у них остались
  только собственные хвосты (DbRowCollector+columns_json vs row_cb+row_count,
  разные статус-коды).

### Приватность Impl

Изначально хелперы принимали `OracleQueryExecutor::Impl*` — но `Impl` приватный
в .hpp, свободные функции анонимного namespace не имеют к нему доступа.
Решение: хелперы принимают `dpiContext*` + `db_name` (доступные извне), ошибка
форматируется локальным `oracle_error(ctx)`.

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты.

## Итог

~150 строк дублирования (340 строк кода) сведены к двум хелперам; поведение,
статус-коды и тексты ошибок сохранены.
