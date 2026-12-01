// SPDX-License-Identifier: MIT
// Снимок probe (M3b): POD-структура, общая для DLL probe и загрузчика. DtDump под
// g_lock копирует живые таблицы в экспорт DtSnapshot (DATA); загрузчик читает его
// ReadProcessMemory по RVA из файла и печатает JSON. Только типы фиксированной
// ширины; загрузчик и DLL одной битности, поэтому раскладка совпадает. В снимок не
// попадают текст, индексы глифов и их хеши, пиксели, адреса и пути (только basename).
// v3: поверхности вне 8…48 — хеш (ext) или только размер (sizes). Пиксели одной
// поверхности по хешу — только в отдельном экспорте DtCapture (Capture ниже), по запросу
// DtCaptureArm загрузчика (probe-surface), для справки.
#pragma once
#include <stdint.h>

namespace dt {
namespace snap {

const uint32_t kMagic = 0x53504443;  // "CDPS"
const uint32_t kVersion = 3;

const uint32_t kSurfaces = 2048;
const uint32_t kColors = 512;
const uint32_t kAlpha = 256;
const uint32_t kFills = 1024;
const uint32_t kNames = 64;
const uint32_t kNameLen = 64;
const uint32_t kBuckets = 4096;  // кольцо
const uint32_t kBucketMs = 250;
const uint32_t kExt = 512;     // поверхности вне 8…48 с хешем
const uint32_t kSizes = 256;   // размеры без хеша (не ARGB32 или больше kExtHashMaxPx)
const uint32_t kExtHashMaxPx = 65536;  // w*h, до которого поверхность вне 8…48 хешируется
const uint32_t kTimelineFields = 4;  // new_ptr, new_hash, pattern_calls, glyph_runs
// Ключ таблицы размеров: w | h << 16 | fmt << 32 | (страница + 1) << 40. Никогда не 0.
inline uint64_t size_key(uint16_t w, uint16_t h, uint8_t fmt, uint16_t page) {
  return static_cast<uint64_t>(w) | (static_cast<uint64_t>(h) << 16) | (static_cast<uint64_t>(fmt) << 32) |
         (static_cast<uint64_t>(static_cast<uint32_t>(page) + 1) << 40);
}
inline void size_unpack(uint64_t key, uint16_t* w, uint16_t* h, uint8_t* fmt, uint16_t* page) {
  *w = static_cast<uint16_t>(key);
  *h = static_cast<uint16_t>(key >> 16);
  *fmt = static_cast<uint8_t>(key >> 32);
  *page = static_cast<uint16_t>(((key >> 40) & 0xFFFFFFu) - 1);
}

// Слово шкалы: (номер корзины + 1) << kTlCountBits | счётчик; 0 — пусто.
const uint32_t kTlCountBits = 40;
const uint32_t kTlTagBits = 24;

// Ложь — ячейка пуста. Счётчик насыщается до 32 бит.
inline bool tl_unpack(uint64_t w, uint32_t* bucket, uint32_t* count) {
  const uint64_t tag = w >> kTlCountBits;
  const uint64_t c = w & ((1ull << kTlCountBits) - 1);
  *bucket = tag == 0 ? 0 : static_cast<uint32_t>(tag - 1);
  *count = c > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(c);
  return tag != 0;
}
const uint32_t kDupBins = 15 * 15 * 8;
const uint32_t kDtBins = 16;
const uint32_t kFrameBins = 257;  // 256 по 250 мкс + переполнение
const uint32_t kFrameBinUs = 250;
const uint32_t kPauseBins = 24;
const uint32_t kBurstGapMs = 4;

// Вызывающий: индекс в names или особые значения.
const uint8_t kCallerOther = 253;     // таблица имён полна
const uint8_t kCallerUnloaded = 254;  // по адресу нет модуля (выгружен или не образ)
const uint8_t kCallerUnknown = 255;   // таблица страниц вызывающих полна

enum Hook : uint32_t {
  kHookPattern = 0,
  kHookGlyphs,
  kHookRgba,
  kHookSetRgb,
  kHookPatRgb,
  kHookPatRgba,
  kHookStopRgb,
  kHookStopRgba,
  kHooks
};
static const char* const kHookNames[kHooks] = {
    "cairo_pattern_create_for_surface",
    "cairo_show_glyphs",
    "cairo_set_source_rgba",
    "cairo_set_source_rgb",
    "cairo_pattern_create_rgb",
    "cairo_pattern_create_rgba",
    "cairo_pattern_add_color_stop_rgb",
    "cairo_pattern_add_color_stop_rgba",
};

// Вид записи в таблице заливок (fills).
enum FillKind : uint8_t {
  kFillSetRgb = 0,
  kFillPatRgb,
  kFillPatRgba,
  kFillStopRgb,
  kFillStopRgba,
  kFillSetRgba,  // любая альфа
  kFillKinds
};
static const char* const kFillKindNames[kFillKinds] = {
    "set_source_rgb", "pattern_create_rgb", "pattern_create_rgba",
    "color_stop_rgb", "color_stop_rgba",    "set_source_rgba",
};

enum HookState : uint8_t { kHookOff = 0, kHookOk, kHookAbsent, kHookFailed };
static const char* const kHookStateNames[4] = {"off", "ok", "absent", "failed"};

// Имена patch::Status по значению (probe.cpp сверяет число значений static_assert).
const uint32_t kPatchStatusCount = 12;
static const char* const kPatchStatusNames[kPatchStatusCount] = {
    "ok", "bad_image", "not_found", "forwarder", "already", "too_many_hooks",
    "journal_full", "no_stub_space", "rva", "protect", "race", "modules",
};

// Поля patch::Stats в том же порядке + размер журнала.
const uint32_t kPatchStats = 11;
static const char* const kPatchStatNames[kPatchStats] = {
    "eat_patched", "iat_patched", "iat_delay_patched", "iat_restored", "eat_restored", "second_pass",
    "mismatched",  "module_gone", "journal_full",      "regions",      "journal",
};

// Функции cairo только на чтение (GetProcAddress в DtStart); бит — функции нет.
enum Getter : uint32_t {
  kGetSurfaceType = 0,
  kGetFormat,
  kGetWidth,
  kGetHeight,
  kGetStride,
  kGetData,
  kGetTarget,
  kGetSource,
  kGetPatternType,
  kGetRgba,
  kGetters
};
static const char* const kGetterNames[kGetters] = {
    "cairo_surface_get_type",      "cairo_image_surface_get_format", "cairo_image_surface_get_width",
    "cairo_image_surface_get_height", "cairo_image_surface_get_stride", "cairo_image_surface_get_data",
    "cairo_get_target",            "cairo_get_source",               "cairo_pattern_get_type",
    "cairo_pattern_get_rgba",
};

// Части сбора, включённые при наличии нужных функций.
enum Feature : uint32_t { kFeatSurfHash = 1, kFeatTextColor = 2, kFeatDup = 4 };

// Счётчики. [0, kEpochCounters) — эпоха (DtDump обнуляет), дальше — постоянные.
enum Counter : uint32_t {
  kPatternCalls = 0,
  kSurfNull,
  kSurfNotImage,
  kSurfNotArgb32,
  kSurfSize,
  kSurfNoData,
  kSurfStride,
  kSurfHashed,
  kNewPtr,
  kNewHash,
  kGlyphCalls,
  kGlyphEmpty,
  kGlyphs,
  kSourceNonsolid,
  kColorInexact,
  kColorError,
  kRgbaCalls,
  kRgbaAlphaLt1,
  kRgbaAlphaZero,
  kDupRuns,
  kDupPairs,
  kDupFar,
  kDupTorn,
  kSetRgbCalls,
  kPatRgbCalls,
  kPatRgbaCalls,
  kStopRgbCalls,
  kStopRgbaCalls,
  kFillInexact,
  kStopOffset0,  // порядок — как probe::OffsetClass
  kStopOffset1,
  kStopOffsetMid,
  kStopOffsetBad,
  kTimelineLate,  // запись в корзину, уже выданную дампом
  // v3: поверхности вне 8…48; surf_size_out = ext_hashed + ext_big
  kExtHashed,
  kExtBig,      // не хешировалась: больше kExtHashMaxPx, нет data, stride или пустая
  kExtNewHash,
  kCapCopied,   // DtCapture: пиксели скопированы
  kCapTooBig,   // DtCapture: w*h > kCapPixels
  kEpochCounters,
  // переполнения (не сбрасываются)
  kSurfFull = kEpochCounters,
  kPtrFull,
  kColorsFull,
  kAlphaFull,
  kPagesFull,
  kTimelineOverflow,
  kFrameSlotBusy,
  kNamesFull,  // заполняет DtDump: страниц, отнесённых к "other"
  kFillsFull,
  kTimelineLost,  // вытеснена корзина, ещё не выданная дампом
  kExtFull,
  kSizesFull,
  kOverflowEnd,
  // раскладка глифа (не сбрасывается)
  kLayoutRuns = kOverflowEnd,
  kS24Plausible,
  kS24Implausible,
  kS20Plausible,
  kS20Implausible,
  kDecisive24,
  kDecisive20,
  kCounters
};
static const char* const kCounterNames[kCounters] = {
    "pattern_calls", "surf_null", "surf_not_image", "surf_not_argb32", "surf_size_out", "surf_no_data",
    "surf_bad_stride", "surf_hashed", "new_ptr", "new_hash", "glyph_calls", "glyph_empty", "glyphs",
    "source_nonsolid", "color_inexact", "color_error", "rgba_calls", "rgba_alpha_lt1", "rgba_alpha_zero",
    "dup_runs", "dup_pairs", "dup_far", "dup_torn",
    "set_rgb_calls", "pat_rgb_calls", "pat_rgba_calls", "stop_rgb_calls", "stop_rgba_calls", "fill_inexact",
    "stop_offset0", "stop_offset1", "stop_offset_mid", "stop_offset_bad", "timeline_late",
    "ext_hashed", "ext_big", "ext_new_hash", "cap_copied", "cap_too_big",
    "surf_full", "ptr_full", "colors_full", "alpha_full", "pages_full", "timeline_overflow", "frame_slot_busy",
    "names_full", "fills_full", "timeline_lost", "ext_full", "sizes_full",
    "runs", "s24_plausible", "s24_implausible", "s20_plausible", "s20_implausible", "decisive24", "decisive20",
};

enum SelfCheckState : uint8_t { kSelfPending = 0, kSelfPassed, kSelfFailed };
static const char* const kSelfCheckNames[3] = {"pending", "passed", "failed"};

struct SnapSurface {
  uint64_t hash;  // fnv1a64-argb32-v1
  uint32_t first_ms;
  uint32_t hits;  // за эпоху
  uint8_t w;
  uint8_t h;
  uint8_t fmt;
  uint8_t caller;
  uint32_t reserved;
};

struct SnapColor {
  uint32_t rgba;  // 0xRRGGBBAA
  uint32_t runs;  // за эпоху
  uint32_t glyphs;  // за эпоху
  uint32_t first_ms;
  uint8_t caller;
  uint8_t reserved[3];
};

struct SnapAlpha {
  uint32_t rgba;
  uint32_t calls;  // за эпоху
  uint8_t caller;
  uint8_t reserved[3];
};

// Заливка: цвет, вид и вызывающий. Указатели паттернов не сохраняются.
struct SnapFill {
  uint32_t rgba;  // 0xRRGGBBAA; у *_rgb альфа 0xFF
  uint32_t calls;  // за эпоху
  uint32_t first_ms;
  uint8_t caller;
  uint8_t kind;  // FillKind
  uint8_t reserved[2];
};
static_assert(sizeof(SnapFill) == 16, "snapshot: SnapFill layout");

// Поверхность вне 8…48 с хешем (v3). fmt — всегда ARGB32 (0).
struct SnapExt {
  uint64_t hash;  // fnv1a64-argb32-v1, 0 → 1
  uint32_t first_ms;
  uint32_t hits;  // за эпоху
  uint16_t w;
  uint16_t h;
  uint8_t fmt;
  uint8_t caller;
  uint8_t reserved[2];
};
static_assert(sizeof(SnapExt) == 24, "snapshot: SnapExt layout");

// Размер без хеша (v3): не ARGB32 любого размера или ARGB32 вне 8…48 без хеша.
// w, h насыщаются до 65535; fmt — cairo_format_t младшим байтом (-1 → 255).
struct SnapSize {
  uint16_t w;
  uint16_t h;
  uint8_t fmt;
  uint8_t caller;
  uint8_t reserved[2];
  uint32_t hits;  // за эпоху
  uint32_t first_ms;
};
static_assert(sizeof(SnapSize) == 16, "snapshot: SnapSize layout");

struct ProbeSnapshot {
  uint32_t magic;
  uint32_t version;
  uint32_t size;  // sizeof(ProbeSnapshot)
  uint16_t machine;  // IMAGE_FILE_MACHINE_*
  uint16_t reserved0;
  uint32_t epoch;      // номер дампа, с 1
  uint32_t t_ms;       // мс от DtStart
  uint32_t t_prev_ms;  // t_ms предыдущего дампа (0 — первый)
  uint32_t reserved1;
  uint64_t qpc_freq;

