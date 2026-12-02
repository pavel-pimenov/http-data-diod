# Раунд 299: Объединение изолированного стенда cache-test в основной compose

## Цель

Изолированный стенд кеширования POST-запросов (`docker-compose.cache-test.yml`
+ `nginx-cache-test.conf`) жил отдельным compose-файлом на порту 28444.
Объединить его с основным стеком: `/GantPool/GetGantDescr` POST должен
кешироваться на штатном nginx `:28443`, а лишний compose-файл — исчезнуть.

## Что сделано

### `nginx.conf`

- Убрана тестовая ветка `location /cache-test/` (нужна была только стенду).
- Общий regex `^/(DataHubRobots/DataHubSrv|DataHub/DataHubSrv|GantPool/GetGantDescr)$`
  разбит на два location:
  - DataHub-маршруты (`DataHubRobots/DataHubSrv`, `DataHub/DataHubSrv`) — как
    раньше, без кеширования;
  - `GantPool/GetGantDescr` — включён `proxy_cache POST_CACHE` (кеш 200 на 10s,
    ключ `$scheme$request_method$host$request_uri|$request_body`, lock против
    thundering-herd, заголовок `X-Cache-Status`).
- Зона кеша `POST_CACHE` переиспользована как есть.

### Удалённые файлы

- `docker-compose.cache-test.yml`
- `nginx-cache-test.conf`

### Замечание

Основной воркер уже ходит в реальный ODS (`L2_SERVER_URLS` в `.env` содержит
`https://odskc2.nlmk/GantPool/GetGantDescr`), поэтому кеширование на nginx
достаточно — отдельная цепочка cache-test не нужна.

## Проверки

- `./rebuild-and-run.sh` — rc=0, nginx healthy с новым конфигом.
- POST `http://nl-sp-p3pg-ad1.ao.nlmk:28443/GantPool/GetGantDescr`:
  первый запрос `X-Cache-Status: MISS`, повторный идентичный — `HIT`.
- `./health-check.sh all` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.

## Итог

POST-кеш GantPool перенесён в штатный nginx:28443, изолированный стенд удалён.
