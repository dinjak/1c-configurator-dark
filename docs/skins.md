# Шкуры диалогов: рецепт и сопоставление с 1С

Шаг 2 «Кнопок диалогов» (2026-12-01). Тема подменяет растровые шкуры диалогов 1С своими PNG по хешу поверхности — механизм значков M7 ([architecture.md](architecture.md), раздел «Значки»). Здесь — рецепт дизайнера, по которому PNG нарисованы заново, и таблица «файл → хеш 1С» из `themes/default/icons.json`.

Пиксели 1С в репозиторий не кладутся: ни справочные куски, снятые `probe-surface`, ни скриншоты. Рецепт задаёт цвета и маски сам; из 1С взяты только размеры кусков и их хеши.

## Пересборка

```bat
python -I tools\gen_skins.py --out <каталог> [--preview <лист.png>]
```

`tools/gen_skins.py` — только стандартная библиотека (zlib). Пишет 58 PNG с именами как в `themes/default/icons/` и печатает для каждого размер, хеш нашей поверхности (`fnv1a64-argb32-v1` после premul) и длину файла. `save-dark.png` (значок «Сохранить», M7) генератор не трогает. `--preview` — лист ×4: пять кнопок, вкладка 60×18, флажки, радио, стрелка на фоне `#3C3C4A`.

Сверка 2026-12-01 (Python 3.14.4): вывод `--out` побайтно совпадает со всеми 58 файлами `themes/default/icons/`. Байты PNG зависят от версии zlib; пиксели и хеши — нет. Тест `icons_repo_png_all` (`tests/test_icons.cpp`) проверяет у каждой записи `icons.json`: PNG есть, ≤ 256 КБ, декодируется `core/png`, размер = `w`×`h`, копия в `out\<arch>\themes\default\icons\` совпадает побайтно, хеш нашей поверхности не равен ни одному хешу таблицы.

## Общее

- PNG: 8 бит RGBA, прямая (не умноженная) альфа, фильтр 0, один IDAT (zlib уровня 9).
- Округление — `round_half_up(x) = floor(x + 0.5)`.
- `lerp(a, b, t)` — по каналам, с округлением; `t` обрезается в [0, 1].
- `lighten(c) = c + (255 − c) · 0,14` по каналам; `dark75(c) = c · 0,75`.
- Пиксель с альфой < 255 всегда цвета рамки `B`; альфа 0 — `(0, 0, 0, 0)`.
- `y` в формулах — строка целого элемента (кнопка 0…19, вкладка 0…17), а не куска.

## Кнопка

9-slice высотой 20 = 5 + 10 + 5: углы 5×5, верх и низ 85×5, бока 5×10, центр 85×10. Ширина 85 одинакова у всех кнопок диалога — 1С растягивает кусок.

| Состояние | Рамка `B` | `G0` | `G1` | Блик `H(y)` |
|---|---|---|---|---|
| `normal` — обычная | `#7E7E96` | `#54546A` | `#44445A` | `lighten(F(max(y, 2)))` |
| `default` — по умолчанию («ОК») | `#5470B0` | `#54546A` | `#44445A` | `#3A5A8C` постоянный |
| `hover` — наведение | `#9A9AB8` | `#5F5F78` | `#4E4E66` | `lighten(F(max(y, 2)))` |
| `pressed` — нажатие | `#6A6E96` | `#34343F` | `#3E3E4E` | `dark75(F(max(y, 2)))` |
| `disabled` — неактивная | `#55556A` | `#45454F` | `#3F3F4A` | `F(max(y, 2))` (блика нет) |

Лицо: `F(y) = lerp(G0, G1, (y − 2) / 16)`.

Раскладка ролей (`x` — столбец куска):

| Роль | Размер | Строки |
|---|---|---|
| `top` | 85×5 | y 0 — `B`; y 1 — `H(1)`; y 2…4 — `F(y)` |
| `center` | 85×10 | y 5…14 — `F(y)` |
| `bottom` | 85×5 | y 15…18 — `F(y)`; y 19 — `B` |
| `left` | 5×10 | y 5…14: x 0 — `B`, x 1 — `H(y)`, x 2…4 — `F(y)` |
| `right` | 5×10 | `left`, отражённый по горизонтали |
| `tl` | 5×5 | y 0…4, маски ниже |
| `tr` | 5×5 | `tl`, отражённый по горизонтали |
| `bl` | 5×5 | y 15…19, маски ниже |
| `br` | 5×5 | `bl`, отражённый по горизонтали |

Центр «по умолчанию» в 1С общий с обычной кнопкой: отдельного файла и записи нет (у рецепта `G0`/`G1` этих состояний совпадают, генератор это проверяет).

Углы 5×5. Альфа `tl` (строки сверху вниз); у `bl` — те же строки в обратном порядке:

```text
  0   0 128 235 255
  0 160 255 255 255
128 255 255 255 255
235 255 255 255 255
255 255 255 255 255
```

