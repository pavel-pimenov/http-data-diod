# round 310 — адаптация генератора дашбордов на удалённую Grafana monitor.dp.nlmk.com

## Задача

Генератор дашбордов (`scripts/generate-grafana-dashboards.py`) по умолчанию
нацелен на локальный стек Grafana (`http://localhost:3000`, user/password admin).
Нужно нацелить его на удалённую Grafana `https://monitor.dp.nlmk.com`, куда
пользователь создал папку дашбордов, и хранить API-токен вне git.

## Конфигурация с токеном вне git

Создан gitignored-конфиг `scripts/grafana-config.json`:

```json
{
    "grafana_url": "https://monitor.dp.nlmk.com",
    "grafana_user": "",
    "grafana_password": "",
    "grafana_api_key": "glsa_***",
    "prometheus_url": "",
    "discover_metrics": false,
    "correct_dashboards": true
}
```

- Токен API (`glsa_***`) лежит только в этом файле, который добавлен в
  `.gitignore` — в git не попадёт.
- Ключи конфига совпадают с тем, что читает `load_configuration()` в
  `generate-grafana-dashboards.py` (`grafana_url`, `grafana_api_key`, ...).

## rebuild-and-run.sh: приоритет конфига

Блок синхронизации Grafana-дашбордов в `rebuild-and-run.sh` переписан:
1. если существует `scripts/grafana-config.json` — берётся URL и токен из него,
   скрипт запускается с `--config scripts/grafana-config.json`;
2. иначе — прежнее поведение с env-переменными `GRAFANA_URL`/`GRAFANA_USER`/
   `GRAFANA_PASSWORD` (локальный стек, default `http://localhost:3000`).

## Папка дашбордов

Пользователь создал папку на удалённой Grafana `https://monitor.dp.nlmk.com/dashboards/f/cg78ka5lxhm9sb/`,
uid `cg78ka5lxhm9sb`, title **`http-data-diod`** (id 7835).

В `generate-grafana-dashboards.py` константа `GRAFANA_FOLDER_NAME` обновлена
`'l2-http-diod'` → `'http-data-diod'`, чтобы дашборды ложились в созданную
пользователем папку, а не в новую `l2-http-diod` (uid `cg78l54rdzf28d`, id 7836).

`GrafanaAPI.ensure_folder()` ищет папку по title через `/api/folders` и создаёт
при отсутствии — идемпотентно. `correct_dashboard_panels()` дополнительно
проверяет, что существующий дашборд лежит в правильной папке (`wrong_folder`),
и перемещает при необходимости — поэтому уже запушенные в `l2-http-diod`
дашборды автоматически переехали в `http-data-diod`.

## Datasource

Токен не имеет права создавать datasource: POST `/api/datasources` возвращает
403 Forbidden. На удалённой Grafana datasource с uid `prometheus` **не
существует** — реальные datasource:
- `VictoriaMetricsPromxy` (uid `ycnchUtNz`, default) → `https://metrics.dp.nlmk.com/prom-liver`;
- `VictoriaMetricsNoFilter` (uid `W7dOtnsHk`) → `https://promxy.dp.nlmk.com`.

Дашборды ссылались на uid `prometheus`, которого нет → панели не находили
datasource. В конфиг добавлено поле `prometheus_uid` (`ycnchUtNz`), а
`generate-grafana-dashboards.py` читает его и переопределяет модульную константу
`PROMETHEUS_UID` в `main()` (`global PROMETHEUS_UID`). Локальный стек по-прежнему
использует uid `prometheus` (default).

## Фикс отображения виртуалок (переменная vm)

Виртуалки не отображались, потому что переменная `vm` (фильтр всех панелей
`host=~"${vm:regex}"`) читала `label_values(up, host)`. На удалённой Grafana
метрика `up` **не несёт label `host`** — у неё есть `instance`, `pod`,
`namespace` и т.п. → список виртуалок пустой → фильтр ни на что не матчился.

