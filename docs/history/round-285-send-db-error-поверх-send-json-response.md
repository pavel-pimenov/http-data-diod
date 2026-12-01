# Раунд 285: send_db_error поверх send_json_response (устранение дублирования)

## Цель

Анализ дублирования выявил: `send_db_error` в `request_handler_db_gateway.cpp` вручную
собирал `res.status` + `res.set_content(body.dump(), "application/json")` — ровно то,
что уже централизовано в `send_json_response` (`json_response_utils.hpp`). Дублирование
пары status+content-type грозит рассинхронизацией.

## Что сделано

### `src/request_handler_db_gateway.cpp`

`send_db_error` переписан поверх `send_json_response`:

```cpp
void send_db_error(httplib::Response &res, int status, const std::string &code,
                   const std::string &message) {
  send_json_response(res, status, make_db_error_body(code, message));
}
```

Поведение не изменилось: тот же status, тот же JSON-body, тот же content-type.
Убраны 4 строки ручной сборки. `make_db_error_body` (из `db_query_utils.hpp`) остаётся
точкой сборки тела ошибки, `send_json_response` — точкой пары status+content-type.

## Проверки

- `./rebuild-and-run.sh` — rc=0: сборка, health зелёные.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты.
