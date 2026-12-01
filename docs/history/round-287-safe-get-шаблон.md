# Раунд 287: шаблон JsonUtils::safe_get<T> и get_body<T>

## Цель

Анализ шаблонизации выявил: `safe_get_string/int/bool` в `json_utils.hpp` имеют
идентичную структуру (find -> проверка типа -> get<T> -> fallback), как и
`get_body_string/int/bool`, которые просто перекладывают вызовы. Свести их к
одному шаблонному ядру.

## Что сделано

### `src/json_utils.hpp`

- Новый шаблон `JsonUtils::safe_get<T>(j, key, fallback)` — единое ядро.
  Диспетч по типу через `if constexpr` (`is_same_v<T, std::string/int/bool>`),
  т.к. вендорная nlohmann/json **не имеет** шаблонного `is<T>()` — используются
  конкретные `is_string()`/`is_number_integer()`/`is_boolean()`.
- `static_assert(dependent_false<T>, ...)` для неподдерживаемых типов (идiома
  dependent-false, `dependent_false` объявлена в json_utils.hpp).
- Обёртки `safe_get_string/int/bool` сохранены для обратной совместимости.
- Шаблон `get_body<T>` — то же для вложенного body-объекта; `get_body_string/
  int/bool` переведены на него.

### Юнит-тесты (`test_components.cpp`)

+2 теста: `safe_get<T>` для строки/инта/була, `get_body<T>` по envelope.

## Примечание

Первая версия с `it->template is<T>()` не собралась — вендорная nlohmann не
поддерживает `is<T>()` (только `is_*`). Переход на `if constexpr` + конкретные
проверки решает это и сохраняет поведение обёрток.

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты.
