// SPDX-License-Identifier: MIT
// probe-surface: чистые проверки без WinAPI (их проверяет tests.exe) — путь --out и
// заголовок и пиксели копии DtCapture. Загрузчик дополнительно сверяет реальный путь
// родительского каталога (GetFinalPathNameByHandleW) и создаёт файл только CREATE_NEW.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "core/hash.h"
#include "probe/snapshot.h"

namespace dt {
namespace surf {

const size_t kMaxPathChars = 260;  // MAX_PATH, с нулём

enum OutPath : uint8_t {
  kPathOk = 0,
  kPathEmpty,
  kPathTooLong,      // длина ≥ MAX_PATH
  kPathNotAbsolute,  // не «X:\…» (относительный, UNC, \\?\, \\.\)
  kPathBadChar,      // управляющие, «/», «*?"<>|»
  kPathStream,       // «:» после буквы диска (ADS)
  kPathComponent,    // пустой компонент, «.», «..», имя на точку или пробел
  kPathDevice,       // имя устройства Windows
  kPathSuffix,       // не «<имя>.png»
  kPathUnderLoader,  // каталог загрузчика или его подкаталог
};

inline wchar_t ascii_lower(wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c; }

// Равенство без учёта регистра только для ASCII (остальное — точно).
inline bool ascii_ieq(const wchar_t* a, const wchar_t* b, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
  }
  return true;
}

// Имя устройства (CON, PRN, AUX, NUL, COM1–9, LPT1–9) — часть компонента до первой точки.
inline bool is_device_name(const wchar_t* s, size_t len) {
  size_t n = 0;
  while (n < len && s[n] != L'.') ++n;
  while (n > 0 && s[n - 1] == L' ') --n;
  if (n == 3) {
    return ascii_ieq(s, L"con", 3) || ascii_ieq(s, L"prn", 3) || ascii_ieq(s, L"aux", 3) ||
           ascii_ieq(s, L"nul", 3);
  }
  if (n == 4 && (ascii_ieq(s, L"com", 3) || ascii_ieq(s, L"lpt", 3))) return s[3] >= L'1' && s[3] <= L'9';
  return false;
}

// path — аргумент --out; dir — каталог загрузчика «X:\…\» с завершающим «\».
inline OutPath check_out_path(const wchar_t* path, const wchar_t* dir) {
  if (path == nullptr || path[0] == 0) return kPathEmpty;
  size_t n = 0;
  while (path[n] != 0) {
    if (++n >= kMaxPathChars) return kPathTooLong;
  }
  const bool letter = (path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z');
  if (n < 3 || !letter || path[1] != L':' || path[2] != L'\\') return kPathNotAbsolute;
  for (size_t i = 0; i < n; ++i) {
    const wchar_t c = path[i];
    if (c < 0x20 || c == L'/' || c == L'*' || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
      return kPathBadChar;
    }
    if (c == L':' && i != 1) return kPathStream;
  }
  // Компоненты после «X:\».
  size_t start = 3;
  for (;;) {
    size_t end = start;
    while (end < n && path[end] != L'\\') ++end;
    const size_t len = end - start;
    const wchar_t* s = path + start;
    if (len == 0 || s[len - 1] == L'.' || s[len - 1] == L' ') return kPathComponent;  // в т.ч. «.» и «..»
    if (is_device_name(s, len)) return kPathDevice;
    if (end == n) {
      if (len < 5 || !ascii_ieq(s + len - 4, L".png", 4)) return kPathSuffix;
      break;
    }
    start = end + 1;
  }
  if (dir != nullptr) {
    size_t dl = 0;
    while (dir[dl] != 0) ++dl;
    if (dl != 0 && n >= dl && ascii_ieq(path, dir, dl)) return kPathUnderLoader;
  }
  return kPathOk;
}

enum CapCheck : uint8_t {
  kCapOk = 0,
  kCapHeader,  // magic, версия, размер, Machine
  kCapHash,    // в заголовке другой хеш
  kCapSize,    // w или h = 0, w*h > kCapPixels
  kCapTorn,    // хеш копии не совпал (рваная или чужая копия)
};

// Заголовок готовой копии (state уже 3). Пиксели не читаются.
inline CapCheck check_capture_header(const snap::Capture& c, uint64_t want, uint16_t machine) {
  if (c.magic != snap::kCapMagic || c.version != snap::kCapVersion || c.size != sizeof(snap::Capture) ||
      c.machine != machine) {
    return kCapHeader;
  }
  if (c.hash != want) return kCapHash;
  if (c.w == 0 || c.h == 0 || static_cast<uint64_t>(c.w) * c.h > snap::kCapPixels) return kCapSize;
  return kCapOk;
}

// Хеш копии (строки по 4w без хвоста, 0 → 1, как ключ ext) равен want.
inline CapCheck check_capture_pixels(const uint32_t* px, uint32_t w, uint32_t h, uint64_t want) {
  if (px == nullptr || w == 0 || h == 0 || static_cast<uint64_t>(w) * h > snap::kCapPixels) return kCapSize;
  uint64_t hv = 0;
  if (!hash_argb32(px, w, h, w * 4, &hv)) return kCapSize;
  return (hv != 0 ? hv : 1) == want ? kCapOk : kCapTorn;
}

}  // namespace surf
}  // namespace dt
