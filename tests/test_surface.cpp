// SPDX-License-Identifier: MIT
// probe-surface: чистые проверки загрузчика (loader/surface_check.h) — путь --out и копия DtCapture.
#include <stdlib.h>
#include <string.h>

#include "core/hash.h"
#include "loader/surface_check.h"
#include "tests/test.h"

using namespace dt;

namespace {

const wchar_t kDir[] = L"D:\\tools\\cfgdark\\";

surf::OutPath chk(const wchar_t* p) { return surf::check_out_path(p, kDir); }

}  // namespace

TEST(surface_out_path) {
  CHECK_EQ(chk(L"C:\\tmp\\btn.png"), surf::kPathOk);
  CHECK_EQ(chk(L"c:\\tmp\\Кнопка ОК.PNG"), surf::kPathOk);
  CHECK_EQ(chk(L"D:\\tools\\cfgdark2\\a.png"), surf::kPathOk);  // соседний каталог, не под загрузчиком
  CHECK_EQ(chk(nullptr), surf::kPathEmpty);
  CHECK_EQ(chk(L""), surf::kPathEmpty);
  // Относительные, UNC, \\?\, \\.\, без «\» после диска.
  CHECK_EQ(chk(L"btn.png"), surf::kPathNotAbsolute);
  CHECK_EQ(chk(L"tmp\\btn.png"), surf::kPathNotAbsolute);
  CHECK_EQ(chk(L"\\tmp\\btn.png"), surf::kPathNotAbsolute);
  CHECK_EQ(chk(L"C:btn.png"), surf::kPathNotAbsolute);
  CHECK_EQ(chk(L"\\\\server\\share\\btn.png"), surf::kPathNotAbsolute);
  CHECK_EQ(chk(L"\\\\?\\C:\\tmp\\btn.png"), surf::kPathNotAbsolute);
  CHECK_EQ(chk(L"\\\\.\\C:\\tmp\\btn.png"), surf::kPathNotAbsolute);
  CHECK_EQ(chk(L"1:\\tmp\\btn.png"), surf::kPathNotAbsolute);
  // «..», «.», пустые компоненты, имя на точку или пробел.
  CHECK_EQ(chk(L"C:\\tmp\\..\\btn.png"), surf::kPathComponent);
  CHECK_EQ(chk(L"C:\\tmp\\.\\btn.png"), surf::kPathComponent);
  CHECK_EQ(chk(L"C:\\tmp\\\\btn.png"), surf::kPathComponent);
  CHECK_EQ(chk(L"C:\\tmp.\\btn.png"), surf::kPathComponent);
  CHECK_EQ(chk(L"C:\\tmp \\btn.png"), surf::kPathComponent);
  CHECK_EQ(chk(L"C:\\tmp\\"), surf::kPathComponent);
  // Альтернативный поток и недопустимые символы.
  CHECK_EQ(chk(L"C:\\tmp\\btn.png:x.png"), surf::kPathStream);
  CHECK_EQ(chk(L"C:\\tmp:ads\\btn.png"), surf::kPathStream);
  CHECK_EQ(chk(L"C:\\tmp/btn.png"), surf::kPathBadChar);
  CHECK_EQ(chk(L"C:\\tmp\\b?n.png"), surf::kPathBadChar);
  CHECK_EQ(chk(L"C:\\tmp\\b*n.png"), surf::kPathBadChar);
  CHECK_EQ(chk(L"C:\\tmp\\b\tn.png"), surf::kPathBadChar);
  // Суффикс.
  CHECK_EQ(chk(L"C:\\tmp\\btn.bmp"), surf::kPathSuffix);
  CHECK_EQ(chk(L"C:\\tmp\\btn.png.txt"), surf::kPathSuffix);
  CHECK_EQ(chk(L"C:\\tmp\\.png"), surf::kPathSuffix);
  CHECK_EQ(chk(L"C:\\tmp\\btn"), surf::kPathSuffix);
  // Имена устройств.
  CHECK_EQ(chk(L"C:\\tmp\\nul.png"), surf::kPathDevice);
  CHECK_EQ(chk(L"C:\\tmp\\COM1.png"), surf::kPathDevice);
  CHECK_EQ(chk(L"C:\\con\\btn.png"), surf::kPathDevice);
  CHECK_EQ(chk(L"C:\\tmp\\com0.png"), surf::kPathOk);
  CHECK_EQ(chk(L"C:\\tmp\\console.png"), surf::kPathOk);
  // Каталог загрузчика и подкаталоги — регистр ASCII не важен.
  CHECK_EQ(chk(L"D:\\tools\\cfgdark\\btn.png"), surf::kPathUnderLoader);
  CHECK_EQ(chk(L"d:\\TOOLS\\CfgDark\\themes\\default\\btn.png"), surf::kPathUnderLoader);
  // Длина: MAX_PATH - 1 допустима, MAX_PATH — нет.
  wchar_t lng[300];
  lng[0] = L'C';
  lng[1] = L':';
  lng[2] = L'\\';
  size_t n = 3;
  while (n < 259 - 4) lng[n++] = L'a';
  lng[n++] = L'.';
  lng[n++] = L'p';
  lng[n++] = L'n';
  lng[n++] = L'g';
  lng[n] = 0;
  CHECK_EQ(n, static_cast<size_t>(259));
  CHECK_EQ(chk(lng), surf::kPathOk);
  lng[n - 4] = L'a';
  lng[n] = L'.';
  lng[n + 1] = L'p';
  lng[n + 2] = L'n';
  lng[n + 3] = L'g';
  lng[n + 4] = 0;
  CHECK_EQ(chk(lng), surf::kPathTooLong);
}