  uint8_t hook_state[kHooks];  // HookState
  uint8_t hook_patch[kHooks];  // patch::Status последней попытки
  uint8_t self_check;          // SelfCheckState
  uint8_t compiled_stride;     // шаг cairo_glyph_t, с которым собран probe
  uint32_t self_check_seen;
  uint32_t features;         // Feature
  uint32_t getters_missing;  // биты Getter

  uint32_t patch[kPatchStats];
  uint32_t counters[kCounters];

  uint32_t nsurfaces;
  uint32_t ncolors;
  uint32_t nalpha;
  uint32_t nnames;
  uint32_t nfills;
  uint32_t next;    // v3
  uint32_t nsizes;  // v3
  SnapSurface surfaces[kSurfaces];
  SnapColor colors[kColors];
  SnapAlpha alpha[kAlpha];
  SnapFill fills[kFills];
  SnapExt ext[kExt];
  SnapSize sizes[kSizes];
  uint16_t names[kNames][kNameLen];  // basename модуля, UTF-16, с нулём

  uint32_t dup_bins[kDupBins];  // [(dy+7)*15 + (dx+7)] * 8 + флаги (поток 1, поверхность 2, цвет 4)
  uint32_t dup_dt[kDtBins];     // Δt пары, log2 мкс

  uint32_t frame_hist[kFrameBins];
  uint32_t frame_pause[kPauseBins];  // паузы между пачками, log2 мкс
  uint32_t frame_count;
  uint32_t frame_max_us;
  uint64_t frame_sum_us;
  uint64_t frame_overhead_ticks;
  uint64_t frame_orig_ticks;

