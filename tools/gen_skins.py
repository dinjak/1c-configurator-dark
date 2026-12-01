# SPDX-License-Identifier: MIT
"""Генератор тёмных шкур диалогов («Кнопки диалогов», шаг 2) по рецепту дизайнера.

Рецепт (цвета, формулы, маски, раскладка) — docs/skins.md. Пиксели 1С не читаются и не
нужны: шкуры рисуются заново, сопоставление с хешами 1С — в themes/default/icons.json.
Только стандартная библиотека (zlib), без сети и шелла.

PNG: 8 бит RGBA, прямая (не умноженная) альфа — как ждёт core/png::rgba_to_argb32_premul.
Имена — как в themes/default/icons/: btn_<состояние>_<роль>.png, tab_*.png, check_*.png,
radio_*.png, combo_arrow.png. save-dark.png генератор не трогает.

Запуск: python -I tools/gen_skins.py --out <каталог> [--preview <лист.png>]
"""
import argparse
import math
import os
import struct
import sys
import zlib


# ---------------------------------------------------------------- PNG ---------------
def png_bytes(w, h, px):
    """px[y][x] = (r, g, b, a), прямая альфа. Фильтр 0, zlib уровня 9, один IDAT."""
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        for x in range(w):
            raw.extend(px[y][x])

    def chunk(t, d):
        c = struct.pack('>I', len(d)) + t + d
        return c + struct.pack('>I', zlib.crc32(t + d) & 0xFFFFFFFF)

    data = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0))
    data += chunk(b'IDAT', zlib.compress(bytes(raw), 9)) + chunk(b'IEND', b'')
    return data


def png_write(path, w, h, px):
    data = png_bytes(w, h, px)
    with open(path, 'wb') as f:
        f.write(data)
    return len(data)


