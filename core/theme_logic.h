// SPDX-License-Identifier: MIT
// Логика решений темы (M4a) без WinAPI: квантование канала cairo, слот текста потока
// (TextSlots), выбор исходного цвета текста (decide_text), контекст по вызывающему
// (caller_ctx), путь палитры (palette_path) и файла темы (theme_file_path, M7). Тестируется
// вне 1С.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "core/color.h"

namespace dt {
namespace theme {

// Не равен ни одному 24-битному цвету: «цвета нет» в слоте текста.
const uint32_t kNoColor = 0xFFFFFFFFu;

// Каналы cairo 0..1 → 0x00RRGGBB с тем же округлением, что color::Engine::map_unit.
// Ложь — NaN или канал вне [0, 1] (*out не меняется).
bool rgb8(double r, double g, double b, uint32_t* out);

// Слот текста: 64 слота по хешу tid, в каждом кольцо из 4 записей {tid, cr, orig, mapped}.
// set_source_rgb/rgba пишет исходный и выставленный цвет заливки, show_glyphs ищет запись
// своего потока и cr. Без блокировок: при коллизии или гонке — неверный цвет одного
// прогона, не порча памяти.
class TextSlots {
 public:
  static const uint32_t kSlots = 64;
  static const uint32_t kWays = 4;

  void reset();
  // Запись того же tid и cr обновляется на месте, иначе вытесняется самая старая.
  void put(uint32_t tid, uintptr_t cr, uint32_t orig, uint32_t mapped);
  // Истина — есть запись этого tid и cr.
  bool find(uint32_t tid, uintptr_t cr, uint32_t* orig, uint32_t* mapped) const;

  static uint32_t slot_of(uint32_t tid) { return (tid >> 2) & (kSlots - 1); }

 private:
  struct Rec {
    volatile uint32_t tid;  // 0 — пусто (tid потока Windows не бывает 0)
    volatile uint32_t orig;
    volatile uint32_t mapped;
    volatile uintptr_t cr;
  };
  struct Slot {
    Rec rec[kWays];
    volatile uint32_t next;
  };
  Slot s_[kSlots];
};

struct TextSource {
  uint32_t orig;   // исходный цвет для карты текста
  bool from_slot;  // взят из слота (запись того же tid и cr, mapped == cur)
};

// Исходный цвет текста: из слота, если там запись того же tid и cr и её mapped равен
// текущему цвету источника cur; иначе — сам cur.
TextSource decide_text(const TextSlots& slots, uint32_t tid, uintptr_t cr, uint32_t cur);

// Контекст M4a по адресу возврата: [base, base + size) — editor (grphcs.dll), иначе help.
// size == 0 — модуля нет, всё help.
color::Ctx caller_ctx(uintptr_t ret, uintptr_t base, uintptr_t size);

// <каталог module_path>\themes\default\palette.json в out (cap символов с нулём).
// Ложь — в module_path нет '\' или результат не влезает; тогда out[0] = 0 (cap > 0).
bool palette_path(const wchar_t* module_path, wchar_t* out, size_t cap);

// <каталог module_path>\themes\default\<rel> (M7: icons.json, icons/<имя>.png). rel — ASCII,
// уже проверенный (icons::valid_png_path или литерал); '/' заменяется на '\'. Ложь — как у
// palette_path, а также пустой rel или байт вне ASCII.
bool theme_file_path(const wchar_t* module_path, const char* rel, wchar_t* out, size_t cap);

}  // namespace theme
}  // namespace dt