  // Кольцо шкалы — сырые слова (tl_unpack), накопительные с DtStart. Корзины <
  // timeline_from уже выдавались предыдущими дампами.
  uint32_t timeline_from;
  uint64_t timeline[kBuckets][kTimelineFields];
};

// ---------------------------------------------------------------------------
// Захват пикселей одной поверхности (экспорт DtCapture, DATA, .bss, отдельно от снимка).
// Только для справки: загрузчик (probe-surface) пишет PNG в указанный пользователем файл.
// Копирует хук cairo_pattern_create_for_surface, пока поверхность жива, — из data в свой
// .bss; в поверхность 1С ничего не пишется. Запрос — DtCaptureArm (только x64).

const uint32_t kCapMagic = 0x43504443;  // "CDPC"
const uint32_t kCapVersion = 1;
const uint32_t kCapPixels = 65536;
static_assert(kCapPixels >= kExtHashMaxPx, "snapshot: capture smaller than ext hash limit");

// state: меняют DtCaptureArm (под g_lock) и хук — только Interlocked.
enum CapState : long {
  kCapIdle = 0,     // запроса нет
  kCapArmed = 1,    // запрос: ждём поверхность с hash
  kCapCopying = 2,  // хук копирует
  kCapReady = 3,    // w, h, pixels готовы
  kCapOversize = 4,  // w*h > kCapPixels, пиксели не копировались
};

// Коды DtCaptureArm.
enum CapArm : uint32_t {
  kArmOk = 0,
  kArmInactive = 1,     // probe не активен
  kArmBusy = 2,         // хук копирует (state 2)
  kArmUnsupported = 3,  // x86: 64-битный хеш не помещается в аргумент потока
};

struct Capture {
  uint32_t magic;
  uint32_t version;
  uint32_t size;     // sizeof(Capture)
  uint16_t machine;  // IMAGE_FILE_MACHINE_*
  uint16_t reserved0;
  volatile long state;  // CapState; LONG для Interlocked*
  uint32_t reserved1;
  uint64_t hash;  // запрошенный хеш (0 → 1, как ключ ext)
  uint32_t w;
  uint32_t h;
  uint32_t pixels[kCapPixels];  // ARGB32 premul, строки по w без хвоста stride
};
static_assert(sizeof(long) == 4, "snapshot: LONG is 32-bit");
static_assert(sizeof(Capture) == 40 + 4 * kCapPixels, "snapshot: Capture layout");

}  // namespace snap
}  // namespace dt
