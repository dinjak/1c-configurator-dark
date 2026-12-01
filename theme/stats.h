// SPDX-License-Identifier: MIT
// Диагностика и счётчики темы (M4a, значки — M7; версия 3 — 64 записи значков, шаг 2 «Кнопок диалогов»): POD-структура, общая для DLL темы и загрузчика.
// Тема пишет её прямо в экспорте DtThemeStats (DATA): DtStart — диагностику старта,
// хуки — счётчики (Interlocked), DtStop — итоги отката. Загрузчик читает её
// ReadProcessMemory по RVA из файла (load при коде ≠ 0, load при успехе, unload после
// DtStop, theme-stats) без удалённого потока. Только типы фиксированной ширины; загрузчик
// и DLL одной битности. Наружу не попадают текст, адреса и пути: только числа и коды.
#pragma once
#include <stdint.h>

namespace dt {
namespace tstat {

const uint32_t kMagic = 0x54484443;  // "CDHT"
const uint32_t kVersion = 3;

enum Hook : uint32_t { kHookSetRgb = 0, kHookSetRgba, kHookGlyphs, kHookStopRgba, kHookPatternSurface, kHooks };
static const char* const kHookNames[kHooks] = {
    "cairo_set_source_rgb",
    "cairo_set_source_rgba",
    "cairo_show_glyphs",
    "cairo_pattern_add_color_stop_rgba",
    "cairo_pattern_create_for_surface",
};

enum HookState : uint8_t { kHookOff = 0, kHookOk, kHookAbsent, kHookFailed };
static const char* const kHookStateNames[4] = {"off", "ok", "absent", "failed"};

// Функции cairo только для чтения и фазы текста; бит — функции нет (DtStart → 3).
enum Getter : uint32_t { kGetSave = 0, kGetRestore, kGetSource, kGetPatternType, kGetRgba, kGetters };
static const char* const kGetterNames[kGetters] = {
    "cairo_save", "cairo_restore", "cairo_get_source", "cairo_pattern_get_type", "cairo_pattern_get_rgba",
};

// Функции cairo для значков (M7); бит — функции нет. Не обязательны для DtStart: без них
// хук значков не ставится (off), этап kIconSurface.
enum IconGetter : uint32_t {
  kIgSurfaceGetType = 0,
  kIgImageGetFormat,
  kIgImageGetWidth,
  kIgImageGetHeight,
  kIgImageGetData,
  kIgImageGetStride,
  kIgImageCreate,
  kIgSurfaceStatus,
  kIgSurfaceFlush,
  kIgSurfaceMarkDirty,
  kIgSurfaceDestroy,
  kIconGetters
};
static const char* const kIconGetterNames[kIconGetters] = {
    "cairo_surface_get_type",       "cairo_image_surface_get_format", "cairo_image_surface_get_width",
    "cairo_image_surface_get_height", "cairo_image_surface_get_data", "cairo_image_surface_get_stride",
    "cairo_image_surface_create",   "cairo_surface_status",           "cairo_surface_flush",
    "cairo_surface_mark_dirty",     "cairo_surface_destroy",
};

// Этап чтения палитры, на котором остановился DtStart (kPalOk — палитра принята).
enum PaletteStage : uint8_t { kPalNone = 0, kPalPath, kPalOpen, kPalSize, kPalRead, kPalParse, kPalInit, kPalOk, kPalStages };
static const char* const kPaletteStageNames[kPalStages] = {"none", "path", "open", "size", "read", "parse", "init", "ok"};

// Имена color::Status по значению (theme.cpp сверяет число значений static_assert).
const uint32_t kPaletteStatuses = 11;
static const char* const kPaletteStatusNames[kPaletteStatuses] = {
    "ok", "json", "schema", "type", "missing", "unknown_key", "color", "ctx", "range", "too_many", "conflict",
};

// Имена color::How по значению.
const uint32_t kHows = 7;
static const char* const kHowNames[kHows] = {"exact_ctx", "exact_any", "near_ctx", "near_any",
                                             "fixed",     "fallback",  "keep"};
// Этап загрузки значков (M7). kIconOk — таблица и поверхности готовы; иначе хук значков off.
enum IconStage : uint8_t {
  kIconNone = 0, kIconPath, kIconOpen, kIconSize, kIconRead, kIconParse, kIconPng, kIconSurface, kIconOk, kIconStages
};
static const char* const kIconStageNames[kIconStages] = {"none", "path",  "open",    "size", "read",
                                                         "parse", "png", "surface", "ok"};

// Имена icons::Status и png::Error по значению (theme.cpp сверяет число значений static_assert).
const uint32_t kIconStatuses = 11;
static const char* const kIconStatusNames[kIconStatuses] = {
    "ok", "json", "schema", "type", "missing", "unknown_key", "hash", "size", "path", "too_many", "duplicate",
};
const uint32_t kPngErrors = 15;
static const char* const kPngErrorNames[kPngErrors] = {
    "ok",       "too_large", "signature", "chunk", "crc",   "header",    "unsupported", "dimensions",
    "order",    "no_memory", "zlib",      "inflate", "adler", "data_size", "filter",
};
const uint32_t kMaxIcons = 64;  // icons::kMaxIcons

const uint32_t kRoles = 2;  // color::kFill, color::kText
static const char* const kRoleNames[kRoles] = {"fill", "text"};

// Поля patch::Stats в том же порядке + размер журнала (как в probe/snapshot.h).
const uint32_t kPatchStats = 11;

enum Counter : uint32_t {
  kSlotHit = 0,     // show_glyphs: исходный цвет взят из слота
  kSlotMiss,        // слота нет или mapped != текущий цвет — исходный = текущий
  kTextNonsolid,    // источник не SOLID — исходная функция без изменений
  kTextRgbaError,   // cairo_pattern_get_rgba вернул ошибку
  kTextBadColor,    // канал NaN или вне [0, 1]
  kTextKept,        // цвет текста по карте совпал с текущим
  kTextSwapped,     // cairo_save → set_source_rgba(текст) → show_glyphs → cairo_restore
  kCallerGrphcs,    // вызовов всех хуков из grphcs.dll (editor)
  kCallerOther,     // из прочих модулей (help)
  // M7, хук cairo_pattern_create_for_surface (вызывающий не grphcs.dll — без счётчика:
  // calls минус сумма шести первых значений ниже).
  kIconOwnSurface,  // поверхность — наша (паттерн по нашему значку)
  kIconNotImage,    // NULL или тип не IMAGE
  kIconNotArgb32,   // формат не ARGB32
  kIconSizeMiss,    // (w, h) нет в таблице
  kIconNoData,      // get_data == NULL или stride < 4w
  kIconHashed,      // хеш посчитан
  kIconMiss,        // хеш посчитан, в таблице нет
  kIconMutated,     // DtStop: хеш нашей поверхности не равен хешу из DtStart
  kCounters
};
static const char* const kCounterNames[kCounters] = {
    "slot_hit", "slot_miss", "text_nonsolid", "text_rgba_error", "text_bad_color",
    "text_kept", "text_swapped", "caller_grphcs", "caller_other",
    "icon_own_surface", "icon_not_image", "icon_not_argb32", "icon_size_miss", "icon_no_data",
    "icon_hashed", "icon_miss", "icon_mutated",
};

// Счётчики хука. Каждый 16-й вызов — замер QPC: self_ticks — накладные хука (до и после
// исходной функции, включая cairo_save/set/restore фазы текста), orig_ticks — исходная.
struct HookCounters {
  uint32_t calls;
  uint32_t swapped;
  uint32_t samples;
  uint32_t reserved;
  uint64_t self_ticks;
  uint64_t orig_ticks;
};
static_assert(sizeof(HookCounters) == 32, "tstat: HookCounters layout");

struct ThemeStats {
  uint32_t magic;
  uint32_t version;
  uint32_t size;     // sizeof(ThemeStats)
  uint16_t machine;  // IMAGE_FILE_MACHINE_*
  uint8_t active;    // хуки активны (DtStart вернул 0, DtStop ещё не вызван)
  uint8_t grphcs;    // grphcs.dll найден в DtStart (иначе весь контекст — help)

