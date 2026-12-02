# Раунд 300: cache_status в лог nginx + фикс heat-режима бенчмарка

## Цель

Для замера попаданий в POST-кеш (HIT/MISS) нужен `$upstream_cache_status` в
access-логе nginx. Плюс найден баг в heat-режиме бенчмарка: `build_body`
использовал `.format()` на JSON-строке с фигурными скобками → `KeyError: '"jsonrpc"'`,
все heat-запросы падали мгновенно.

## Что сделано

### `nginx.conf`

- `log_format upstream_log` дополнен полем `cache_status: $upstream_cache_status`,
  чтобы по логам считать HIT/MISS/EXPIRED POST-кеша GantPool.

### `tests/test_datahub_benchmark_k2_dynamic_heat_number_with_auth.py`

- `build_body` в heat-режиме: вместо `.format()` на строке с `{}` (коллизия с
  JSON-фигурными скобками, `KeyError: '"jsonrpc"'`) — сборка через `json.dumps`
  со словарём `{..., "p_heat_no": heat_no}`.

## Замеры

Через `http://nl-sp-p3pg-ad1.ao.nlmk:28443/GantPool/GetGantDescr`:

- **mode=gant** (фиксированное тело, 1000 запросов, conc 50, 243 RPS):
  `962 HIT / 1 MISS / 37 EXPIRED` (~96% HIT; EXPIRED — истечение 10s-TTL окна).
- **mode=heat** (случайный p_heat_no 1..50, 100 запросов): `64 HIT / 36 MISS`
  (часть ID дублируется → HIT, часть уникальна → MISS).
- Обе моды: 100% успех, 0 ошибок.

## Проверки

- `./rebuild-and-run.sh` — rc=0, nginx healthy.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./health-check.sh all` — rc=0.

## Итог

POST-кеш GantPool работает: идентичные POST → HIT из кеша, уникальные → MISS;
в логах виден статус кеша. Баг heat-режима бенчмарка исправлен.
