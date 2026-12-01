# Раунд 292: send_json_response_replacing для админ-отчётов

## Цель

`handle_duplicates` и `handle_response_cache` в `request_handler_admin.cpp`
дублировали идентичный блок `res.status = kOk; res.set_content(report().dump(
2,' ',false,replace), "application/json")` — 15 строк копии. Централизовать в
`json_response_utils.hpp`.

## Что сделано

### `src/json_response_utils.hpp`

- Новый `send_json_response_replacing(res, status, body)` — как `send_json_response`,
  но с `error_handler_t::replace` (бинарные байты в body-сэмплах не роняют хендлер).

### `src/request_handler_admin.cpp`

- `handle_duplicates` и `handle_response_cache` переведены на
  `send_json_response_replacing(res, kOk, report())`.
- Guard-ветки 404 оставлены как есть (`set_json_error_response`).

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты.

## Итог

Устранено дублирование 15-строчного dump-блока; пара status+content-type теперь
в одном хелпере.
