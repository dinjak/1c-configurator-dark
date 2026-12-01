// SPDX-License-Identifier: MIT
// Значки M7 (шаг 2 «Кнопок диалогов» — пределы 1…256, 64 записи, сумма площадей): разбор icons.json, проверка пути PNG, файлы темы и их копии рядом с DLL,
// декодирование save-dark.png нашим декодером (core/png); все PNG таблицы — размер, копия, хеш ≠ хешам 1С.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/hash.h"
#include "core/icons.h"
#include "core/png.h"
#include "tests/test.h"

using namespace dt;
using namespace dt::icons;

namespace {

Table g_t;

bool parse_str(const char* text, Diag* d) { return parse(text, strlen(text), &g_t, d); }

bool path_ok(const char* s) { return valid_png_path(s, strlen(s)); }

// icons.json из n записей с хешами 1…n; размер записи i — sides[i] (последний — для остальных).
// 65 записей × ~70 байт — буфер с запасом.
char g_big[8192];
const char* many(unsigned n, const uint32_t (*sides)[2], unsigned nsides) {
  size_t k = static_cast<size_t>(snprintf(g_big, sizeof(g_big), "{\"schema\":1,\"hash\":\"fnv1a64-argb32-v1\",\"icons\":["));
  for (unsigned i = 0; i < n; ++i) {
    const uint32_t* wh = sides[i < nsides ? i : nsides - 1];
    k += static_cast<size_t>(snprintf(g_big + k, sizeof(g_big) - k,
                                      "%s{\"hash\":\"%016x\",\"w\":%u,\"h\":%u,\"png\":\"icons/a.png\"}",
                                      i ? "," : "", i + 1, wh[0], wh[1]));
  }
  snprintf(g_big + k, sizeof(g_big) - k, "]}");
  return g_big;
}

// Ошибка разбора: статус, номер записи и пустая таблица.
void expect_error(const char* text, Status st, uint8_t index) {
  Diag d;
  g_t.count = 99;
  bool ok = parse_str(text, &d);
  CHECK(!ok);
  CHECK_EQ(d.status, st);
  CHECK_EQ(d.index, index);
  CHECK_EQ(g_t.count, 0u);
  if (ok || d.status != st || d.index != index) printf("  text: %s\n", text);
}

// Карта дизайнера (передача 2026-12-01): y0 сверху, x0 слева.
const char* const kSaveDark[16] = {
    "................", ".OOOOOOOOOOO....", ".OBBSSSSSSSBO...", ".OBBSSSSKKSBBO..",
    ".OBBSSSSKKSBBBO.", ".OBBSSSSSSSBBBO.", ".OBBBBBBBBBBBBO.", ".OBBBBBBBBBBBBO.",
    ".OBLLLLLLLLLLBO.", ".OBLTTTTTTTTLBO.", ".OBLLLLLLLLLLBO.", ".OBLTTTTTTTTLBO.",
    ".OBLLLLLLLLLLBO.", ".OBBBBBBBBBBBBO.", ".OOOOOOOOOOOOOO.", "................",
};

// RGBA (прямая альфа) символа карты; 0 — неизвестный символ.
bool legend(char c, uint8_t out[4]) {
  uint32_t rgb = 0, a = 255;
  switch (c) {
    case '.': rgb = 0x000000; a = 0; break;
    case 'O': rgb = 0xB9C8E6; break;
    case 'B': rgb = 0x7F95C0; break;
    case 'S': rgb = 0xC9CED8; break;
    case 'K': rgb = 0x2A3350; break;
    case 'L': rgb = 0xE6E4D6; break;
    case 'T': rgb = 0x8A8A9A; break;
    default: return false;
  }
  out[0] = static_cast<uint8_t>(rgb >> 16);
  out[1] = static_cast<uint8_t>(rgb >> 8);
  out[2] = static_cast<uint8_t>(rgb);
  out[3] = static_cast<uint8_t>(a);
  return true;
}

}  // namespace

