# Раунд 289: RAII ConnGuard для PostgreSQL executor

## Цель

`execute_query`/`stream_query`/`ping` в `db_query_executor_postgres.cpp` содержали
~10 ручных вызовов `m_impl->release_conn(conn)` на каждом exit-пути. Любой новый
ранний `return` между acquire и release утёк бы соединение. Oracle-исполнитель уже
имеет `ConnGuard` — перенести тот же паттерн в PostgreSQL.

## Что сделано

### `src/db_query_executor_postgres.cpp`

- В `Impl` добавлен RAII-структура `ConnGuard { Impl *m_self; PGconn *m_conn; }`,
  деструктор возвращает соединение в пул (`release_conn`).
- В `execute_query`, `stream_query`, `ping` сразу после acquire создаётся
  `const Impl::ConnGuard guard{m_impl.get(), conn};` — соединение возвращается в
  пул на любом exit-пути (успех, ранний return, исключение).
- Убраны все ручные `release_conn(conn)` в этих трёх методах (10 мест).
- `init()` (одноразовый probe) оставлен с прямым `release_conn(*maybe_conn)` —
  guard там не нужен.

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты.

## Итог

Убрано 10 ручных `release_conn`, закрыт риск утечки соединения при раннем
return/исключении. Параллельность с Oracle `ConnGuard` — теперь оба драйвера
используют RAII.
