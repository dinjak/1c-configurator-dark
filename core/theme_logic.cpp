// SPDX-License-Identifier: MIT
#include "core/theme_logic.h"

namespace dt {
namespace theme {
namespace {

// Как unit_to_8 в core/color.cpp: значение уже проверено на [0, 1].
uint32_t unit8(double v) {
  if (v <= 0.0) return 0;
  if (v >= 1.0) return 255;
  return static_cast<uint32_t>(v * 255.0 + 0.5);
}

bool in_unit(double v) { return v >= 0.0 && v <= 1.0; }  // NaN — ложь

}  // namespace

bool rgb8(double r, double g, double b, uint32_t* out) {
  if (!in_unit(r) || !in_unit(g) || !in_unit(b)) return false;
  *out = (unit8(r) << 16) | (unit8(g) << 8) | unit8(b);
  return true;
}

void TextSlots::reset() {
  for (uint32_t i = 0; i < kSlots; ++i) {
    for (uint32_t w = 0; w < kWays; ++w) {
      Rec& r = s_[i].rec[w];
      r.tid = 0;
      r.cr = 0;
      r.orig = kNoColor;
      r.mapped = kNoColor;
    }
    s_[i].next = 0;
  }
}

void TextSlots::put(uint32_t tid, uintptr_t cr, uint32_t orig, uint32_t mapped) {
  if (tid == 0) return;
  Slot& s = s_[slot_of(tid)];
  for (uint32_t w = 0; w < kWays; ++w) {
    Rec& r = s.rec[w];
    if (r.tid == tid && r.cr == cr) {
      // Сначала «нет цвета»: читатель между записями не примет полупару за попадание.
      r.mapped = kNoColor;
      r.orig = orig;
      r.mapped = mapped;
      return;
    }
  }
  uint32_t w = s.next & (kWays - 1);
  s.next = (w + 1) & (kWays - 1);
  Rec& r = s.rec[w];
  r.tid = 0;  // запись недействительна, пока не заполнена
  r.cr = cr;
  r.orig = orig;
  r.mapped = mapped;
  r.tid = tid;
}

bool TextSlots::find(uint32_t tid, uintptr_t cr, uint32_t* orig, uint32_t* mapped) const {
  if (tid == 0) return false;
  const Slot& s = s_[slot_of(tid)];
  for (uint32_t w = 0; w < kWays; ++w) {
    const Rec& r = s.rec[w];
    if (r.tid != tid || r.cr != cr) continue;
    *orig = r.orig;
    *mapped = r.mapped;
    return true;
  }
  return false;
}

TextSource decide_text(const TextSlots& slots, uint32_t tid, uintptr_t cr, uint32_t cur) {
  TextSource t;
  t.orig = cur;
  t.from_slot = false;
  uint32_t orig = kNoColor, mapped = kNoColor;
  if (slots.find(tid, cr, &orig, &mapped) && mapped == cur && orig != kNoColor) {
    t.orig = orig;
    t.from_slot = true;
  }
  return t;
}

color::Ctx caller_ctx(uintptr_t ret, uintptr_t base, uintptr_t size) {
  // Без переполнения: ret - base считается только при ret ≥ base.
  return (size != 0 && ret >= base && ret - base < size) ? color::kEditor : color::kHelp;
}

bool theme_file_path(const wchar_t* module_path, const char* rel, wchar_t* out, size_t cap) {
  static const wchar_t kDir[] = L"themes\\default\\";
  if (cap == 0) return false;
  out[0] = 0;
  if (rel == nullptr || rel[0] == 0) return false;
  size_t dir = 0;  // длина каталога с завершающим '\'
  bool found = false;
  for (size_t i = 0; module_path[i]; ++i) {
    if (module_path[i] == L'\\') {
      dir = i + 1;
      found = true;
    }
  }
  if (!found) return false;
  const size_t mid = sizeof(kDir) / sizeof(kDir[0]) - 1;
  size_t tail = 0;
  for (; rel[tail]; ++tail) {
    if (static_cast<unsigned char>(rel[tail]) >= 0x80) return false;
  }
  if (dir + mid + tail + 1 > cap) return false;
  for (size_t i = 0; i < dir; ++i) out[i] = module_path[i];
  for (size_t i = 0; i < mid; ++i) out[dir + i] = kDir[i];
  for (size_t i = 0; i < tail; ++i) out[dir + mid + i] = rel[i] == '/' ? L'\\' : static_cast<wchar_t>(rel[i]);
  out[dir + mid + tail] = 0;
  return true;
}

bool palette_path(const wchar_t* module_path, wchar_t* out, size_t cap) {
  return theme_file_path(module_path, "palette.json", out, cap);
}

}  // namespace theme
}  // namespace dt