TEST(icons_parse_minimal) {
  Diag d;
  const char* text =
      "{\"schema\":1,\"hash\":\"fnv1a64-argb32-v1\",\"icons\":["
      "{\"hash\":\"BED9bf6a6507560a\",\"w\":16,\"h\":16,\"png\":\"icons/save-dark.png\"},"
      "{\"hash\":\"0000000000000001\",\"w\":8,\"h\":48,\"png\":\"icons/a_b.C-1.png\"}]}";
  CHECK(parse_str(text, &d));
  CHECK_EQ(d.status, kOk);
  CHECK_EQ(d.index, 0xFF);
  CHECK_EQ(g_t.count, 2u);
  CHECK_EQ(g_t.e[0].hash, 0xbed9bf6a6507560aull);
  CHECK_EQ(g_t.e[0].w, 16u);
  CHECK_EQ(g_t.e[0].h, 16u);
  CHECK(strcmp(g_t.e[0].png, "icons/save-dark.png") == 0);
  CHECK_EQ(g_t.e[1].hash, 1ull);
  CHECK_EQ(g_t.e[1].w, 8u);
  CHECK_EQ(g_t.e[1].h, 48u);
  CHECK(strcmp(g_t.e[1].png, "icons/a_b.C-1.png") == 0);
  // Шаг 2 «Кнопок диалогов»: стороны 1…256 (шкуры 5×5, 85×10 и т. п.).
  CHECK(parse_str(
      "{\"schema\":1,\"hash\":\"fnv1a64-argb32-v1\",\"icons\":["
      "{\"hash\":\"0000000000000002\",\"w\":1,\"h\":1,\"png\":\"icons/a.png\"},"
      "{\"hash\":\"0000000000000003\",\"w\":256,\"h\":256,\"png\":\"icons/b.png\"},"
      "{\"hash\":\"0000000000000004\",\"w\":85,\"h\":5,\"png\":\"icons/c.png\"}]}",
      &d));
  CHECK_EQ(g_t.count, 3u);
  CHECK_EQ(g_t.e[0].w, 1u);
  CHECK_EQ(g_t.e[0].h, 1u);
  CHECK_EQ(g_t.e[1].w, 256u);
  CHECK_EQ(g_t.e[1].h, 256u);
  CHECK_EQ(g_t.e[2].w, 85u);
  CHECK_EQ(g_t.e[2].h, 5u);
  // Пустой список — допустим (хук значков просто не ставится).
  CHECK(parse_str("{\"schema\":1,\"hash\":\"fnv1a64-argb32-v1\",\"icons\":[]}", &d));
  CHECK_EQ(g_t.count, 0u);
  // Diag необязателен.
  CHECK(!parse("{", 1, &g_t, nullptr));
}

