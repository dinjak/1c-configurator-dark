// SPDX-License-Identifier: MIT
// Логика темы M4a: квантование, слот текста, выбор исходного цвета текста, контекст по
// вызывающему, путь палитры.
#include <string.h>
#include <wchar.h>

#include "core/theme_logic.h"
#include "tests/test.h"

using namespace dt;
using namespace dt::theme;

namespace {
TextSlots g_ts;
}  // namespace

TEST(theme_rgb8) {
  uint32_t c = 0;
  CHECK(rgb8(1.0, 1.0, 1.0, &c));
  CHECK_EQ(c, 0xFFFFFFu);
  CHECK(rgb8(0.0, 0.5, 32.0 / 255.0, &c));
  CHECK_EQ(c, 0x008020u);
  // k/255 возвращается в k: выставленный темой цвет совпадает с прочитанным из cairo.
  for (uint32_t k = 0; k < 256; ++k) {
    CHECK(rgb8(k / 255.0, k / 255.0, k / 255.0, &c));
    CHECK_EQ(c, (k << 16) | (k << 8) | k);
  }
  c = 0x123456;
  const uint64_t nan_bits = 0x7FF8000000000000ull;  // тихий NaN
  double nan = 0.0;
  memcpy(&nan, &nan_bits, sizeof(nan));
  CHECK(!rgb8(nan, 0.0, 0.0, &c));
  CHECK(!rgb8(0.0, -0.01, 0.0, &c));
  CHECK(!rgb8(0.0, 0.0, 1.01, &c));
  CHECK_EQ(c, 0x123456u);
}

TEST(theme_text_slots) {
  g_ts.reset();
  uint32_t o = 0, m = 0;
  const uint32_t tid = 0x1004;
  const uintptr_t cr = 0x5000;
  // Попадание.
  g_ts.put(tid, cr, 0xFFFFFF, 0x202028);
  CHECK(g_ts.find(tid, cr, &o, &m));
  CHECK_EQ(o, 0xFFFFFFu);
  CHECK_EQ(m, 0x202028u);
  // Тот же tid и cr — обновление на месте.
  g_ts.put(tid, cr, 0x000000, 0x000000);
  CHECK(g_ts.find(tid, cr, &o, &m));
  CHECK_EQ(o, 0u);
  CHECK_EQ(m, 0u);
  // Чужой tid в том же слоте.
  const uint32_t other = tid + (TextSlots::kSlots << 2);
  CHECK_EQ(TextSlots::slot_of(other), TextSlots::slot_of(tid));
  CHECK(!g_ts.find(other, cr, &o, &m));
  // Чужой cr.
  CHECK(!g_ts.find(tid, cr + 0x100, &o, &m));
  // tid 0 не пишется и не находится.
  g_ts.put(0, cr, 1, 2);
  CHECK(!g_ts.find(0, cr, &o, &m));
  // Вытеснение: пятая запись того же слота вытесняет самую старую.
  g_ts.reset();
  for (uint32_t i = 0; i < TextSlots::kWays + 1; ++i) g_ts.put(tid, cr + i * 0x10, i, 0x100 + i);
  CHECK(!g_ts.find(tid, cr, &o, &m));
  for (uint32_t i = 1; i < TextSlots::kWays + 1; ++i) {
    CHECK(g_ts.find(tid, cr + i * 0x10, &o, &m));
    CHECK_EQ(o, i);
    CHECK_EQ(m, 0x100 + i);
  }
  // Записи двух потоков в одном слоте делят кольцо, но не путаются.
  g_ts.reset();
  g_ts.put(tid, cr, 0x111111, 0x222222);
  g_ts.put(other, cr, 0x333333, 0x444444);
  CHECK(g_ts.find(tid, cr, &o, &m) && o == 0x111111 && m == 0x222222);
  CHECK(g_ts.find(other, cr, &o, &m) && o == 0x333333 && m == 0x444444);
}

TEST(theme_decide_text) {
  g_ts.reset();
  const uint32_t tid = 0x2008;
  const uintptr_t cr = 0x7000;
  // Нет записи — исходный = текущий.
  TextSource s = decide_text(g_ts, tid, cr, 0x000000);
  CHECK(!s.from_slot);
  CHECK_EQ(s.orig, 0u);
  // Заливка #FFFFFF → #202028, затем текст тем же источником: исходный — белый.
  g_ts.put(tid, cr, 0xFFFFFF, 0x202028);
  s = decide_text(g_ts, tid, cr, 0x202028);
  CHECK(s.from_slot);
  CHECK_EQ(s.orig, 0xFFFFFFu);
  // mapped != текущий (источник сменили мимо хука) — исходный = текущий.
  s = decide_text(g_ts, tid, cr, 0x000000);
  CHECK(!s.from_slot);
  CHECK_EQ(s.orig, 0u);
  // Чужой поток и чужой cr — исходный = текущий.
  s = decide_text(g_ts, tid + 4, cr, 0x202028);
  CHECK(!s.from_slot && s.orig == 0x202028);
  s = decide_text(g_ts, tid, cr + 8, 0x202028);
  CHECK(!s.from_slot && s.orig == 0x202028);
  // Канал вне [0, 1] у заливки — запись «нет цвета» не даёт попадания.
  g_ts.put(tid, cr, kNoColor, kNoColor);
  s = decide_text(g_ts, tid, cr, 0x202028);
  CHECK(!s.from_slot && s.orig == 0x202028);
}

