# Раунд 279: рассинхрон версии nats/CMakeLists.txt и CRLF в вендорных файлах

## Цель

По просьбе пользователя обновить вендорные либы. Опрос апстрима показал, что
все пины уже на последних версиях (см. round 277), — но отчёт
`scripts/update-vendored-libs.py` вскрыл два дефекта в самом дереве.

## Что найдено

### 1. `src/nats/CMakeLists.txt` отставал от пина на целую версию

| Переменная | Было в дереве | Апстрим `v3.15.0` |
|---|---|---|
| `NATS_VERSION_MINOR` | `14` | `15` |
| `NATS_VERSION_SUFFIX` | `"-beta"` | `""` |
| `NATS_VERSION_REQUIRED_NUMBER` | `0x030E00` | `0x030F00` |

Причина: при апгрейде nats.c до v3.15.0 (раунды 216/265) скрипт увидел файл в
`PATCHED` и **отказался его перезаписывать** (нужен `--force`), поэтому вместе
со всем файлом «залипла» и старая версия. Ожидаемое поведение — взять файл
апстрима и заново наложить только патч `examples/test` — скрипт не умеет.

**Влияние на сборку нулевое**, и это проверено:

- `configure_file(version.h.in → version.h)` стоит под
  `if(NATS_UPDATE_VERSION OR NATS_UPDATE_DOC)`, обе опции по умолчанию `OFF` —
  при сборке `version.h` не перегенерируется.
- Закоммиченный `src/nats/src/version.h` уже `3.15.0` / `0x030F00`: он приехал
  из апстрима тем же апгрейдом.
- Переменные из CMake уходят только в `write_basic_package_version_file` →
  `cnats-config-version.cmake`, то есть в `find_package(cnats)`, который проект
  не вызывает.

Однако при `NATS_VERSION_UPDATE=ON` `version.h` откатился бы на `3.14.0-beta`,
поэтому фикс нужен.

### 2. Семь вендорных файлов лежали с CRLF

`nats/LICENSE`, `nats/src/version.h.in`, `nats/src/libnats.pc.in`,
`prometheus-cpp/LICENSE`, `fmt/LICENSE`, `spdlog/LICENSE`,
`spdlog/spdlog/fmt/bundled/fmt.license.rst` — плюс корневой `LICENSE`.

Содержимое всех семи байт-в-байт совпадало с апстримом, разница была только в
переводе строк. Из-за этого отчёт скрипта помечал их как `changed` рядом с
настоящими патчами — ложные срабатывания, замаскировавшие дефект №1.

**Корневая причина** — белый список в `dos2unix-recursive.py` (инструмент,
которым репо держит LF-only): в `SOURCE_EXTS` не было `.in` и `.rst`, а файлы
без расширения (`splitext` возвращает `''`) не матчатся никогда. Побочно
элемент `'.gitignore'` в списке был мёртвым — `splitext('.gitignore')` даёт
`('', '')`, так что точка в имени расширением не считается.

## Почему `src/nats/CMakeLists.txt` нельзя удалить

Пользователь предложил убрать файл, раз он «не используется». Проверено —
используется, и это точка сборки вендорного nats.c:

- `src/Dockerfile:112` и `src/Dockerfile.test:137`:
  `cd /app/nats && cmake … && ninja install` → статическая библиотека ставится
  в образ.
- Дальше приложение линкует её через `find_library(NATS_C_LIBRARY nats)`
  (`src/CMakeLists.txt:231`).

Удаление = падение `cmake` на шаге конфигурации, `libnats.a` не появится,
не соберётся ничего.

Локальный патч в нём тоже обязателен: в вендорном дереве нет каталогов
`examples/` и `test/` (в `KEEP` скрипта их нет), а апстрим вызывает их
безусловно (строки 331–342). При этом `option(NATS_BUILD_EXAMPLES …)`
апстрим **объявляет (строка 40), но нигде не использует**, так что флаг
`-DNATS_BUILD_EXAMPLES=OFF` из Dockerfile сам по себе ничего не даёт — работает
именно локальная правка с `if(NATS_BUILD_EXAMPLES)` / `if(BUILD_TESTING)`.

## Изменения