TEST(icons_parse_errors) {
  const char* head = "{\"schema\":1,\"hash\":\"fnv1a64-argb32-v1\",\"icons\":[";
  char buf[1024];
  struct Case {
    const char* entries;
    Status st;
    uint8_t index;
  };
  const Case cases[] = {
      {"1", kErrType, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":16,\"h\":16}", kErrMissing, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":16,\"h\":16,\"png\":\"icons/a.png\",\"x\":1}", kErrUnknownKey, 0},
      {"{\"hash\":\"bed9bf6a6507560\",\"w\":16,\"h\":16,\"png\":\"icons/a.png\"}", kErrHash, 0},
      {"{\"hash\":\"bed9bf6a6507560g\",\"w\":16,\"h\":16,\"png\":\"icons/a.png\"}", kErrHash, 0},
      {"{\"hash\":1,\"w\":16,\"h\":16,\"png\":\"icons/a.png\"}", kErrHash, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":0,\"h\":16,\"png\":\"icons/a.png\"}", kErrSize, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":16,\"h\":0,\"png\":\"icons/a.png\"}", kErrSize, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":-1,\"h\":16,\"png\":\"icons/a.png\"}", kErrSize, 0},
      // Площадь > kMaxArea (65536) при сторонах ≤ 256 недостижима: отказ по стороне 257.
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":257,\"h\":256,\"png\":\"icons/a.png\"}", kErrSize, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":256,\"h\":257,\"png\":\"icons/a.png\"}", kErrSize, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":16.5,\"h\":16,\"png\":\"icons/a.png\"}", kErrSize, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":\"16\",\"h\":16,\"png\":\"icons/a.png\"}", kErrSize, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":16,\"h\":16,\"png\":\"icons/../a.png\"}", kErrPath, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":16,\"h\":16,\"png\":1}", kErrPath, 0},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":16,\"h\":16,\"png\":\"icons/a.png\"},"
       "{\"hash\":\"BED9BF6A6507560A\",\"w\":16,\"h\":16,\"png\":\"icons/b.png\"}",
       kErrDuplicate, 1},
      {"{\"hash\":\"bed9bf6a6507560a\",\"w\":16,\"h\":16,\"png\":\"icons/a.png\"},"
       "{\"hash\":\"bed9bf6a6507560b\",\"w\":16,\"h\":16,\"png\":\"C:/a.png\"}",
       kErrPath, 1},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    snprintf(buf, sizeof(buf), "%s%s]}", head, cases[i].entries);
    expect_error(buf, cases[i].st, cases[i].index);
  }
  // 64 записи — можно, 65 — больше kMaxIcons.
  static const uint32_t k16[1][2] = {{16, 16}};
  Diag dm;
  CHECK(parse_str(many(kMaxIcons, k16, 1), &dm));
  CHECK_EQ(g_t.count, kMaxIcons);
  expect_error(many(kMaxIcons + 1, k16, 1), kErrTooMany, 0xFF);

  // Сумма площадей: 4 × 256×256 = kMaxTotalArea — можно; ещё 1×1 — отказ на записи 4.
  static const uint32_t kFull[5][2] = {{256, 256}, {256, 256}, {256, 256}, {256, 256}, {1, 1}};
  CHECK(parse_str(many(4, kFull, 5), &dm));
  CHECK_EQ(g_t.count, 4u);
  expect_error(many(5, kFull, 5), kErrTooMany, 4);
  // 3 × 256×256 + 255×256 = 261888: ещё 256 px (1×256) — ровно kMaxTotalArea, можно;
  // ещё 258 px (3×86) — отказ на записи 4; сторона 257 проверяется раньше суммы.
  static const uint32_t kMid[5][2] = {{256, 256}, {256, 256}, {256, 256}, {255, 256}, {1, 257}};
  expect_error(many(5, kMid, 5), kErrSize, 4);
  static const uint32_t kMid2[5][2] = {{256, 256}, {256, 256}, {256, 256}, {255, 256}, {3, 86}};
  expect_error(many(5, kMid2, 5), kErrTooMany, 4);
  static const uint32_t kMid3[5][2] = {{256, 256}, {256, 256}, {256, 256}, {255, 256}, {1, 256}};
  CHECK(parse_str(many(5, kMid3, 5), &dm));
  CHECK_EQ(g_t.count, 5u);

  // Корень и обёртка.
  expect_error("[]", kErrSchema, 0xFF);
  expect_error("{\"schema\":2,\"hash\":\"fnv1a64-argb32-v1\",\"icons\":[]}", kErrSchema, 0xFF);
  expect_error("{\"schema\":1,\"hash\":\"fnv1a64-argb32-v2\",\"icons\":[]}", kErrSchema, 0xFF);
  expect_error("{\"schema\":1,\"hash\":\"FNV1A64-ARGB32-V1\",\"icons\":[]}", kErrSchema, 0xFF);
  expect_error("{\"schema\":1,\"icons\":[]}", kErrMissing, 0xFF);
  expect_error("{\"schema\":1,\"hash\":\"fnv1a64-argb32-v1\",\"icons\":[],\"x\":0}", kErrUnknownKey, 0xFF);
  expect_error("{\"schema\":1,\"hash\":\"fnv1a64-argb32-v1\",\"icons\":{}}", kErrType, 0xFF);

  // Не JSON: код и смещение json.
  Diag d;
  CHECK(!parse_str("{\"schema\":1,}", &d));
  CHECK_EQ(d.status, kErrJson);
  CHECK(d.json_error != 0);
  CHECK_EQ(d.index, 0xFF);
  // Больше kMaxFile — отказ до разбора.
  char* big = static_cast<char*>(malloc(kMaxFile + 1));
  memset(big, ' ', kMaxFile + 1);
  CHECK(!parse(big, kMaxFile + 1, &g_t, &d));
  CHECK_EQ(d.status, kErrJson);
  free(big);
}

