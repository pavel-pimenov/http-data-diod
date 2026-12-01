# Раунд 284: хелпер parse_nats_response_body (устранение дублирования разбора NATS-ответа)

## Цель

Анализ дублирования кода C++ выявил: извлечение полей из worker→proxy NATS-ответа
(`status`/`is_binary`/`content_type`/`response`) повторялось в двух местах прокси-пути
с одинаковым набором вызовов, а в кэш-пути не было декодирования base64 для бинарных
ответов — скрытый баг. Выносим разбор в единый хелпер.

## Что сделано

### `src/json_utils.hpp` — новый хелпер `parse_nats_response_body`

```cpp
struct ParsedNatsBody {
  int m_status;
  bool m_is_binary;
  std::string m_content_type;
  std::string m_body;   // уже base64-декодированное для бинарных ответов
};
inline ParsedNatsBody parse_nats_response_body(const json &envelope);
```

Централизует 4-польный разбор envelope (статус/флаг бинарности/content-type/тело) +
`base64::decode_if_binary`. Подключены `base64_utils.hpp` и `constants.hpp` (для
`http_status::kInternalServerError` как дефолта при отсутствии status).

### Использование

- `src/response_builder.cpp` (`set_response_content`) — ручной блок из 7 полей заменён
  одним вызовом хелпера; убран неиспользуемый include `base64_utils.hpp`.
- `src/request_handler_pipeline.cpp` (кэш-путь) — ручной разбор + проверка `!is_binary`
  заменены хелпером; **фикс**: бинарные ответы теперь декодируются так же, как на
  обычном пути (и просто не кешируются).

### Юнит-тесты (`test_components.cpp`)

+4 теста: не-бинарный envelope, бинарный base64-декод, отсутствующий status → 500,
толерантность к отсутствующим полям.

## Проверки

- `./rebuild-and-run.sh` — rc=0: сборка, health зелёные.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты, юнит-тесты зелёные.