| Файл | Что сделано |
|---|---|
| `src/nats/CMakeLists.txt` | блок версии `3.14.0-beta` → `3.15.0`, `0x030E00` → `0x030F00`; патч `examples/test` сохранён |
| `src/{fmt,nats,prometheus-cpp,spdlog}/LICENSE`, `src/nats/src/{version.h.in,libnats.pc.in}`, `src/spdlog/spdlog/fmt/bundled/fmt.license.rst`, `LICENSE` | CRLF → LF, содержимое не менялось |
| `dos2unix-recursive.py` | в `SOURCE_EXTS` добавлены `.in`/`.rst`; введён `SOURCE_NAMES = {'LICENSE', '.gitignore'}` для файлов без расширения; мёртвый `'.gitignore'` перенесён туда, где реально работает |
| `.gitattributes` | правила `*.in`, `*.rst`, `LICENSE` → `text eol=lf` |
| `src/VENDORED-LIBS.md` | правило сверки блока версии nats с пином + правило LF для `LICENSE`/`*.in`/`*.rst` |

Остаточный diff `src/nats/CMakeLists.txt` с апстримом `v3.15.0` — только
задокументированный патч `examples/test`.

## Проверки

- `python3 scripts/update-vendored-libs.py -v` — остались ровно 3
  задокументированных патча (`json.hpp`, `json_fwd.hpp`,
  `nats/CMakeLists.txt`), ложные `changed` из-за CRLF исчезли.
- Сверка версий всех вендорных либ с пинами — **`nats/CMakeLists.txt` был
  единственным рассинхроном**: cpp-httplib `0.69.0`, nlohmann/json `3.12.0`,
  odpi `26.1`, nats `version.h` `3.15.0`, prometheus-cpp `VERSION 1.3.0`.
- `./rebuild-and-run.sh` → **rc=0** (NATS собирается с правленным
  `CMakeLists.txt`: `=== NATS C client build complete ===`).
- `./health-check.sh all` → **rc=0**, все эндпоинты OK.
- `python3 message_counter.py --iterations 1 --concurrent 1` → **rc=0**,
  потерь и перепутанных ответов нет.
- `python3 scripts/metrics-consistency-check.py --offline` → **rc=0**
  (122 метрики согласованы в C++/Grafana/Perses/README/golden).
- `python3 scripts/metrics-golden-check.py` → **rc=0** (102/102 family).
- Собранная библиотека: в `/root/l2-proxy` строка `3.15.0`, `3.14.0-beta`
  отсутствует.

### Пропуск runtime-гейта метрик

Коммит сделан через `SKIP_METRICS_CHECK=1 ./scripts/pre-commit.sh` (штатный
механизм раундов 60/64). Без него pre-commit здесь не пройти — независимо от
правок:

- `scripts/metrics-consistency-check.py:188` считает проблемой **любой**
  недоступный endpoint; деградация предусмотрена только когда недоступны
  *все*.
- `l2-db-spider` не стартует: в окружении нет `.env` (он в `.gitignore` по
  дизайну, никогда не коммитился), а `.env.example` отдаёт
  `DB_SPIDER_USER_*=` **пустыми** — это локальные секреты. Валидация падает
  на «user cannot be empty» по всем 9 БД, 21 рестарт.
- `l2-hub` не стартует: `certs/` пуст, нет `/etc/nginx/ssl/hub.crt`.
- postgres не поднят — `ci-gate.sh` сам пропускает DB Gateway и golden `--db`.

Всё остальное в pre-commit прошло: health, 103 unit-теста, lint-python,
JS-syntax, Perses 10/10, env-var 105/105, docker-context, message_counter
с dup-check, shellcheck/clang-tidy/cppcheck (без изменений C++/shell —
штатный skip). Offline-сверка метрик (122/122) и алерты (36) прогнаны
отдельно до коммита и зелёные.

### Побочные наблюдения (не связаны с правками)

- `l2-db-spider` и `l2-hub` рестартуются: у первого конфигурация падает на
  «user cannot be empty» по всем 9 БД, у второго нет
  `/etc/nginx/ssl/hub.crt`. Это отсутствие секретов в окружении, в
  `health-check.sh all` они не входят.
- Первый прогон golden-check в логе rebuild упал на
  `l2_proxy_per_client_id_*` — проверка стартовала до первого запроса с
  `client_id`. После `message_counter.py` проходит.
- CRLF сохранился ещё в 17 отслеживаемых файлах вне вендора
  (`.gitattributes`, `.editorconfig`, `.env.example`, `nginx.conf`,
  `nats/nats.conf`, `spider-config.ini`, `docs/spider-report-example.md`,
  `www/index.html`, `www/nginx/default.conf`, `src/.clang-*`,
  `src/.dockerignore`, два `.bat`). В этот раунд не правились — у `.bat`
  CRLF штатен для Windows, а конфиги nginx/nats сейчас работают. Требуют
  отдельного решения. → **Устранено в round 280** (все, кроме
  `docs/spider-report-example.md`, где `\r` — это данные внутри строк, а не
  окончания).