TEST(icons_png_path) {
  CHECK(path_ok("icons/save-dark.png"));
  CHECK(path_ok("icons/a.png"));
  CHECK(path_ok("icons/A_b-9.x.png"));
  CHECK(path_ok("icons/com.png"));      // не COM1–9
  CHECK(path_ok("icons/console.png"));  // CON только целиком до точки
  CHECK(path_ok("icons/com0.png"));
  CHECK(!path_ok(""));
  CHECK(!path_ok("icons/.png"));
  CHECK(!path_ok("icons/png"));
  CHECK(!path_ok("icons/a.PNG"));
  CHECK(!path_ok("icons/a.png.txt"));
  CHECK(!path_ok("icons/../a.png"));
  CHECK(!path_ok("icons/a..png"));
  CHECK(!path_ok("icons/.hidden.png"));
  CHECK(!path_ok("icons/sub/a.png"));
  CHECK(!path_ok("icons\\a.png"));
  CHECK(!path_ok("icons/a\\b.png"));
  CHECK(!path_ok("icons/C:a.png"));
  CHECK(!path_ok("C:/icons/a.png"));
  CHECK(!path_ok("/icons/a.png"));
  CHECK(!path_ok("ICONS/a.png"));
  CHECK(!path_ok("icons/a b.png"));
  CHECK(!path_ok("icons/\xD0\xB0.png"));
  CHECK(!path_ok("icons/CON.png"));
  CHECK(!path_ok("icons/nul.png"));
  CHECK(!path_ok("icons/Aux.x.png"));
  CHECK(!path_ok("icons/prn.png"));
  CHECK(!path_ok("icons/COM1.png"));
  CHECK(!path_ok("icons/lpt9.png"));
  // Нуль внутри строки JSON: длина по count, а не по strlen.
  CHECK(!valid_png_path("icons/a\0b.png", 13));
  // Длина: kMaxPath - 1 символов — можно, kMaxPath — нельзя.
  char p[kMaxPath + 1];
  memset(p, 'a', sizeof(p));
  memcpy(p, "icons/", 6);
  memcpy(p + kMaxPath - 1 - 4, ".png", 4);
  CHECK(valid_png_path(p, kMaxPath - 1));
  memset(p, 'a', sizeof(p));
  memcpy(p, "icons/", 6);
  memcpy(p + kMaxPath - 4, ".png", 4);
  CHECK(!valid_png_path(p, kMaxPath));
  CHECK(!valid_png_path(nullptr, 0));
}

TEST(icons_repo_json) {
  char* text = nullptr;
  size_t len = 0;
  CHECK(t::read_file("themes/default/icons.json", &text, &len));
  if (text == nullptr) return;
  CHECK(len <= kMaxFile);
  Diag d;
  bool ok = parse(text, len, &g_t, &d);
  if (!ok) printf("  icons.json: %s, entry %u\n", status_name(d.status), static_cast<unsigned>(d.index));
  CHECK(ok);
  free(text);
  // «Сохранить» (активная кнопка), подтверждено заглушкой на M7 (measurements.md): 16×16, ARGB32, grphcs.dll.
  // Плюс 58 шкур диалогов (кнопки 5 состояний, вкладки, флажки, радио, стрелка списка) — сопоставлены заглушками.
  CHECK_EQ(g_t.count, 59u);
  CHECK_EQ(g_t.e[0].hash, 0xb11298152df3d16cull);
  CHECK_EQ(g_t.e[0].w, 16u);
  CHECK_EQ(g_t.e[0].h, 16u);
  CHECK(strcmp(g_t.e[0].png, "icons/save-dark.png") == 0);
}

TEST(icons_save_dark_png) {
  char* data = nullptr;
  size_t len = 0;
  CHECK(t::read_file("themes/default/icons/save-dark.png", &data, &len));
  if (data == nullptr) return;
  CHECK(len <= kMaxPngFile);
  png::Image img;
  png::Error e = png::decode(reinterpret_cast<const uint8_t*>(data), len, &img);
  free(data);
  CHECK_EQ(e, png::kOk);
  if (e != png::kOk) return;
  CHECK_EQ(img.w, 16u);
  CHECK_EQ(img.h, 16u);
  bool same = img.w == 16 && img.h == 16;
  for (uint32_t y = 0; same && y < 16; ++y) {
    for (uint32_t x = 0; x < 16; ++x) {
      uint8_t want[4];
      CHECK(legend(kSaveDark[y][x], want));
      if (memcmp(img.rgba + (y * 16 + x) * 4, want, 4) != 0) {
        printf("  save-dark.png: pixel (%u, %u) differs\n", x, y);
        same = false;
        break;
      }
    }
  }
  CHECK(same);
  // ARGB32 с умноженной альфой: непрозрачные пиксели — как есть, прозрачные — 0.
  uint32_t argb[256];
  png::rgba_to_argb32_premul(img.rgba, 16, 16, argb);
  CHECK_EQ(argb[0], 0u);
  CHECK_EQ(argb[1 * 16 + 1], 0xFFB9C8E6u);
  CHECK_EQ(argb[3 * 16 + 8], 0xFF2A3350u);
  CHECK_EQ(argb[9 * 16 + 4], 0xFF8A8A9Au);
  // Тёмный значок не совпадает по хешу с исходным: своя поверхность не подменяется повторно.
  uint64_t hv = 0;
  CHECK(hash_argb32(argb, 16, 16, 64, &hv));
  CHECK(hv != 0xb11298152df3d16cull);
  png::release(&img);
}