Исправлено: `create_dashboard_base()` получил параметр `vm_metric` — метрика,
по которой строится переменная `vm` (`label_values(vm_metric, host)`). Каждый
дашборд показывает только узлы своего режима:
- прокси-режим (`l2-proxy`, `l2-slo-tracking`) → `l2_proxy_health_ready` →
  узлы `k1-datahub`, `k2-datahub`;
- воркер-режим (`l2-worker`, `l2-sentry-delivery`) →
  `l2_worker_requests_processed_total` → узлы `k1l25-services`, `k2l25-services`;
- общие/кросс-режимные (`l2-distributed-tracing`, `l2-alerts`, `l2-server`,
  `l2-db-spider`, `nats-dashboard`, `nginx-metrics`) → `l2_common_build_info`
  (все 4 узла).

**Почему l2-worker не показывал графики:** изначально переменная читала
`label_values(l2_proxy_health_ready, host)` — метрику **только прокси**, поэтому
список содержал лишь `k1-datahub`/`k2-datahub`. Воркер живёт на `*l25-services`
хостах, и выбранный в URL `var-vm=k2-datahub` не матчил воркерные серии →
панели пустые. После привязки переменной к метрике режима в l2-worker в
дропдауне только `k1l25-services`/`k2l25-services`.

**Почему не один общий список на 4 узла:** прокси и воркер стоят на разных
хостах (`*datahub` vs `*l25-services`), поэтому общий дропдаун на 4 узла
заставлял выбирать нерелевантный узел. Переменная теперь фильтрует узлы по
метрике режима дашборда.

Тот же фикс применён к `scripts/generate-grafana-dashboards-ks.py` (форк
генератора с англ. подписями, лежит рядом, не используется в сборке):
`create_dashboard_base(vm_metric=...)`, переменная `vm` + `prometheus_uid`
приведены к тому же виду.

## Одиночный выбор сервера

По запросу убрана возможность выбрать несколько серверов одновременно: в
переменной `vm` `multi` и `includeAll` переключены на `False` — дашборд
показывает данные только одного выбранного сервера (dropdown без чекбоксов и
без опции «All»). Применено в обоих генераторах (`generate-grafana-dashboards.py`
и `generate-grafana-dashboards-ks.py`).

## Фикс панели «Хот-клиенты (нормированная нагрузка client-id)»

Панель (id 71) в l2-proxy не отображалась: PromQL запрос использовал
`clamp_min(scalar(max(...)), 1e-6)` — `scalar()` превращает вектор `max()` в
скаляр, а `clamp_min()` принимает только instant vector → ошибка парсинга
`expected type instant vector in call to function "clamp_min", got scalar`,
панель возвращала 400 и не рисовала ничего.

Исправлено: убран `scalar()` — `max()` возвращает вектор, который
`clamp_min()` принимает корректно:

```
topk(10, rate(l2_proxy_per_client_id_requests_total{host=~"${vm:regex}",client_id!="unknown"}[5m])
      / clamp_min(max(rate(...[5m])), 1e-6))
```

Проверено на живом datasource: для `k1-datahub`/`k2-datahub` запрос возвращает
нормированные значения (1.0 у хот-клиента, ~0.3/0.05 у остальных). Применено в
обоих генераторах.

## Проверка

- `python3 scripts/generate-grafana-dashboards.py --config scripts/grafana-config.json --correct-dashboards`
  — `Dashboard correction complete: 10/10 successful`, лог
  `Datasource UID overridden to: ycnchUtNz`.
- Все 10 дашбордов лежат в папке `http-data-diod` (id 7835).
- Сохранённый `l2-proxy`: переменная
  `label_values(l2_proxy_health_ready, host)`, datasource uid `ycnchUtNz` и на
  переменной, и на панелях.
- `python3 scripts/generate-grafana-dashboards.py --check` — проходит
  (валидация + кросс-чек с C++-регистрацией).
- `git check-ignore scripts/grafana-config.json` — файл игнорируется, в git не
  попадает.
- `bash -n rebuild-and-run.sh` — синтаксис валиден.
