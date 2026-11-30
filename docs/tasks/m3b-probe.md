# Задание: веха M3b — живой замер probe

Контекст: `docs/architecture.md`, разделы «Загрузчик» (`probe-dump`, коды 18 и 19) и «Замер». Probe ставит восемь хуков `cairo.dll` только на чтение и всегда вызывает исходную функцию: `cairo_pattern_create_for_surface`, `cairo_show_glyphs`, `cairo_set_source_rgba`, `cairo_set_source_rgb`, `cairo_pattern_create_rgb`, `cairo_pattern_create_rgba`, `cairo_pattern_add_color_stop_rgb`, `cairo_pattern_add_color_stop_rgba`. Данные снимаются `probe-dump` в JSON (stdout), снимок версии 2. Код прежней реализации (`D:\projects\darktheme`) не читать.

## Стенд и правила

- Тестовая ИБ `D:\tmp\Платформа\1`, конфигуратор x64 8.3.27, светлая тема, тема **не** загружена.
  `"C:\Program Files\1cv8\8.3.27.1989\bin\1cv8.exe" DESIGNER /F"D:\tmp\Платформа\1"`
- Каждый `probe-load` — только после подтверждения «окно „Конфигуратор“ открыто ≥ 25 с» (оркестратор спрашивает владельца). Загрузчик сам наблюдает окно ещё 25 с.
- Действия в 1С — основная сессия (computer use) или владелец. Тестировщик и роли кликов не делают.
- Дампы — только в scratchpad сессии: `cfgdark_x64 probe-dump > <scratchpad>\D0.json`. В репозиторий, `logs/` и `docs/` — не класть; в документацию — только числа, hex и basename. Перенаправлять через `cmd /c "… > файл"`: `>` в Windows PowerShell 5.1 дописывает BOM (или читать файл как `utf-8-sig`). Окно конфигуратора должно быть развёрнуто: у свёрнутого окна хуки не получают вызовов.
- Каждый `probe-dump` обнуляет счётчики эпохи (`calls`, `hits`, `runs`, `glyphs`, `alpha_lt1.calls`, `fills.calls`, `dup`, `frame`). `first_ms`, `layout` и `overflow` копятся с `DtStart`.
- Длина сессии не ограничена; между соседними дампами — не больше 15 мин (кольцо шкалы — 4096 корзин по 250 мс ≈ 17 мин). Шкала накопительная: каждый дамп печатает корзины с номера `timeline.from` (корзина предыдущего дампа) и дальше, значения — суммы с `DtStart`; корзина `from` повторяется в соседних дампах с выросшим значением.
- Пересборка `build.cmd` — только после `probe-unload`: пересобранный файл не совпадёт с модулем в памяти, и `probe-unload` / `probe-dump` откажут кодом 16.

## Smoke (тестировщик, до сессий)

1. `build.cmd x64` и `build.cmd x86` — 0 failed.
2. `cfgdark_x64 status` — probe «готова», цель одна.
3. После подтверждения владельца: `cfgdark_x64 probe-load` → код 0.
4. `cfgdark_x64 probe-dump` → код 0, JSON разбирается, `schema` = 2; записать `hooks.*.state`, `hooks.*.patch` (8 хуков: `ok` или `absent`), `getters_missing`, `features`, `patch`; `patch.journal` < 4096.
5. Второй `probe-dump` через 5–10 с → `epoch` = 2, `t_prev_ms` = `t_ms` первого, `timeline.from` > 0.
6. `cfgdark_x64 probe-unload` → код 0; `status` — probe «нет», объект активности «нет».
7. 1С жив, кадр светлый, без артефактов (визуально — основная сессия).
8. Smoke серии: после подтверждения владельца `probe-load`, серия с `-Count 3` (раздел «Серия дампов в фоне») при окне 1С на переднем плане; основная сессия снимком проверяет, что фокус и окно 1С не сменились, пока идёт серия; `series.tsv` — три строки с кодом 0 и `done`; затем `probe-unload`.