TEST(icons_copy_beside_dll) {
  // build.cmd кладёт копии рядом с DLL темы: их и читает DtStart.
#if defined(_WIN64)
  const char* const rel[2] = {"out/x64/themes/default/icons.json", "out/x64/themes/default/icons/save-dark.png"};
#else
  const char* const rel[2] = {"out/x86/themes/default/icons.json", "out/x86/themes/default/icons/save-dark.png"};
#endif
  const char* const src_rel[2] = {"themes/default/icons.json", "themes/default/icons/save-dark.png"};
  for (int i = 0; i < 2; ++i) {
    char* copy = nullptr;
    char* src = nullptr;
    size_t clen = 0, slen = 0;
    CHECK(t::read_file(rel[i], &copy, &clen));
    CHECK(t::read_file(src_rel[i], &src, &slen));
    if (copy != nullptr && src != nullptr) {
      CHECK_EQ(clen, slen);
      CHECK(clen == slen && memcmp(copy, src, clen) == 0);
    }
    free(copy);
    free(src);
  }
}

// Все записи icons.json («Сохранить» и шкуры шага 2): PNG есть, ≤ kMaxPngFile, декодируется core/png,
// размер = w×h записи, копия рядом с DLL совпадает побайтно, хеш нашей поверхности не равен ни одному
// хешу таблицы (иначе своя поверхность подменилась бы повторно).
TEST(icons_repo_png_all) {
  char* text = nullptr;
  size_t len = 0;
  CHECK(t::read_file("themes/default/icons.json", &text, &len));
  if (text == nullptr) return;
  Diag d;
  bool ok = parse(text, len, &g_t, &d);
  free(text);
  CHECK(ok);
  if (!ok) return;
  CHECK(g_t.count > 0u);
#if defined(_WIN64)
  const char* const out_dir = "out/x64/themes/default/";
#else
  const char* const out_dir = "out/x86/themes/default/";
#endif
  for (uint32_t i = 0; i < g_t.count; ++i) {
    const Entry& e = g_t.e[i];
    char rel[128], copy_rel[128];
    snprintf(rel, sizeof(rel), "themes/default/%s", e.png);
    snprintf(copy_rel, sizeof(copy_rel), "%s%s", out_dir, e.png);
    bool good = false;

    char* data = nullptr;
    size_t dlen = 0;
    bool have = t::read_file(rel, &data, &dlen);
    CHECK(have);
    if (have) {
      bool fits = dlen <= kMaxPngFile;
      CHECK(fits);
      // Копия рядом с DLL (build.cmd): побайтно как в themes/default.
      char* copy = nullptr;
      size_t clen = 0;
      bool have_copy = t::read_file(copy_rel, &copy, &clen);
      CHECK(have_copy);
      bool same = have_copy && clen == dlen && memcmp(copy, data, dlen) == 0;
      CHECK(same);
      free(copy);

      png::Image img = {};
      png::Error pe = png::decode(reinterpret_cast<const uint8_t*>(data), dlen, &img);
      CHECK_EQ(pe, png::kOk);
      if (pe == png::kOk) {
        CHECK_EQ(img.w, e.w);
        CHECK_EQ(img.h, e.h);
        bool sized = img.w == e.w && img.h == e.h;
        uint32_t* argb = static_cast<uint32_t*>(malloc(static_cast<size_t>(img.w) * img.h * 4));
        CHECK(argb != nullptr);
        if (argb != nullptr) {
          png::rgba_to_argb32_premul(img.rgba, img.w, img.h, argb);
          uint64_t hv = 0;
          bool hashed = hash_argb32(argb, img.w, img.h, img.w * 4, &hv);
          CHECK(hashed);
          if (hv == 0) hv = 1;  // как в хуке темы
          bool clash = false;
          for (uint32_t j = 0; j < g_t.count; ++j) clash = clash || hv == g_t.e[j].hash;
          CHECK(!clash);
          good = fits && same && sized && hashed && !clash;
          free(argb);
        }
        png::release(&img);
      }
    }
    free(data);
    if (!good) printf("  icons.json entry %u: %s\n", static_cast<unsigned>(i), e.png);
  }
}

TEST(icons_status_names) {
  CHECK(strcmp(status_name(kOk), "ok") == 0);
  CHECK(strcmp(status_name(kErrDuplicate), "duplicate") == 0);
  CHECK(strcmp(status_name(kStatuses), "unknown") == 0);
}
