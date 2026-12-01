# Раунд 286: ini_parser переиспользует string_utils::to_lower (устранение 3-го дубликата)

## Цель

Анализ дублирования выявил третий (и последний) локальный `to_lower` в проекте:
`ini_parser.hpp` имел собственную byte-wise tolower-петлю, хотя каноническая
реализация `string_utils::to_lower` уже существует и используется остальными модулями.
Это единственный файл, который не переиспользовал общий хелпер.

## Что сделано

### `src/ini_parser.hpp`

- Подключён `string_utils.hpp`.
- Удалена локальная `inline std::string to_lower(...)` (12 строк дубликата).
- Вызовы `to_lower(...)` заменены на `::to_lower(...)` (глобальная каноническая).

### `src/config.cpp`

Вызовы `IniParser::to_lower(...)` (обращения к удалённому члену namespace) переведены
на `::to_lower(...)`. При сборке поймана эта связка — config.cpp использовал
`IniParser::to_lower` при сопоставлении query-имён с базами DB-spider.

## Проверки

- `./rebuild-and-run.sh` — rc=0: сборка, health зелёные.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты.

## Замечание

`to_lower` теперь в проекте ровно одна реализация (`string_utils.cpp`). Это была
последняя точка, где дублировался byte-wise tolower-цикл.