# fnv1a64-argb32-v1 (core/hash.cpp hash_argb32): строки premultiplied ARGB32, байты B G R A.
def hash_argb32(w, h, px):
    v = 0xcbf29ce484222325
    for y in range(h):
        for x in range(w):
            r, g, b, a = px[y][x]
            pr, pg, pb = ((c * a + 127) // 255 for c in (r, g, b))  # как rgba_to_argb32_premul
            for byte in (pb, pg, pr, a):
                v = ((v ^ byte) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return 1 if v == 0 else v


# ---------------------------------------------------------------- цвета -------------
def rgb(s):
    s = s.lstrip('#')
    return (int(s[0:2], 16), int(s[2:4], 16), int(s[4:6], 16))


def rhu(x):  # round_half_up
    return int(math.floor(x + 0.5))


def lighten(c, k=0.14):
    return tuple(rhu(v + (255 - v) * k) for v in c)


def darken75(c):
    return tuple(rhu(v * 0.75) for v in c)


def face(y, g0, g1, span_top, span):
    t = min(max((y - span_top) / span, 0.0), 1.0)
    return tuple(rhu(a + (b - a) * t) for a, b in zip(g0, g1))


# ---------------------------------------------------------------- кнопка ------------
# Кнопка 9-slice: углы 5×5, верх/низ 85×5, бока 5×10, центр 85×10; полная высота 20.
BTN = {
    #            B          G0         G1         H
    'normal':   ('#7E7E96', '#54546A', '#44445A', 'light'),
    'default':  ('#5470B0', '#54546A', '#44445A', '#3A5A8C'),
    'hover':    ('#9A9AB8', '#5F5F78', '#4E4E66', 'light'),
    'pressed':  ('#6A6E96', '#34343F', '#3E3E4E', 'dark75'),
    'disabled': ('#55556A', '#45454F', '#3F3F4A', 'same'),
}
BTN_ROLES = ('tl', 'top', 'tr', 'left', 'center', 'right', 'bl', 'bottom', 'br')

CORNER5_TL_ALPHA = [
    [0, 0, 128, 235, 255],
    [0, 160, 255, 255, 255],
    [128, 255, 255, 255, 255],
    [235, 255, 255, 255, 255],
    [255, 255, 255, 255, 255],
]
CORNER5_TL_CLASS = ['BBBBB', 'BBHHH', 'BHFFF', 'BHFFF', 'BHFFF']        # y 0..4
CORNER5_BL_CLASS = ['BHFFF', 'BHFFF', 'BHFFF', 'BBFFF', 'BBBBB']        # y 15..19


class Button:
    def __init__(self, state):
        b, g0, g1, hmode = BTN[state]
        self.B, self.G0, self.G1, self.hmode = rgb(b), rgb(g0), rgb(g1), hmode

    def F(self, y):
        return face(y, self.G0, self.G1, 2, 16)

    def H(self, y):
        f = self.F(max(y, 2))
        if self.hmode == 'light':
            return lighten(f)
        if self.hmode == 'dark75':
            return darken75(f)
        if self.hmode == 'same':
            return f
        return rgb(self.hmode)

    def cls(self, c, y):
        return {'B': self.B, 'H': self.H(y), 'F': self.F(y)}[c]


def solid(c, a=255):
    return (c[0], c[1], c[2], a) if a else (0, 0, 0, 0)


def mirror_h(px):
    return [list(reversed(r)) for r in px]


def corner(classes, alpha, y0, colorer):
    n = len(classes)
    px = []
    for r in range(n):
        y = y0 + r
        row = []
        for x in range(n):
            a = alpha[r][x]
            c = 'B' if a < 255 else classes[r][x]  # alpha < 255 — всегда B
            row.append(solid(colorer(c, y), a))
        px.append(row)
    return px


def button_parts(state):
    bt = Button(state)
    p = {}
    p['center'] = [[solid(bt.F(5 + r))] * 85 for r in range(10)]
    p['top'] = [[solid(bt.B)] * 85, [solid(bt.H(1))] * 85] + [[solid(bt.F(y))] * 85 for y in (2, 3, 4)]
    p['bottom'] = [[solid(bt.F(15 + r))] * 85 for r in range(4)] + [[solid(bt.B)] * 85]
    left = []
    for r in range(10):
        y = 5 + r
        left.append([solid(bt.B), solid(bt.H(y))] + [solid(bt.F(y))] * 3)
    p['left'] = left
    p['right'] = mirror_h(left)
    tl = corner(CORNER5_TL_CLASS, CORNER5_TL_ALPHA, 0, bt.cls)
    bl = corner(CORNER5_BL_CLASS, [list(r) for r in reversed(CORNER5_TL_ALPHA)], 15, bt.cls)
    p['tl'], p['tr'], p['bl'], p['br'] = tl, mirror_h(tl), bl, mirror_h(bl)
    return p


# ---------------------------------------------------------------- вкладка -----------
HTAB = 18  # замер: вкладка 8 + 2 + 8 (куски 44×2 и 8×2 подтверждены заглушками)
TAB_B, TAB_G0, TAB_G1 = rgb('#6A6A80'), rgb('#50506A'), rgb('#44445A')
TAB_TL_ALPHA = [
    [0, 0, 0, 117, 204, 250, 255, 255],
    [0, 36, 204, 255, 255, 255, 255, 255],
    [0, 204, 255, 255, 255, 255, 255, 255],
    [117, 255, 255, 255, 255, 255, 255, 255],
    [204, 255, 255, 255, 255, 255, 255, 255],
    [250, 255, 255, 255, 255, 255, 255, 255],
    [255, 255, 255, 255, 255, 255, 255, 255],
    [255, 255, 255, 255, 255, 255, 255, 255],
]
TAB_TL_CLASS = ['BBBBBBBB', 'BBBBHHHH', 'BBHHFFFF', 'BBHFFFFF'] + ['BHFFFFFF'] * 4
TAB_BL_CLASS = ['BHFFFFFF'] * 7 + ['BBBBBBBB']


def tab_F(y):
    return face(y, TAB_G0, TAB_G1, 2, HTAB - 4)


def tab_H(y):
    return lighten(tab_F(max(y, 2)))


def tab_cls(c, y):
    return {'B': TAB_B, 'H': tab_H(y), 'F': tab_F(y)}[c]


def tab_parts():
    p = {}
    p['tab_top'] = [[solid(TAB_B)] * 44, [solid(tab_H(1))] * 44] + [[solid(tab_F(y))] * 44 for y in range(2, 8)]
    p['tab_bottom'] = [[solid(tab_F(10 + r))] * 44 for r in range(7)] + [[solid(TAB_B)] * 44]
    p['tab_mid'] = [[solid(tab_F(8 + r))] * 44 for r in range(2)]
    tab_left = [[solid(TAB_B), solid(tab_H(8 + r))] + [solid(tab_F(8 + r))] * 6 for r in range(2)]
    p['tab_left'], p['tab_right'] = tab_left, mirror_h(tab_left)
    tl = corner(TAB_TL_CLASS, TAB_TL_ALPHA, 0, tab_cls)
    bl = corner(TAB_BL_CLASS, [[255] * 8 for _ in range(8)], 10, tab_cls)
    p['tab_tl'], p['tab_tr'], p['tab_bl'], p['tab_br'] = tl, mirror_h(tl), bl, mirror_h(bl)
    return p


# ---------------------------------------------------------------- флажок, радио, стрелка
def grid(rows, legend):
    return [[legend[ch] for ch in row.split()] for row in rows]


def check_parts():
    G = rgb('#8A8A9A')
    leg = {'c': solid(G, 96), 'B': solid(G), 'F': solid(rgb('#2C2C38')), 'K': solid(rgb('#E6E4D6'))}
    rows = ['c ' + 'B ' * 11 + 'c'] + ['B ' + 'F ' * 11 + 'B'] * 11 + ['c ' + 'B ' * 11 + 'c']
    off = grid(rows, leg)
    on = [list(r) for r in off]
    ticks = {3: [10], 4: [9, 10], 5: [8, 9], 6: [3, 7, 8], 7: [3, 4, 6, 7], 8: [4, 5, 6], 9: [5]}
    for y, xs in ticks.items():
        for x in xs:
            on[y][x] = leg['K']
    return {'check_off': off, 'check_on': on}


RADIO_OFF = [
    '. . . . e d c d e . . . .',
    '. . f b B M M M B b f . .',
    '. f a M F F F F F M a f .',
    '. b M F F F F F F F M b .',
    'e B F F F F F F F F F B e',
    'd M F F F F F F F F F M d',
    'c M F F F F F F F F F M c',
    'd M F F F F F F F F F M d',
    'e B F F F F F F F F F B e',
    '. b M F F F F F F F M b .',
    '. f a M F F F F F M a f .',
    '. . f b B M M M B b f . .',
    '. . . . e d c d e . . . .',
]


def radio_parts():
    G = rgb('#8A8A9A')
    leg = {'.': (0, 0, 0, 0), 'F': solid(rgb('#2C2C38')), 'M': solid(rgb('#5B5B69')), 'B': solid(G),
           'a': solid(G, 214), 'b': solid(G, 171), 'c': solid(G, 128), 'd': solid(G, 107), 'e': solid(G, 46),
           'f': solid(G, 26), 'K': solid(rgb('#E6E4D6')), 'k': solid(rgb('#898887'))}
    off = grid(RADIO_OFF, leg)
    assert len(off) == 13 and all(len(r) == 13 for r in off)
    on = [list(r) for r in off]
    dot = {4: {5: 'k', 6: 'K', 7: 'k'}, 5: {4: 'k', 5: 'K', 6: 'K', 7: 'K', 8: 'k'},
           6: {4: 'K', 5: 'K', 6: 'K', 7: 'K', 8: 'K'}}
    dot[7] = dot[5]
    dot[8] = dot[4]
    for y, xs in dot.items():
        for x, ch in xs.items():
            on[y][x] = leg[ch]
    return {'radio_off': off, 'radio_on': on}


def arrow_parts():
    px = [[(0, 0, 0, 0)] * 12 for _ in range(12)]
    c = solid(rgb('#BABAC6'))
    for y, (x0, x1) in {4: (2, 9), 5: (3, 8), 6: (4, 7), 7: (5, 6)}.items():
        for x in range(x0, x1 + 1):
            px[y][x] = c
    return {'combo_arrow': px}


# ---------------------------------------------------------------- лист --------------
BG = rgb('#3C3C4A')


def blit(canvas, px, ox, oy):
    for y, row in enumerate(px):
        for x, (r, g, b, a) in enumerate(row):
            br, bg, bb = canvas[oy + y][ox + x]
            canvas[oy + y][ox + x] = tuple(rhu((s * a + d * (255 - a)) / 255) for s, d in ((r, br), (g, bg), (b, bb)))


def crop_w(px, w):
    return [row[:w] for row in px]


def nine(p, w, ch_top, ch_mid, ch_bot):
    tl, top, tr, left, center, right, bl, bottom, br = (p[n] for n in BTN_ROLES)
    mid = w - 2 * len(tl[0])
    out = []
    for i in range(ch_top):
        out.append(tl[i] + crop_w(top, mid)[i] + tr[i])
    for i in range(ch_mid):
        out.append(left[i] + crop_w(center, mid)[i] + right[i])
    for i in range(ch_bot):
        out.append(bl[i] + crop_w(bottom, mid)[i] + br[i])
    return out


def preview(buttons, tab, small, path, scale=4):
    """Лист для глаза: 5 кнопок, вкладка 60×18, флажки, радио, стрелка на фоне диалога, ×scale."""
    W, H = 230, 138
    canvas = [[BG] * W for _ in range(H)]
    y = 6
    for st in ('normal', 'default', 'hover', 'pressed', 'disabled'):
        blit(canvas, nine(buttons[st], 85, 5, 10, 5), 6, y)
        y += 26
    t = tab
    w = 60
    tab_px = [t['tab_tl'][i] + crop_w(t['tab_top'], w - 16)[i] + t['tab_tr'][i] for i in range(8)]
    tab_px += [t['tab_left'][i] + crop_w(t['tab_mid'], w - 16)[i] + t['tab_right'][i] for i in range(2)]
    tab_px += [t['tab_bl'][i] + crop_w(t['tab_bottom'], w - 16)[i] + t['tab_br'][i] for i in range(8)]
    blit(canvas, tab_px, 110, 6)
    x = 110
    for n in ('check_off', 'check_on', 'radio_off', 'radio_on', 'combo_arrow'):
        blit(canvas, small[n], x, 32)
        x += 20
    img = [[px for px in row for _ in range(scale)] for row in canvas for _ in range(scale)]
    png_write(path, W * scale, H * scale, [[c + (255,) for c in row] for row in img])


# ---------------------------------------------------------------- main --------------
def build():
    """→ (files: имя без .png → px, buttons, tab, small)."""
    files = {}
    buttons = {}
    for st in BTN:
        buttons[st] = button_parts(st)
        for role in BTN_ROLES:
            # Центр «по умолчанию» в 1С общий с обычной кнопкой (заглушки 2026-12-01): своего
            # файла и записи нет. Рецепт даёт тот же центр — G0/G1 у состояний совпадают.
            if st == 'default' and role == 'center':
                assert buttons[st][role] == buttons['normal'][role]
                continue
            files['btn_%s_%s' % (st, role)] = buttons[st][role]
    tab = tab_parts()
    files.update(tab)
    small = {}
    small.update(check_parts())
    small.update(radio_parts())
    small.update(arrow_parts())
    files.update(small)
    return files, buttons, tab, small


def main(argv=None):
    ap = argparse.ArgumentParser(description='Тёмные шкуры диалогов по рецепту docs/skins.md')
    ap.add_argument('--out', required=True, help='каталог для PNG (создаётся при необходимости)')
    ap.add_argument('--preview', metavar='PNG', help='записать лист предпросмотра ×4')
    args = ap.parse_args(argv)
    try:
        sys.stdout.reconfigure(encoding='utf-8')
    except AttributeError:
        pass  # поток подменён (не TextIOWrapper) — печать как есть

    files, buttons, tab, small = build()
    try:
        os.makedirs(args.out, exist_ok=True)
        print('%-22s  %-6s  %-16s  %s' % ('file', 'w×h', 'own_hash', 'bytes'))
        total = 0
        for name in sorted(files):
            px = files[name]
            h, w = len(px), len(px[0])
            assert all(len(r) == w for r in px), name
            n = png_write(os.path.join(args.out, name + '.png'), w, h, px)
            total += w * h
            print('%-22s  %-6s  %016x  %d' % (name + '.png', '%dx%d' % (w, h), hash_argb32(w, h, px), n))
        print('# файлов %d, сумма площадей %d px' % (len(files), total))
        if args.preview:
            d = os.path.dirname(os.path.abspath(args.preview))
            os.makedirs(d, exist_ok=True)
            preview(buttons, tab, small, args.preview)
            print('# лист:', args.preview)
    except OSError as e:
        print('gen_skins: %s' % e, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