Стоп и вопрос владельцу: `DtStart` вернул 3 (не найден `cairo.dll` или ни одного хука), 4 (ACG) или 5; любой хук `failed`; `patch.journal` ≥ 4096 или `patch.journal_full` > 0; 1С упал или завис. Код выхода 19 (`DtStart` не завершён, модуль оставлен в процессе) — стоп, затем `probe-unload` и вопрос владельцу.

## Сессия 1 (проведена 2026-11-23)

Сценарии D0–D3, S1–S9 с тремя хуками; итоги — `docs/measurements.md`, «Замер probe (веха M3b), сессия 1». S10 и T_settle не получены (шкала переполнилась). Добор — сессия 1b.

## Серия дампов в фоне

Скрипт кладётся в scratchpad сессии (`<scratchpad>\series.ps1`), не в репозиторий. Вызывает только `probe-dump` — никогда `load`, `unload`, `probe-load`, `probe-unload`. В автозагрузку и планировщик не ставится; запускается вручную, скрытым окном, на время одной сессии. Сохранить в UTF-8 с BOM (Windows PowerShell 5.1 читает файл без BOM как ANSI); строки в коде скрипта — только ASCII.

Параметры: `-Pid` — pid конфигуратора (из `status`), `-Period` — период P в секундах (по умолчанию 15), `-Count` — число дампов K, `-OutDir` — каталог в scratchpad. Моменты дампов — по сетке T0 + i·P от старта скрипта, без накопления сдвига. Дамп i — `D<i>.json` (stdout) и `D<i>.err` (stderr). Строка `series.tsv` на дамп: номер, ISO-время начала, ISO-время конца, код выхода (через табуляцию). Первый код ≠ 0 — строка `stop` с номером и кодом, выход. В конце — строка `done`.