Классы непрозрачных пикселей (`B` — рамка, `H` — блик, `F` — лицо, цвет по строке `y`):

```text
tl (y 0…4)    bl (y 15…19)
BBBBB         BHFFF
BBHHH         BHFFF
BHFFF         BHFFF
BHFFF         BBFFF
BHFFF         BBBBB
```

## Вкладка (неактивная)

Высота 18 = 8 + 2 + 8: углы 8×8, верх и низ 44×8, середина 44×2, бока 8×2. Рамка `B = #6A6A80`, `G0 = #50506A`, `G1 = #44445A`.

`F(y) = lerp(G0, G1, (y − 2) / 14)`, `H(y) = lighten(F(max(y, 2)))`.

| Роль | Размер | Строки |
|---|---|---|
| `tab_top` | 44×8 | y 0 — `B`; y 1 — `H(1)`; y 2…7 — `F(y)` |
| `tab_mid` | 44×2 | y 8…9 — `F(y)` |
| `tab_bottom` | 44×8 | y 10…16 — `F(y)`; y 17 — `B` |
| `tab_left` | 8×2 | y 8…9: x 0 — `B`, x 1 — `H(y)`, x 2…7 — `F(y)` |
| `tab_right` | 8×2 | `tab_left`, отражённый по горизонтали |
| `tab_tl` / `tab_tr` | 8×8 | y 0…7, маски ниже; `tab_tr` — отражение `tab_tl` |
| `tab_bl` / `tab_br` | 8×8 | y 10…17, непрозрачные; `tab_br` — отражение `tab_bl` |

Альфа `tab_tl`:

```text
  0   0   0 117 204 250 255 255
  0  36 204 255 255 255 255 255
  0 204 255 255 255 255 255 255
117 255 255 255 255 255 255 255
204 255 255 255 255 255 255 255
250 255 255 255 255 255 255 255
255 255 255 255 255 255 255 255
255 255 255 255 255 255 255 255
```

Классы:

```text
tab_tl (y 0…7)   tab_bl (y 10…17)
BBBBBBBB         BHFFFFFF  ×7
BBBBHHHH         BBBBBBBB
BBHHFFFF
BBHFFFFF
BHFFFFFF  ×4
```

## Флажок 13×13

Рамка `#8A8A9A`, углы рамки — тот же цвет с альфой 96, поле `#2C2C38`. Строки 0 и 12: угол, 11 × рамка, угол; строки 1…11: рамка, 11 × поле, рамка.

`check_on` — `check_off` плюс галка `#E6E4D6` (x по строкам):

| y | 3 | 4 | 5 | 6 | 7 | 8 | 9 |
|---|---|---|---|---|---|---|---|
| x | 10 | 9, 10 | 8, 9 | 3, 7, 8 | 3, 4, 6, 7 | 4, 5, 6 | 5 |

## Радиокнопка 13×13

`radio_off` (`.` — прозрачный):

```text
. . . . e d c d e . . . .
. . f b B M M M B b f . .
. f a M F F F F F M a f .
. b M F F F F F F F M b .
e B F F F F F F F F F B e
d M F F F F F F F F F M d
c M F F F F F F F F F M c
d M F F F F F F F F F M d
e B F F F F F F F F F B e
. b M F F F F F F F M b .
. f a M F F F F F M a f .
. . f b B M M M B b f . .
. . . . e d c d e . . . .
```

| Символ | Цвет |
|---|---|
| `F` | `#2C2C38` |
| `M` | `#5B5B69` |
| `B` | `#8A8A9A` |
| `a` `b` `c` `d` `e` `f` | `#8A8A9A`, альфа 214, 171, 128, 107, 46, 26 |

`radio_on` — `radio_off` плюс точка (`K` — `#E6E4D6`, `k` — `#898887`):

| y | x 4 | x 5 | x 6 | x 7 | x 8 |
|---|---|---|---|---|---|
| 4, 8 | | k | K | k | |
| 5, 7 | k | K | K | K | k |
| 6 | K | K | K | K | K |

## Стрелка списка 12×12

Прозрачный фон, треугольник `#BABAC6`: y 4 — x 2…9, y 5 — x 3…8, y 6 — x 4…7, y 7 — x 5…6.

## Файл → хеш 1С

Хеш — `fnv1a64-argb32-v1` исходной поверхности 1С (тот же путь, что у probe). Роли кусков наведения, нажатия, боков и углов «по умолчанию» и «неактивной», радиокнопок, углов, боков и середины вкладки сопоставлены заглушками на живом 1С 2026-12-01 ([measurements.md](measurements.md), «Шкуры диалогов: шаг 2»). Хеши сняты при масштабе экрана 100 %.