TEST(surface_capture_checks) {
  snap::Capture* c = static_cast<snap::Capture*>(calloc(1, sizeof(snap::Capture)));
  CHECK(c != nullptr);
  if (c == nullptr) return;
  const uint16_t machine = 0x8664;
  const uint32_t w = 75, h = 23;
  for (uint32_t i = 0; i < w * h; ++i) c->pixels[i] = 0xFF000000u | (i * 2654435761u >> 8);
  uint64_t hv = 0;
  CHECK(hash_argb32(c->pixels, w, h, w * 4, &hv));
  const uint64_t want = hv != 0 ? hv : 1;
  c->magic = snap::kCapMagic;
  c->version = snap::kCapVersion;
  c->size = sizeof(snap::Capture);
  c->machine = machine;
  c->state = snap::kCapReady;
  c->hash = want;
  c->w = w;
  c->h = h;
  CHECK_EQ(surf::check_capture_header(*c, want, machine), surf::kCapOk);
  CHECK_EQ(surf::check_capture_pixels(c->pixels, w, h, want), surf::kCapOk);
  // Заголовок: magic, версия, размер, Machine.
  c->magic ^= 1;
  CHECK_EQ(surf::check_capture_header(*c, want, machine), surf::kCapHeader);
  c->magic ^= 1;
  c->version = 2;
  CHECK_EQ(surf::check_capture_header(*c, want, machine), surf::kCapHeader);
  c->version = snap::kCapVersion;
  c->size -= 4;
  CHECK_EQ(surf::check_capture_header(*c, want, machine), surf::kCapHeader);
  c->size += 4;
  CHECK_EQ(surf::check_capture_header(*c, want, 0x014c), surf::kCapHeader);
  // Чужой хеш.
  CHECK_EQ(surf::check_capture_header(*c, want ^ 0x10, machine), surf::kCapHash);
  // Размеры: w = 0, h = 0, w*h > kCapPixels (и переполнение 32 бит).
  c->w = 0;
  CHECK_EQ(surf::check_capture_header(*c, want, machine), surf::kCapSize);
  c->w = w;
  c->h = 0;
  CHECK_EQ(surf::check_capture_header(*c, want, machine), surf::kCapSize);
  c->h = snap::kCapPixels / w + 1;
  CHECK_EQ(surf::check_capture_header(*c, want, machine), surf::kCapSize);
  c->w = 0x10000;
  c->h = 0x10000;
  CHECK_EQ(surf::check_capture_header(*c, want, machine), surf::kCapSize);
  c->w = snap::kCapPixels;
  c->h = 1;
  CHECK_EQ(surf::check_capture_header(*c, want, machine), surf::kCapOk);
  c->w = w;
  c->h = h;
  // Рваная копия: один пиксель другой — хеш не совпал.
  c->pixels[w * h / 2] ^= 0x00010000u;
  CHECK_EQ(surf::check_capture_pixels(c->pixels, w, h, want), surf::kCapTorn);
  c->pixels[w * h / 2] ^= 0x00010000u;
  // Чужой хеш при целой копии.
  CHECK_EQ(surf::check_capture_pixels(c->pixels, w, h, want + 1), surf::kCapTorn);
  CHECK_EQ(surf::check_capture_pixels(c->pixels, 0, h, want), surf::kCapSize);
  CHECK_EQ(surf::check_capture_pixels(nullptr, w, h, want), surf::kCapSize);
  free(c);
}
