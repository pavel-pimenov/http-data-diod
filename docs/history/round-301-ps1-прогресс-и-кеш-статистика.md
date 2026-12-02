# Раунд 301: Прогресс + кеш-статистика в PS1-бенчмарке

## Цель

Доработать `tests/test_datahub_benchmark_k2_dynamic_heat_number_with_auth.ps1`:
показывать прогресс, пока идут запросы, и в итоге выводить, сколько попаданий
в кеш (HIT) и промахов (MISS) — на основе заголовка `X-Cache-Status`.

## Что сделано

### `tests/test_datahub_benchmark_k2_dynamic_heat_number_with_auth.ps1`

- URL по умолчанию переведён на `http://nl-sp-p3pg-ad1.ao.nlmk:28443/GantPool/GetGantDescr`
  (штатный nginx с POST-кешем), `TimeoutSeconds` поднят до 10.
- C#-класс: добавлены статические счётчики `_completed`, `_cacheHits`,
  `_cacheMisses`, `_cacheExpired`; `TrackCacheStatus()` читает заголовок
  `X-Cache-Status` из ответа (и из `WebException.Response` для не-200);
  `GetCacheStats()`/`GetCompleted()` — публичные методы для опроса из PS.
- Запросы запускаются в фоновом runspace; основной поток каждые 200 мс
  опрашивает `GetCompleted()` и рисует прогресс-бар
  (`Прогресс: N/Total (P%) ===>`).
- В финальном отчёте добавлен блок «КЕШ POST-ЗАПРОСОВ (X-Cache-Status)»:
  HIT / MISS / EXPIRED и процент попаданий.

## Проверки

- Скрипт PS1 — синтаксически согласован с Python-аналогом; на хосте без
  PowerShell не запускался (pwsh отсутствует), логика сверена по коду.
- Логика кеша уже подтверждена на Python-версии и nginx-логах (round-300).

## Итог

PS1-бенчмарк теперь показывает прогресс и итоговую статистику попаданий
в POST-кеш на основе заголовка `X-Cache-Status`.