| Файл | Размер | Хеш 1С |
|---|---|---|
| `save-dark.png` (M7, не шкура) | 16×16 | `b11298152df3d16c` |
| `btn_normal_tl.png` | 5×5 | `d76507e6e1f32586` |
| `btn_normal_top.png` | 85×5 | `e36761607b76bc94` |
| `btn_normal_tr.png` | 5×5 | `d273793b37f6c583` |
| `btn_normal_left.png` | 5×10 | `b01ed10e6e47f771` |
| `btn_normal_center.png` | 85×10 | `beb8e80831258f9a` |
| `btn_normal_right.png` | 5×10 | `eba761dc93531663` |
| `btn_normal_bl.png` | 5×5 | `0c36472f0636445b` |
| `btn_normal_bottom.png` | 85×5 | `abcbf268d61c64db` |
| `btn_normal_br.png` | 5×5 | `95b24f4e367f78d8` |
| `btn_default_top.png` | 85×5 | `32d92fe71e1bc149` |
| `btn_default_bottom.png` | 85×5 | `5aadd8107d98d392` |
| `btn_default_left.png` | 5×10 | `cdb221affdf8fd70` |
| `btn_default_right.png` | 5×10 | `e0c78f71a2c7de7f` |
| `btn_default_tl.png` | 5×5 | `32a682f1394598b7` |
| `btn_default_tr.png` | 5×5 | `646d318e57290793` |
| `btn_default_br.png` | 5×5 | `cd0e2986efa7a432` |
| `btn_default_bl.png` | 5×5 | `99ac343e00769298` |
| `btn_disabled_top.png` | 85×5 | `f5bd337f6435d7d9` |
| `btn_disabled_center.png` | 85×10 | `dcc756a163eb1ba8` |
| `btn_disabled_bottom.png` | 85×5 | `4b6a6d3b8a0cd5c7` |
| `btn_disabled_right.png` | 5×10 | `779b1922b7816c5b` |
| `btn_disabled_left.png` | 5×10 | `2b00eaaf85c8aef6` |
| `btn_disabled_tl.png` | 5×5 | `73bbf67f7be68d94` |
| `btn_disabled_bl.png` | 5×5 | `ca2d4f1c85530370` |
| `btn_disabled_tr.png` | 5×5 | `43b90eca80411e6d` |
| `btn_disabled_br.png` | 5×5 | `98d0e5fed08945e3` |
| `btn_hover_center.png` | 85×10 | `6a9bd4fa9623975f` |
| `btn_hover_bottom.png` | 85×5 | `cf992ee87a410696` |
| `btn_hover_top.png` | 85×5 | `a56f534e79aec32e` |
| `btn_hover_right.png` | 5×10 | `bc77b6f4c6a0bb0c` |
| `btn_hover_left.png` | 5×10 | `45e49a5240c83286` |
| `btn_hover_tl.png` | 5×5 | `57c014e5f7ff54f8` |
| `btn_hover_tr.png` | 5×5 | `640da87ed018e495` |
| `btn_hover_br.png` | 5×5 | `22ccac3553d503fc` |
| `btn_hover_bl.png` | 5×5 | `bbb5c9518db94ddc` |
| `btn_pressed_center.png` | 85×10 | `b49d514d214a63a8` |
| `btn_pressed_bottom.png` | 85×5 | `b5e15dc2c1b7bc6b` |
| `btn_pressed_top.png` | 85×5 | `0ebc5d8ca0d01e20` |
| `btn_pressed_right.png` | 5×10 | `fdaac36ed173c23b` |
| `btn_pressed_left.png` | 5×10 | `b986e6c0fcdf03ae` |
| `btn_pressed_bl.png` | 5×5 | `bb50b62ba1d802df` |
| `btn_pressed_br.png` | 5×5 | `3ed4f3ca12869b2e` |
| `btn_pressed_tl.png` | 5×5 | `1c20cd04b032cc8a` |
| `btn_pressed_tr.png` | 5×5 | `4533f9e3187382c8` |
| `tab_top.png` | 44×8 | `0a1760cde6e16d7d` |
| `tab_bottom.png` | 44×8 | `e4919212bb31d5a5` |
| `tab_tl.png` | 8×8 | `a20187bc33d8ce0e` |
| `tab_tr.png` | 8×8 | `0d8cb06089f2bb1b` |
| `tab_bl.png` | 8×8 | `62b5d9d43fdff5e3` |
| `tab_br.png` | 8×8 | `275214b33454d193` |
| `tab_left.png` | 8×2 | `6672f06d6258b621` |
| `tab_right.png` | 8×2 | `b26bae07c69ee8b5` |
| `tab_mid.png` | 44×2 | `55466555afefd535` |
| `check_on.png` | 13×13 | `33199436b27d7603` |
| `check_off.png` | 13×13 | `65d4797ac2dd0f51` |
| `radio_on.png` | 13×13 | `b3ef62951eede2a6` |
| `radio_off.png` | 13×13 | `fb18bbc7f8c46afd` |
| `combo_arrow.png` | 12×12 | `959cf6d187a3577d` |

Источник истины — `themes/default/icons.json`; при расхождении верна она, эту таблицу поправить.
