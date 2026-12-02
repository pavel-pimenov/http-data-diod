# Раунд 298: Перенос штатного nginx на порт 28443

## Цель

Пользователь обращался к `http://nl-sp-p3pg-ad1.ao.nlmk:28443/GantPool/GetGantDescr`,
но nginx на 28443 не слушался — штатный nginx был опубликован на 29003
(`29003:80`). Перенести точку входа nginx на 28443.

## Что сделано

### `docker-compose.yml`

- Сервис `nginx`: проброс порта `29003:80` → `28443:80`.
- `HEAT_SCRAPE_URL` default обновлён на `:28443`.

### `docker-compose.cache-test.yml`

- Изолированный стенд `cache-test` ранее занимал 28443, чтобы не конфликтовать
  со штатным nginx на 29003. Теперь, когда штатный nginx переехал на 28443,
  стенд переведён на свободный порт `28444:80` (комментарий и пример запуска
  теста синхронизированы).

### Скрипты и тесты

`29003` → `28443` в:
- `message_counter.py` (DEFAULT_URL, resolve_runtime_url),
- `load_test.py`, `load-test-memory.py`,
- `ods-test-query-datahub.py`, `ods-test-query-datahub-diag.py`,
- `test-crash-handler.py`,
- `scripts/heat-scraper.py`, `scripts/comprehensive-performance-test.py`,
- `scripts/performance-regression-test.sh`,
- `run-load-test.sh`, `health-check.sh` (nginx health на 28443).

### Документация

`29003` → `28443` в `README.md`, `network-architecture.md`, `TODO.md`,
`scripts/PRE_COMMIT_README.md`.

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `./health-check.sh all` — rc=0, `nginx endpoint OK (port 28443/nginx-health)`.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0, запросы на
  `127.0.0.1:28443`.
- `curl http://nl-sp-p3pg-ad1.ao.nlmk:28443/GantPool/GetGantDescr` — nginx отвечает
  (400 "HTTP method GET is not supported" — это ответ бэкенда KC-2 App-Server,
  эндпоинт требует POST; прокси-цепочка до бэкенда работает).

## Итог

Точка входа nginx перенесена с 29003 на 28443, cache-test ушёл на 28444.
Все ссылки и health-check синхронизированы.
