# Раунд 288: шаблонный валидатор check_rule в config.cpp

## Цель

`config.cpp` (1070+ строк) содержал десятки повторяющихся
`check(positive(...), std::format("Invalid X: {} (must be > 0)", ...))`.
Ввести шаблонный валидатор и перевести основные validate-функции.

## Что сделано

### `src/config.cpp`

- Новые шаблоны `check_rule`:
  - унарный: `check_rule(check, pred, value, label, requirement)` →
    `check(pred(value), format("Invalid {}: {} ({})"))`;
  - тернарный: `check_rule(check, pred, value, lo, hi, label, requirement)` →
    `check(pred(value, lo, hi), ...)` для `in_range`.
- Переведены validate-функции на `check_rule`:
  - `validate_ports_and_timeouts` (порты, таймауты),
  - `validate_threading_and_pool` (worker threads, queue, retries, cache TTL,
    http pool),
  - `validate_nats_and_db_query` (NATS port/timeouts, DB query timeouts),
  - `validate_rate_limiting` (per-IP и global),
  - `validate_dedup_and_duplicates` (dedup, duplicate),
  - `validate_tracing` (flush interval, outage),
  - `validate_spider` (interval).
- Специфичные проверки оставлены как есть: `one_of`, `is_valid_regex`,
  `<= recommended`, `sample_rate` (диапазон), `cooldown max >= base`, db-циклы
  с именами в сообщениях.

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты (юнит-тесты валидации
  config зелёные).

## Итог

Убрано ~16 повторяющихся `check(..., std::format(...))` блоков, сообщения
сохранены (label + requirement), формат `Invalid {}: {} ({})` идентичен прежним.