TEST(theme_caller_ctx) {
  const uintptr_t base = 0x10000000, size = 0x200000;
  CHECK_EQ(caller_ctx(base, base, size), color::kEditor);
  CHECK_EQ(caller_ctx(base + size - 1, base, size), color::kEditor);
  CHECK_EQ(caller_ctx(base + size, base, size), color::kHelp);
  CHECK_EQ(caller_ctx(base - 1, base, size), color::kHelp);
  CHECK_EQ(caller_ctx(0, base, size), color::kHelp);
  CHECK_EQ(caller_ctx(~static_cast<uintptr_t>(0), base, size), color::kHelp);
  // Модуля нет (size 0) — всё help.
  CHECK_EQ(caller_ctx(base, base, 0), color::kHelp);
  CHECK_EQ(caller_ctx(0, 0, 0), color::kHelp);
}

TEST(theme_palette_path) {
  wchar_t out[64];
  CHECK(palette_path(L"D:\\x\\out\\x64\\cfgdark_theme_x64.dll", out, 64));
  CHECK(wcscmp(out, L"D:\\x\\out\\x64\\themes\\default\\palette.json") == 0);
  // Ровно впритык: каталог 3 + хвост 27 + нуль = 31.
  CHECK(palette_path(L"D:\\t.dll", out, 31));
  CHECK(wcscmp(out, L"D:\\themes\\default\\palette.json") == 0);
  // Усечение: на символ меньше — отказ и пустая строка.
  out[0] = L'x';
  CHECK(!palette_path(L"D:\\t.dll", out, 30));
  CHECK_EQ(out[0], L'\0');
  // Путь без '\' (и '/' не считается разделителем).
  out[0] = L'x';
  CHECK(!palette_path(L"cfgdark_theme_x64.dll", out, 64));
  CHECK_EQ(out[0], L'\0');
  CHECK(!palette_path(L"D:/x/t.dll", out, 64));
  CHECK(!palette_path(L"", out, 64));
  CHECK(!palette_path(L"D:\\t.dll", out, 0));
}

TEST(theme_file_path_icons) {
  wchar_t out[80];
  CHECK(theme_file_path(L"D:\\x\\out\\x64\\cfgdark_theme_x64.dll", "icons.json", out, 80));
  CHECK(wcscmp(out, L"D:\\x\\out\\x64\\themes\\default\\icons.json") == 0);
  // '/' пути из icons.json → '\'.
  CHECK(theme_file_path(L"D:\\x\\t.dll", "icons/save-dark.png", out, 80));
  CHECK(wcscmp(out, L"D:\\x\\themes\\default\\icons\\save-dark.png") == 0);
  // palette_path — тот же путь с "palette.json".
  wchar_t pal[80];
  CHECK(palette_path(L"D:\\x\\t.dll", pal, 80));
  CHECK(theme_file_path(L"D:\\x\\t.dll", "palette.json", out, 80));
  CHECK(wcscmp(out, pal) == 0);
  // Впритык: каталог 3 + "themes\default\" 15 + "icons.json" 10 + нуль = 29.
  CHECK(theme_file_path(L"D:\\t.dll", "icons.json", out, 29));
  out[0] = L'x';
  CHECK(!theme_file_path(L"D:\\t.dll", "icons.json", out, 28));
  CHECK_EQ(out[0], L'\0');
  // Пустой rel, байт вне ASCII, путь модуля без '\'.
  out[0] = L'x';
  CHECK(!theme_file_path(L"D:\\t.dll", "", out, 80));
  CHECK_EQ(out[0], L'\0');
  CHECK(!theme_file_path(L"D:\\t.dll", nullptr, out, 80));
  CHECK(!theme_file_path(L"D:\\t.dll", "icons/\xD0\xB0.png", out, 80));
  CHECK(!theme_file_path(L"t.dll", "icons.json", out, 80));
  CHECK(!theme_file_path(L"D:\\t.dll", "icons.json", out, 0));
}
