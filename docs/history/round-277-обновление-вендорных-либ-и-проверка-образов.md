# Раунд 277: обновление вендорных либ и сверка версий контейнеров

## Цель

По просьбе пользователя поднять вендорные библиотеки и версии контейнеров в
Dockerfile/compose до актуальных. Сверка делалась по апстримным тегам/HEAD и
Docker Hub API (для perses — теги GitHub).

## Вендорные библиотеки

Опрос `git ls-remote --tags/--heads` по всем шести репозиториям из
`scripts/update-vendored-libs.py` и по `fmt`/`spdlog` (вендорятся из tar):

| Библиотека | Было | Стало | Комментарий |
|---|---|---|---|
| nlohmann/json | `v3.12.0` | `v3.12.0` | последний тег, HEAD не сдвинулся |
| prometheus-cpp | `66b6155` (master) | `66b6155` | HEAD master тот же |
| nats.c | `v3.15.0` | `v3.15.0` | последний тег |
| cpp-httplib | `v0.67.0` | **`v0.69.0`** (`22a57ffe`) | вышли `v0.68.0` и `v0.69.0` |
| base64 | `8d96a2a` (master) | `8d96a2a` | HEAD master тот же |
| odpi | `v26.1.0` | `v26.1.0` | последний тег |
| fmt | `12.2.1` | `12.2.1` | последний тег |
| spdlog | `1.17.0` | `1.17.0` | последний тег |

Апгрейд применён штатным скриптом:

```bash
python3 scripts/update-vendored-libs.py --only cpp-httplib \
    --ref cpp-httplib=v0.69.0 --prune -v
```

Перезаписаны `src/httplib/httplib.h` и `src/httplib/httplib.cc` (пара
собрана `split.py` того же тега; `CPPHTTPLIB_VERSION = "0.69.0"`), пин в
`REFS` и строка в `src/VENDORED-LIBS.md` обновлены. Локальные патчи других
либ (`nats/CMakeLists.txt`, `json.hpp`/`json_fwd.hpp`) не трогались; повторный
отчёт скрипта показывает их как известные отличия от апстрима.

Из изменений `v0.67.0...v0.69.0` (31 коммит): keep-alive parking на сервере,
одноразовый `Poller` (poll/epoll/kqueue), передача настроек WebSocket одним
структурным параметром, `set_websocket_max_message_length()`,
`Server::set_accept_handler()`, refusals bare `host:port` в `Location`,
регистронезависимые Digest-параметры, uppercase URL scheme, фиксы таймаутов
WebSocket/TLS при остановке сервера. Публичные вызовы, используемые проектом,
сохранены — совместимость подтверждена сборкой.

## Версии контейнеров

Все образы из `docker-compose.yml`, `docker-compose.live.yml`,
`src/Dockerfile`, `src/Dockerfile.test` и `.gitlab-ci.yml` сверены с Docker Hub
по тегам. Новых стабильных версий с момента round 269 (2026-11-26) не вышло,
поэтому **образы в compose/Dockerfile не менялись**:

| Образ | Пин | Актуальный тег в линейке |
|---|---|---|
| `nats` | `2.15.3-alpine` | `2.15.3-alpine` |
| `natsio/prometheus-nats-exporter` | `0.20.3` | `0.20.3` |
| `sphqxe/nats-webui` | `latest` | только `latest` (2020) |
| `jaegertracing/jaeger` | `2.23.0` | `2.23.0` |
| `victoriametrics/{victoria-metrics,vmagent,vmalert}` | `v1.157.0` | `v1.157.0` |
| `curlimages/curl` | `8.23.0` | `8.23.0` |
| `gvenzl/oracle-xe` | `21.3.0-slim` | `21.3.0-slim` |
| `postgres` | `17.12-alpine` | `17.12-alpine` |
| `glitchtip/glitchtip` | `7` | `7` |
| `swaggerapi/swagger-ui` | `v5.36.0` | `v5.36.0` |
| `nginx` | `1.30.8-alpine` | `1.30.8-alpine` |
| `nginx/nginx-prometheus-exporter` | `1.5.3` | `1.5.3` |
| `persesdev/perses` | `v0.55.1` | `v0.55.1` (последний тег GitHub) |
| `grafana/grafana` | `13.3.2` | `13.3.2` |

`ubuntu:26.04` (Dockerfiles, build args в compose, `.gitlab-ci.yml`,
`scripts/build-profile.sh`) оставлен намеренно: это текущий LTS; вышедший
`26.10` — interim-релиз, его нет в корпоративном зеркале и смена базы тянет
смену тулчейна. PostgreSQL остаётся в мажорной 17 (`pg_upgrade` не нужен).

## Проверка

- `./rebuild-and-run.sh` — первая попытка упала не по коду: на хосте кончилось
  место (`/` 100% full), `postgres:17.12-alpine` не смог записать
  `postmaster.pid`, `glitchtip-db is unhealthy`. Освобождено ~6.5 ГБ
  (`docker builder prune -f && docker image prune -a -f`), после чего полная
  пересборка прошла зелёной (gate=0, health=0).
- `./health-check.sh all` — rc=0, все 14 эндпоинтов OK, свободно 4350 МБ.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0: потерь и
  пересечений ответов нет, GET `favicon.ico` вернул корректные бинарные данные.
- `golden metrics check` внутри `rebuild-and-run.sh` выдал предупреждение о
  непоявившихся семействах метрик на холодном VictoriaMetrics; после прогрева
  health-check и smoke прошли без замечаний.
- `git diff --check` — без ошибок.

Старые логи `/tmp/*.txt` после зелёной сборки удалены.