```powershell
# series.ps1 - фоновая серия probe-dump (M3b). Только probe-dump; load/unload/probe-load/probe-unload - никогда.
# Не ставится в автозагрузку. Лежит в scratchpad сессии, не в репозитории.
param(
  [Parameter(Mandatory = $true)][Alias('Pid')][int]$TargetPid,  # $PID в PowerShell занят текущим процессом
  [int]$Period = 15,
  [Parameter(Mandatory = $true)][int]$Count,
  [Parameter(Mandatory = $true)][string]$OutDir
)
$ErrorActionPreference = 'Stop'
$exe = 'D:\projects\1c-configurator-dark\out\x64\cfgdark_x64.exe'
if ($Period -lt 1 -or $Count -lt 1) { throw 'Period and Count must be >= 1' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$tsv = Join-Path $OutDir 'series.tsv'

function Write-Row([string]$line) {
  [IO.File]::AppendAllText($tsv, $line + "`r`n", [Text.Encoding]::ASCII)
}

$i = -1
trap {
  Write-Row ("stop`t{0}`terror" -f $i)
  exit 2
}

$sw = [Diagnostics.Stopwatch]::StartNew()  # T0
for ($i = 0; $i -lt $Count; $i++) {
  # Сетка T0 + i*P: задержка одного дампа не сдвигает следующие.
  $wait = [long]$i * $Period * 1000 - $sw.ElapsedMilliseconds
  if ($wait -gt 0) { Start-Sleep -Milliseconds ([int]$wait) }
  $json = Join-Path $OutDir ('D{0}.json' -f $i)
  $err = Join-Path $OutDir ('D{0}.err' -f $i)
  $begin = (Get-Date).ToString('o')
  # cmd /c "cfgdark_x64.exe probe-dump --pid N > Di.json 2> Di.err", без окна.
  $psi = New-Object Diagnostics.ProcessStartInfo
  $psi.FileName = $env:ComSpec
  $psi.Arguments = '/c ""{0}" probe-dump --pid {1} > "{2}" 2> "{3}""' -f $exe, $TargetPid, $json, $err
  $psi.UseShellExecute = $false
  $psi.CreateNoWindow = $true
  $p = [Diagnostics.Process]::Start($psi)
  $p.WaitForExit()
  $code = $p.ExitCode
  $p.Dispose()
  $end = (Get-Date).ToString('o')
  Write-Row ("{0}`t{1}`t{2}`t{3}" -f $i, $begin, $end, $code)
  if ($code -ne 0) {
    Write-Row ("stop`t{0}`t{1}" -f $i, $code)
    exit 1
  }
}
Write-Row 'done'
```

Запуск скрытым окном (пути без пробелов — `Start-Process` не берёт аргументы в кавычки; `-ExecutionPolicy Bypass` действует только на этот процесс):

```powershell
Start-Process powershell -WindowStyle Hidden -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', '<scratchpad>\series.ps1', '-Pid', '<pid>', '-Period', '15', '-Count', '<K>', '-OutDir', '<scratchpad>\series1b')
```

K выбирается с запасом: длительность сценариев с простоями / P + 8. До строки `done` (или `stop`) `probe-unload` не вызывать: совпав с дампом, он получит 17; между дампами — выгрузит probe, и серия остановится строкой `stop` с кодом 13.

## Сессия 1b (добор, с серией)

1. Запуск конфигуратора → подтверждение владельца «окно ≥ 25 с» → `probe-load` (25 с держит загрузчик) → код 0.
2. Запуск серии (`-Pid` из `status`, P = 15 с).
3. Владелец один раз щёлкает по окну 1С (возвращает фокус после запуска); оркестратор проверяет снимком, что окно 1С на переднем плане и развёрнуто.
4. Во время серии оркестратор оболочку не вызывает; номер текущего дампа узнаёт чтением `series.tsv` инструментом Read. Каждый сценарий — в окне ≥ 2P между дампами, с простоем ≥ 2P до и после; разметка сценария — «после дампа k, до дампа m» (по `series.tsv`).
5. Готовность без ввода: первые 8 дампов (2 мин) — простой.
6. Сценарии:
   - S1 — прокрутка большого модуля (≥ 1000 строк) 10 с;
   - S2 — открыть новый модуль;
   - S3 — прокрутить его 10 с;
   - S4 — F1 впервые;
   - S5 — главное и контекстное меню, по 5 раз;
   - S6 — «Параметры», пройти вкладки, «Отмена»;
   - S7 — 10 наведений на «Сохранить»;
   - S8 — контроль: 10 наведений на соседнюю кнопку;
   - S9 — пробел в модуле → простой 2P → Ctrl+Z;
   - S10 — делает владелец по просьбе в чате: свернуть и развернуть окно 1С два раза с паузой 5 с, затем написать «готово»;
   - S11 — закрыть вкладку модуля и открыть тот же модуль снова.
7. После `done` — `probe-unload` → код 0; `status` — probe «нет».

## Сессия 2 (цвета редактора по умолчанию, через `1cv8.pfl`)

Как в M3a (`docs/measurements.md`, «Как получены значения 1С по умолчанию»); настройки подсветки — общие для пользователя Windows.

1. Конфигуратор закрыт. Резервная копия `%APPDATA%\1C\1cv8\1cv8.pfl` в scratchpad, записать хеш (SHA-256) копии.
2. При закрытом конфигураторе удалить блок `ModuleColorCategory` из `1cv8.pfl`.
3. Запуск конфигуратора → снова подтверждение владельца «окно ≥ 25 с» → `probe-load` → серия → S1–S3 (и S2 — новый модуль) по порядку сессии 1b → после `done` `probe-unload`.
4. Выход из конфигуратора. При закрытом конфигураторе вернуть копию `1cv8.pfl`, сверить хеш с записанным.
5. Запуск конфигуратора, проверка восстановления как в M3a: в «Параметрах» видны значения владельца, диалог закрыть «Отменой». После выхода — сверить блок `ModuleColorCategory` в `1cv8.pfl` с копией.
6. Сравнить `text_colors` и `fills` под умолчаниями с таблицей M3a «Редактор модулей: цвета по умолчанию».

## Готовность и T_settle

- (а) `timeline`: корзины с `new_ptr` / `new_hash` после `probe-load` — когда перестают появляться;
- (б) S10: `calls.new_ptr` ≈ 0 в эпохах S10;
- (в) T_settle для S2, S4, S6, S11: начало реакции — первая корзина с `pattern_calls` + `glyph_runs` > 0 после ≥ 2 с тишины (8 пустых корзин подряд); T_settle — от начала реакции до последней корзины окна сценария с `new_ptr` / `new_hash`.
- Окно сценария недействительно, если в его эпохах вырос `overflow.timeline_lost`, `overflow.timeline_overflow` или `overflow.ptr_full`, или `calls.timeline_late` > 0.

Эталон готовности до 25 с при поздней загрузке не измерить: M3b даёт только состояние в ранний допустимый момент и T_settle.

## Что записать в `docs/measurements.md`, раздел «M3b»

- версия платформы, битность, `hooks` (state/patch, 8 хуков), `getters_missing`, `features`, `patch.journal`;
- вердикт раскладки: `layout.decisive24` ≥ 1000, доля `decisive24 / (decisive24 + decisive20)` ≥ 99 %, `self_check` = `passed`;
- цвета текста (`text_colors.rgba`) по модулю (`caller`) и сценарию; `color_inexact`;
- альфа < 1: `alpha_lt1` (rgba, caller, calls), `calls.rgba_alpha_zero`;
- `fills` по виду (`kind`), вызывающему и сценарию; доля `_rgb` против `_rgba` (`set_rgb_calls` против `rgba_calls`, `pat_rgb_calls` против `pat_rgba_calls`); `fill_inexact`;
- градиенты: `stop_rgb_calls`, `stop_rgba_calls`, `stop_offset0`, `stop_offset1`, `stop_offset_mid`, `stop_offset_bad`; оценка числа стопов на градиент = все стопы / `stop_offset0`;
- сравнение цветов `fills` с `from` в `themes/default/palette.json`: какие есть, каких нет;
- хеш-кандидат «Сохранить»: hex, w×h, кратность `hits` в S7 против S8 (S9 — смена состояния);
- верхние бины `dup.bins` (dx, dy, признаки) для S2, S3 и S11, `dup.dt_log2`;
- кадр S1: среднее `frame.sum_us / frame.count`, p50/p90 по `frame.hist` (бин 250 мкс), `overhead_ticks / orig_ticks` — с пометкой, что кадр с восемью хуками не сравним с сессией 1;
- готовность (а), (б), T_settle;
- сессия 2: `text_colors` и `fills` под умолчаниями против таблицы M3a; хеши копии и возвращённого `1cv8.pfl`.

Только числа, hex и basename. Текст модулей, заголовки окон и снимки экрана в документацию не попадают.

## Если данных нет

- `text_colors` пуст при ненулевом `calls.glyph_calls` — смотреть `calls.source_nonsolid`, `calls.color_error`.
- `calls.glyph_calls` = 0 — текст, вероятно, идёт через `cairo_show_text_glyphs`: ещё один хук только по решению владельца.
- Хук градиента или `set_source_rgb` в состоянии `absent` — записать: функции нет в этой сборке `cairo.dll` или это форвардер.
- Нет корреляции «Сохранить» в S7–S9 (`hits` S7 ≈ S8) — стоп и решение владельца: значок может рисоваться не через `cairo_pattern_create_for_surface`.
- `overflow.*_full` > 0 — таблица мала; записать, данные остаются верными для попавших ключей. Исключение — `overflow.ptr_full` (счётчик накопительный): если он вырос между дампами, `new_ptr` в этой эпохе занижен, и выводы о готовности (а), (б), T_settle по ней недействительны.