  uint32_t start_code;  // код последнего DtStart (без «уже активна»)
  uint32_t start_ms;    // длительность DtStart, мс
  uint64_t start_tick;  // GetTickCount64 в начале DtStart (загрузчик считает uptime)
  uint64_t qpc_freq;

  uint8_t palette_stage;   // PaletteStage
  uint8_t palette_status;  // color::Status
  uint8_t json_error;      // dt::json::Error
  uint8_t reserved0;
  uint32_t palette_win32;  // GetLastError этапа файла (0 — нет)
  uint32_t json_offset;
  uint32_t palette_bytes;
  char where[96];  // color::Diag::where, ASCII с нулём

  uint8_t hook_state[kHooks];  // HookState
  uint8_t hook_patch[kHooks];  // patch::Status последней попытки
  uint32_t getters_missing;    // биты Getter
  uint32_t patch[kPatchStats];

  HookCounters hooks[kHooks];
  uint32_t counters[kCounters];
  // color::How по ролям — только на замеренных вызовах (каждый 16-й), resolve без кэша.
  uint32_t how_sampled[kRoles][kHows];

  // Значки (M7). Ошибка не мешает теме: хук значков off, DtStart 0.
  uint8_t icon_stage;         // IconStage, на котором остановилась загрузка
  uint8_t icon_status;        // icons::Status (разбор icons.json; kErrSize — PNG не w×h)
  uint8_t icon_json_error;    // dt::json::Error
  uint8_t icon_png_error;     // png::Error
  uint8_t icon_index;         // запись icons.json с ошибкой, 0xFF — не запись
  uint8_t icons_loaded;       // поверхностей создано (0 — хук off)
  uint16_t reserved1;
  uint32_t icon_win32;        // GetLastError этапа файла (icons.json или PNG), 0 — нет
  uint32_t icon_json_offset;
  uint32_t icon_getters_missing;  // биты IconGetter
  uint32_t icon_hits[kMaxIcons];  // подмен по записям таблицы
};

}  // namespace tstat
}  // namespace dt
