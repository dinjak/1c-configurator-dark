// SPDX-License-Identifier: MIT
// DLL темы. M4a: четыре хука cairo.dll через patch::Engine (EAT со стабами + IAT, включая
// delay-load): cairo_set_source_rgb и cairo_set_source_rgba — карта заливок,
// cairo_show_glyphs — карта текста, cairo_pattern_add_color_stop_rgba — карта заливок для
// цвета стопа (необязательный: нет экспорта — absent). Хуков GDI и user32 на M4a нет.
// Контекст — по адресу возврата: grphcs.dll → editor, прочие → help (без BeginPaint).
// Палитра — <каталог DLL>\themes\default\palette.json, читается в DtStart.
//
// M7, значки: пятый хук cairo_pattern_create_for_surface (необязательный). Поверхность 1С
// из grphcs.dll, IMAGE ARGB32 нужного размера с хешем пикселей из icons.json заменяется
// нашей поверхностью того же размера (паттерн строит исходная функция). Наша поверхность
// создаётся в DtStart cairo_image_surface_create и заполняется до патчей, пока её не видит
// 1С; память принадлежит cairo, ссылка g_icons[i].surface — одна, отпускается в DtStop
// после ожидания потоков. Ошибка icons.json / PNG — хук значков off, тема работает.
//
// SKIP-ONLY: меняются только аргументы цвета до отрисовки; у текста — cairo_save →
// исходная set_source_rgba(текст, та же альфа) → исходная show_glyphs → cairo_restore.
// Пиксели не пишутся, ничего не дорисовывается (кроме своей поверхности значка в DtStart).
//
// В хуке: нет выделения памяти, блокировок, файлов, GetModuleHandle*; только Interlocked.
// DllMain и хуки g_lock не берут; своих потоков нет. Счётчики и диагностика — прямо в
// экспорте DtThemeStats (DATA, POD theme/stats.h), загрузчик читает его ReadProcessMemory.
#include <windows.h>
#include <intrin.h>
#include <string.h>

#include "core/color.h"
#include "core/dtstart.h"
#include "core/hash.h"
#include "core/icons.h"
#include "core/json.h"
#include "core/png.h"
#include "core/theme_logic.h"
#include "patch/patch.h"
#include "patch/pe.h"
#include "theme/stats.h"

#pragma intrinsic(_ReturnAddress)

using namespace dt;

namespace {

// Коды DtStart: 0, 1, 2 и флаг kStartKeepLoaded — core/dtstart.h (их знает загрузчик);
// остальные загрузчик печатает числом (код выхода 12, с флагом — 19).
const DWORD kStartNoTarget = 3;   // не 1cv8.exe, нет cairo.dll, обязательного хука или геттера
const DWORD kStartNoStubs = 4;    // стабы запрещены (ACG) — режима «только IAT» нет
const DWORD kStartPatch = 5;      // ошибка патча (журнал полон и прочее)
const DWORD kStartPalette = 6;    // файл палитры: путь, открытие, размер, чтение
const DWORD kStartPaletteBad = 7; // palette.json не разобран или не прошёл Engine::init

static_assert(patch::kErrModules + 1 == 12, "tstat: patch::Status names (snapshot.h) out of sync");
static_assert(sizeof(patch::Stats) == (tstat::kPatchStats - 1) * sizeof(uint32_t), "tstat: patch::Stats out of sync");
static_assert(color::kErrConflict + 1 == tstat::kPaletteStatuses, "tstat: color::Status names out of sync");
static_assert(color::kHowKeep + 1 == tstat::kHows, "tstat: color::How names out of sync");
static_assert(color::kRoleCount == tstat::kRoles, "tstat: roles out of sync");
static_assert(sizeof(color::Diag::where) == sizeof(tstat::ThemeStats::where), "tstat: where size");
static_assert(icons::kStatuses == tstat::kIconStatuses, "tstat: icons::Status names out of sync");
static_assert(png::kErrFilter + 1 == tstat::kPngErrors, "tstat: png::Error names out of sync");
static_assert(icons::kMaxIcons == tstat::kMaxIcons, "tstat: icon table size out of sync");

// Константы cairo (cairo.h, стабильны с 1.0).
const int kCairoPatternSolid = 0;  // CAIRO_PATTERN_TYPE_SOLID
const int kCairoStatusSuccess = 0;
const int kCairoSurfaceImage = 0;  // CAIRO_SURFACE_TYPE_IMAGE
const int kCairoFormatArgb32 = 0;  // CAIRO_FORMAT_ARGB32

const DWORD kModulePathCap = 520;  // буфер пути DLL и палитры
const uint32_t kSampleMask = 15;   // замер QPC — каждый 16-й вызов хука

// Сигнатуры cairo (__cdecl).
typedef void(__cdecl* SetRgbFn)(void* cr, double r, double g, double b);
typedef void(__cdecl* SetRgbaFn)(void* cr, double r, double g, double b, double a);
typedef void(__cdecl* ShowGlyphsFn)(void* cr, const void* glyphs, int num_glyphs);
typedef void(__cdecl* StopRgbaFn)(void* pattern, double offset, double r, double g, double b, double a);
typedef void(__cdecl* CrFn)(void* cr);
typedef void*(__cdecl* PtrOfPtrFn)(void* p);
typedef int(__cdecl* IntOfPtrFn)(void* p);
typedef int(__cdecl* GetRgbaFn)(void* pattern, double* r, double* g, double* b, double* a);
typedef void*(__cdecl* PatternCreateFn)(void* surface);
typedef unsigned char*(__cdecl* DataFn)(void* surface);
typedef void*(__cdecl* ImageCreateFn)(int format, int w, int h);

// ---------------------------------------------------------------------------
// Состояние жизненного цикла (под g_lock: DtStart, DtStop)

HINSTANCE g_instance = nullptr;
CRITICAL_SECTION g_lock;
bool g_lock_ready = false;
// Защита от повторной загрузки: Local\cfgdark-<pid>, общий для темы и probe.
// Создаётся в DtStart, закрывается в DtStop (аварийно — в DLL_PROCESS_DETACH).
HANDLE g_guard = nullptr;
HMODULE g_cairo_pin = nullptr;  // ссылка на cairo.dll на время хуков
patch::Engine g_engine;
color::Palette g_pal;  // разбор palette.json; Engine::init копирует

// Читается хуками.
volatile LONG g_active = 0;
patch::Inflight g_inflight;
color::Engine g_color;
theme::TextSlots g_slots;
uintptr_t g_grphcs_base = 0;
uintptr_t g_grphcs_size = 0;  // 0 — grphcs.dll не найден: весь контекст — help

SetRgbFn g_orig_set_rgb = nullptr;
SetRgbaFn g_orig_rgba = nullptr;
ShowGlyphsFn g_orig_glyphs = nullptr;
StopRgbaFn g_orig_stop_rgba = nullptr;

// Адреса до патча EAT — исходные функции.
CrFn g_save = nullptr;
CrFn g_restore = nullptr;
PtrOfPtrFn g_get_source = nullptr;
IntOfPtrFn g_pattern_get_type = nullptr;
GetRgbaFn g_pattern_get_rgba = nullptr;

// Значки (M7). Таблица и поверхности заполняются в DtStart до патчей, хук только читает.
struct Icon {
  uint64_t hash;      // хеш значка 1С (как у probe: 0 → 1)
  uint64_t own_hash;  // хеш нашей поверхности после заполнения (сверка в DtStop)
  int w;
  int h;
  void* surface;      // наша поверхность, одна ссылка; nullptr — нет
  uint32_t* pixels;   // premultiplied ARGB32 из PNG, только на время DtStart (HeapAlloc)
};
Icon g_icons[icons::kMaxIcons];
uint32_t g_icon_count = 0;  // готовых поверхностей; 0 — хук значков не ставится
// Различные (w, h) таблицы — дешёвый отсев в хуке до data/stride и хеша; заполняется в
// DtStart вместе с g_icon_count.
struct IconSize {
  int w;
  int h;
};
IconSize g_icon_sizes[icons::kMaxIcons];
uint32_t g_icon_size_count = 0;
icons::Table g_icon_table;  // разбор icons.json (под g_lock)

PatternCreateFn g_orig_pattern = nullptr;
IntOfPtrFn g_surface_get_type = nullptr;
IntOfPtrFn g_image_get_format = nullptr;
IntOfPtrFn g_image_get_width = nullptr;
IntOfPtrFn g_image_get_height = nullptr;
DataFn g_image_get_data = nullptr;
IntOfPtrFn g_image_get_stride = nullptr;
ImageCreateFn g_image_create = nullptr;
IntOfPtrFn g_surface_status = nullptr;
CrFn g_surface_flush = nullptr;
CrFn g_surface_mark_dirty = nullptr;
CrFn g_surface_destroy = nullptr;

}  // namespace

// Диагностика и счётчики для загрузчика (экспорт DATA, .bss).
extern "C" {
tstat::ThemeStats DtThemeStats;
}

namespace {

inline void inc(uint32_t* p) { InterlockedIncrement(reinterpret_cast<volatile LONG*>(p)); }
inline uint32_t inc_get(uint32_t* p) {
  return static_cast<uint32_t>(InterlockedIncrement(reinterpret_cast<volatile LONG*>(p)));
}
inline void add64(uint64_t* p, uint64_t v) {
  InterlockedExchangeAdd64(reinterpret_cast<volatile LONG64*>(p), static_cast<LONG64>(v));
}
inline void bump(uint32_t c) { inc(&DtThemeStats.counters[c]); }

uint64_t qpc() {
  LARGE_INTEGER li;
  QueryPerformanceCounter(&li);
  return static_cast<uint64_t>(li.QuadPart);
}

// Замер вызова: вход, до и после исходной функции, выход.
struct Sample {
  bool on;
  uint64_t q_in;
  uint64_t q0;
  uint64_t q1;
};

inline void sample_begin(uint32_t hook, Sample* s) {
  s->on = (inc_get(&DtThemeStats.hooks[hook].calls) & kSampleMask) == 0;
  s->q_in = s->on ? qpc() : 0;
  s->q0 = 0;
  s->q1 = 0;
}

// Итог замера; How — после замера, чтобы resolve без кэша не попал в накладные.
void sample_end(uint32_t hook, const Sample& s, color::Role role, color::Ctx ctx, uint32_t orig) {
  if (!s.on) return;
  uint64_t q_out = qpc();
  tstat::HookCounters& h = DtThemeStats.hooks[hook];
  add64(&h.self_ticks, (s.q0 - s.q_in) + (q_out - s.q1));
  add64(&h.orig_ticks, s.q1 - s.q0);
  inc(&h.samples);
  if (orig != theme::kNoColor) inc(&DtThemeStats.how_sampled[role][g_color.resolve(role, ctx, orig).how]);
}

color::Ctx ctx_of(void* ret) {
  color::Ctx c = theme::caller_ctx(reinterpret_cast<uintptr_t>(ret), g_grphcs_base, g_grphcs_size);
  bump(c == color::kEditor ? tstat::kCallerGrphcs : tstat::kCallerOther);
  return c;
}

// Карта заливок. Истина — out[] заменяет исходные каналы. *orig8 и *mapped8 — исходный
// и выставляемый цвет (kNoColor — канал NaN или вне [0, 1], цвет не меняется).
bool map_fill(color::Ctx ctx, double r, double g, double b, double out[3], uint32_t* orig8, uint32_t* mapped8) {
  uint32_t q = 0;
  if (!theme::rgb8(r, g, b, &q)) {
    *orig8 = theme::kNoColor;
    *mapped8 = theme::kNoColor;
    return false;
  }
  *orig8 = q;
  *mapped8 = q;
  if (!g_color.map_unit(color::kFill, ctx, r, g, b, out)) return false;
  theme::rgb8(out[0], out[1], out[2], mapped8);
  return true;
}

// Цвет текста для show_glyphs. Истина — out[] и *a для set_source_rgba внутри save/restore.
// *orig — исходный цвет для карты (kNoColor — решения не было).
bool text_color(void* cr, color::Ctx ctx, double out[3], double* a, uint32_t* orig) {
  *orig = theme::kNoColor;
  void* src = g_get_source(cr);
  if (src == nullptr || g_pattern_get_type(src) != kCairoPatternSolid) {
    bump(tstat::kTextNonsolid);
    return false;
  }
  double r = 0, g = 0, b = 0;
  if (g_pattern_get_rgba(src, &r, &g, &b, a) != kCairoStatusSuccess) {
    bump(tstat::kTextRgbaError);
    return false;
  }
  uint32_t cur = 0;
  if (!theme::rgb8(r, g, b, &cur)) {
    bump(tstat::kTextBadColor);
    return false;
  }
  theme::TextSource ts = theme::decide_text(g_slots, GetCurrentThreadId(), reinterpret_cast<uintptr_t>(cr), cur);
  bump(ts.from_slot ? tstat::kSlotHit : tstat::kSlotMiss);
  *orig = ts.orig;
  uint32_t text = g_color.map(color::kText, ctx, ts.orig);
  if (text == cur) {
    bump(tstat::kTextKept);
    return false;
  }
  out[0] = ((text >> 16) & 0xFF) / 255.0;
  out[1] = ((text >> 8) & 0xFF) / 255.0;
  out[2] = (text & 0xFF) / 255.0;
  return true;
}

// ---------------------------------------------------------------------------
// Хуки: inflight.enter → решение о подмене один раз на входе → исходная функция → leave.

__declspec(noinline) void __cdecl hook_set_source_rgb(void* cr, double r, double g, double b) {
  uint32_t slot = g_inflight.enter();
  if (g_active) {
    Sample s;
    sample_begin(tstat::kHookSetRgb, &s);
    color::Ctx ctx = ctx_of(_ReturnAddress());
    double m[3] = {0, 0, 0};
    uint32_t o8 = 0, m8 = 0;
    bool sw = map_fill(ctx, r, g, b, m, &o8, &m8);
    g_slots.put(GetCurrentThreadId(), reinterpret_cast<uintptr_t>(cr), o8, m8);
    if (sw) inc(&DtThemeStats.hooks[tstat::kHookSetRgb].swapped);
    if (s.on) s.q0 = qpc();
    if (sw) {
      g_orig_set_rgb(cr, m[0], m[1], m[2]);
    } else {
      g_orig_set_rgb(cr, r, g, b);
    }
    if (s.on) s.q1 = qpc();
    sample_end(tstat::kHookSetRgb, s, color::kFill, ctx, o8);
  } else {
    g_orig_set_rgb(cr, r, g, b);
  }
  g_inflight.leave(slot);
}

__declspec(noinline) void __cdecl hook_set_source_rgba(void* cr, double r, double g, double b, double a) {
  uint32_t slot = g_inflight.enter();
  if (g_active) {
    Sample s;
    sample_begin(tstat::kHookSetRgba, &s);
    color::Ctx ctx = ctx_of(_ReturnAddress());
    double m[3] = {0, 0, 0};
    uint32_t o8 = 0, m8 = 0;
    bool sw = map_fill(ctx, r, g, b, m, &o8, &m8);
    g_slots.put(GetCurrentThreadId(), reinterpret_cast<uintptr_t>(cr), o8, m8);
    if (sw) inc(&DtThemeStats.hooks[tstat::kHookSetRgba].swapped);
    if (s.on) s.q0 = qpc();
    if (sw) {
      g_orig_rgba(cr, m[0], m[1], m[2], a);  // альфа не меняется
    } else {
      g_orig_rgba(cr, r, g, b, a);
    }
    if (s.on) s.q1 = qpc();
    sample_end(tstat::kHookSetRgba, s, color::kFill, ctx, o8);
  } else {
    g_orig_rgba(cr, r, g, b, a);
  }
  g_inflight.leave(slot);
}

__declspec(noinline) void __cdecl hook_show_glyphs(void* cr, const void* glyphs, int num_glyphs) {
  uint32_t slot = g_inflight.enter();
  if (g_active) {
    Sample s;
    sample_begin(tstat::kHookGlyphs, &s);
    color::Ctx ctx = ctx_of(_ReturnAddress());
    double t[3] = {0, 0, 0};
    double a = 1.0;
    uint32_t orig = theme::kNoColor;
    bool sw = text_color(cr, ctx, t, &a, &orig);
    if (sw) {
      // Цвет до отрисовки в своём состоянии cairo: источник 1С вернётся в restore.
      g_save(cr);
      g_orig_rgba(cr, t[0], t[1], t[2], a);
      bump(tstat::kTextSwapped);
      inc(&DtThemeStats.hooks[tstat::kHookGlyphs].swapped);
    }
    if (s.on) s.q0 = qpc();
    g_orig_glyphs(cr, glyphs, num_glyphs);
    if (s.on) s.q1 = qpc();
    if (sw) g_restore(cr);
    sample_end(tstat::kHookGlyphs, s, color::kText, ctx, orig);
  } else {
    g_orig_glyphs(cr, glyphs, num_glyphs);
  }
  g_inflight.leave(slot);
}

__declspec(noinline) void __cdecl hook_pattern_add_color_stop_rgba(void* pattern, double offset, double r, double g,
                                                                   double b, double a) {
  uint32_t slot = g_inflight.enter();
  if (g_active) {
    Sample s;
    sample_begin(tstat::kHookStopRgba, &s);
    color::Ctx ctx = ctx_of(_ReturnAddress());
    double m[3] = {0, 0, 0};
    uint32_t o8 = 0, m8 = 0;
    bool sw = map_fill(ctx, r, g, b, m, &o8, &m8);
    if (sw) inc(&DtThemeStats.hooks[tstat::kHookStopRgba].swapped);
    if (s.on) s.q0 = qpc();
    if (sw) {
      g_orig_stop_rgba(pattern, offset, m[0], m[1], m[2], a);  // offset и альфа не меняются
    } else {
      g_orig_stop_rgba(pattern, offset, r, g, b, a);
    }
    if (s.on) s.q1 = qpc();
    sample_end(tstat::kHookStopRgba, s, color::kFill, ctx, o8);
  } else {
    g_orig_stop_rgba(pattern, offset, r, g, b, a);
  }
  g_inflight.leave(slot);
}

// Значок для паттерна: наша поверхность, если поверхность 1С из grphcs.dll совпала с
// записью таблицы, иначе сама surface. Проверки по возрастанию цены (размер — по списку
// различных (w, h), ≤ 64, линейно; хешируются только совпавшие размеры); хеш — тем же путём,
// что у probe (тип → формат → размер → data/stride → hash_argb32), без cairo_surface_flush.
void* icon_for(void* surface, void* ret) {
  if (theme::caller_ctx(reinterpret_cast<uintptr_t>(ret), g_grphcs_base, g_grphcs_size) != color::kEditor) {
    return surface;
  }
  if (surface == nullptr) {
    bump(tstat::kIconNotImage);
    return surface;
  }
  const uint32_t n = g_icon_count;
  for (uint32_t i = 0; i < n; ++i) {
    if (g_icons[i].surface == surface) {
      bump(tstat::kIconOwnSurface);
      return surface;
    }
  }
  // Геттеры image-поверхности — строго после проверки типа.
  if (g_surface_get_type(surface) != kCairoSurfaceImage) {
    bump(tstat::kIconNotImage);
    return surface;
  }
  if (g_image_get_format(surface) != kCairoFormatArgb32) {
    bump(tstat::kIconNotArgb32);
    return surface;
  }
  const int w = g_image_get_width(surface);
  const int h = g_image_get_height(surface);
  bool sized = false;
  const uint32_t ns = g_icon_size_count;
  for (uint32_t i = 0; i < ns && !sized; ++i) {
    sized = g_icon_sizes[i].w == w && g_icon_sizes[i].h == h;
  }
  if (!sized) {
    bump(tstat::kIconSizeMiss);
    return surface;
  }
  const unsigned char* data = g_image_get_data(surface);
  const int stride = g_image_get_stride(surface);
  uint64_t hv = 0;
  if (data == nullptr || stride < 4 * w ||
      !hash_argb32(data, static_cast<uint32_t>(w), static_cast<uint32_t>(h), static_cast<uint32_t>(stride), &hv)) {
    bump(tstat::kIconNoData);
    return surface;
  }
  bump(tstat::kIconHashed);
  if (hv == 0) hv = 1;  // как probe: его таблица хранит 0 как 1
  for (uint32_t i = 0; i < n; ++i) {
    if (g_icons[i].hash == hv && g_icons[i].w == w && g_icons[i].h == h) {
      inc(&DtThemeStats.icon_hits[i]);
      return g_icons[i].surface;
    }
  }
  bump(tstat::kIconMiss);
  return surface;
}

__declspec(noinline) void* __cdecl hook_pattern_create_for_surface(void* surface) {
  uint32_t slot = g_inflight.enter();
  void* r;
  if (g_active) {
    Sample s;
    sample_begin(tstat::kHookPatternSurface, &s);
    void* use = icon_for(surface, _ReturnAddress());
    if (use != surface) inc(&DtThemeStats.hooks[tstat::kHookPatternSurface].swapped);
    if (s.on) s.q0 = qpc();
    r = g_orig_pattern(use);
    if (s.on) s.q1 = qpc();
    sample_end(tstat::kHookPatternSurface, s, color::kFill, color::kEditor, theme::kNoColor);
  } else {
    r = g_orig_pattern(surface);
  }
  g_inflight.leave(slot);
  return r;
}

// ---------------------------------------------------------------------------
// Жизненный цикл

// out — не меньше 32 символов: префикс 14 + до 10 цифр + нуль.
void guard_name(wchar_t* out) {
  const wchar_t prefix[] = L"Local\\cfgdark-";
  int n = 0;
  for (; prefix[n]; ++n) out[n] = prefix[n];
  wchar_t digits[10];
  int d = 0;
  DWORD pid = GetCurrentProcessId();
  do {
    digits[d++] = static_cast<wchar_t>(L'0' + pid % 10);
    pid /= 10;
  } while (pid != 0 && d < 10);
  while (d > 0) out[n++] = digits[--d];
  out[n] = 0;
}

const wchar_t* base_name(const wchar_t* path) {
  const wchar_t* b = path;
  for (const wchar_t* p = path; *p; ++p) {
    if (*p == L'\\' || *p == L'/') b = p + 1;
  }
  return b;
}

bool process_is_1cv8() {
  wchar_t path[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return false;
  path[n] = 0;
  return CompareStringOrdinal(base_name(path), -1, L"1cv8.exe", -1, TRUE) == CSTR_EQUAL;
}

void close_guard() {
  if (g_guard != nullptr) {
    CloseHandle(g_guard);
    g_guard = nullptr;
  }
}

void release_cairo() {
  if (g_cairo_pin != nullptr) {
    FreeLibrary(g_cairo_pin);
    g_cairo_pin = nullptr;
  }
}

template <typename Fn>
void resolve(HMODULE m, const char* name, tstat::Getter bit, Fn* out) {
  *out = reinterpret_cast<Fn>(GetProcAddress(m, name));
  if (*out == nullptr) DtThemeStats.getters_missing |= 1u << bit;
}

// patch::Stats и размер журнала (journal — значение до отката).
void copy_patch_stats(uint32_t journal) {
  const patch::Stats& ps = g_engine.stats();
  memcpy(DtThemeStats.patch, &ps, sizeof(ps));
  DtThemeStats.patch[tstat::kPatchStats - 1] = journal;
}

void record_diag(const color::Diag& d) {
  tstat::ThemeStats& st = DtThemeStats;
  st.palette_status = static_cast<uint8_t>(d.status);
  st.json_error = d.json_error;
  st.json_offset = d.json_offset;
  memcpy(st.where, d.where, sizeof(st.where));
  st.where[sizeof(st.where) - 1] = 0;
}

// Шаги 3–4: путь, файл целиком, parse_palette, Engine::init. Патчей ещё нет.
DWORD load_palette() {
  tstat::ThemeStats& st = DtThemeStats;
  st.palette_stage = tstat::kPalPath;
  wchar_t self_path[kModulePathCap];
  DWORD n = GetModuleFileNameW(g_instance, self_path, kModulePathCap);
  if (n == 0 || n >= kModulePathCap) {
    st.palette_win32 = n == 0 ? GetLastError() : static_cast<uint32_t>(ERROR_INSUFFICIENT_BUFFER);
    return kStartPalette;
  }
  self_path[n] = 0;
  wchar_t path[kModulePathCap];
  if (!theme::palette_path(self_path, path, kModulePathCap)) {
    st.palette_win32 = ERROR_BUFFER_OVERFLOW;
    return kStartPalette;
  }

  st.palette_stage = tstat::kPalOpen;
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (f == INVALID_HANDLE_VALUE) {
    st.palette_win32 = GetLastError();
    return kStartPalette;
  }
  st.palette_stage = tstat::kPalSize;
  LARGE_INTEGER size;
  if (!GetFileSizeEx(f, &size) || size.QuadPart <= 0 || size.QuadPart > static_cast<LONGLONG>(json::kMaxInput)) {
    st.palette_win32 = GetLastError();
    CloseHandle(f);
    return kStartPalette;
  }
  const DWORD bytes = static_cast<DWORD>(size.QuadPart);
  st.palette_bytes = bytes;
  st.palette_stage = tstat::kPalRead;
  char* text = static_cast<char*>(HeapAlloc(GetProcessHeap(), 0, bytes));
  if (text == nullptr) {
    st.palette_win32 = ERROR_NOT_ENOUGH_MEMORY;
    CloseHandle(f);
    return kStartPalette;
  }
  DWORD got = 0;
  while (got < bytes) {
    DWORD chunk = 0;
    if (!ReadFile(f, text + got, bytes - got, &chunk, nullptr)) {
      st.palette_win32 = GetLastError();
      break;
    }
    if (chunk == 0) break;
    got += chunk;
  }
  CloseHandle(f);
  if (got != bytes) {
    if (st.palette_win32 == 0) st.palette_win32 = ERROR_HANDLE_EOF;
    HeapFree(GetProcessHeap(), 0, text);
    return kStartPalette;
  }

  st.palette_stage = tstat::kPalParse;
  color::Diag d;
  bool ok = color::parse_palette(text, bytes, &g_pal, &d);
  HeapFree(GetProcessHeap(), 0, text);
  if (!ok) {
    record_diag(d);
    return kStartPaletteBad;
  }
  st.palette_stage = tstat::kPalInit;
  if (!g_color.init(g_pal, &d)) {
    record_diag(d);
    return kStartPaletteBad;
  }
  st.palette_stage = tstat::kPalOk;
  return kStartOk;
}

// ---------------------------------------------------------------------------
// Значки (M7): файлы — до cairo, поверхности — после геттеров и до патчей.

// Файл темы целиком в HeapAlloc-буфер (≤ cap: icons::kMaxFile или icons::kMaxPngFile).
// Возврат — этап ошибки или kIconOk; *win32 — код ошибки.
tstat::IconStage read_icon_file(const wchar_t* path, size_t cap, char** out, DWORD* out_bytes, uint32_t* win32) {
  *out = nullptr;
  *out_bytes = 0;
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (f == INVALID_HANDLE_VALUE) {
    *win32 = GetLastError();
    return tstat::kIconOpen;
  }
  LARGE_INTEGER size;
  if (GetFileType(f) != FILE_TYPE_DISK) {
    *win32 = ERROR_BAD_FILE_TYPE;
    CloseHandle(f);
    return tstat::kIconSize;
  }
  if (!GetFileSizeEx(f, &size)) {
    *win32 = GetLastError();
    CloseHandle(f);
    return tstat::kIconSize;
  }
  if (size.QuadPart <= 0 || size.QuadPart > static_cast<LONGLONG>(cap)) {
    *win32 = size.QuadPart <= 0 ? ERROR_HANDLE_EOF : ERROR_FILE_TOO_LARGE;
    CloseHandle(f);
    return tstat::kIconSize;
  }
  const DWORD bytes = static_cast<DWORD>(size.QuadPart);
  char* buf = static_cast<char*>(HeapAlloc(GetProcessHeap(), 0, bytes));
  if (buf == nullptr) {
    *win32 = ERROR_NOT_ENOUGH_MEMORY;
    CloseHandle(f);
    return tstat::kIconRead;
  }
  DWORD got = 0;
  while (got < bytes) {
    DWORD chunk = 0;
    if (!ReadFile(f, buf + got, bytes - got, &chunk, nullptr)) {
      *win32 = GetLastError();
      break;
    }
    if (chunk == 0) break;
    got += chunk;
  }
  CloseHandle(f);
  if (got != bytes) {
    if (*win32 == 0) *win32 = ERROR_HANDLE_EOF;
    HeapFree(GetProcessHeap(), 0, buf);
    return tstat::kIconRead;
  }
  *out = buf;
  *out_bytes = bytes;
  return tstat::kIconOk;
}

// icons.json → таблица → каждый PNG → premultiplied ARGB32 в g_icons[i].pixels. Истина —
// всё прочитано; ложь — этап и коды в DtThemeStats, значков нет (тема продолжает).
bool load_icon_files() {
  tstat::ThemeStats& st = DtThemeStats;
  st.icon_index = 0xFF;
  st.icon_stage = tstat::kIconPath;
  wchar_t self_path[kModulePathCap];
  DWORD n = GetModuleFileNameW(g_instance, self_path, kModulePathCap);
  if (n == 0 || n >= kModulePathCap) {
    st.icon_win32 = n == 0 ? GetLastError() : static_cast<uint32_t>(ERROR_INSUFFICIENT_BUFFER);
    return false;
  }
  self_path[n] = 0;
  wchar_t path[kModulePathCap];
  if (!theme::theme_file_path(self_path, "icons.json", path, kModulePathCap)) {
    st.icon_win32 = ERROR_BUFFER_OVERFLOW;
    return false;
  }
  char* text = nullptr;
  DWORD bytes = 0;
  uint32_t win32 = 0;
  tstat::IconStage rs = read_icon_file(path, icons::kMaxFile, &text, &bytes, &win32);
  if (rs != tstat::kIconOk) {
    st.icon_stage = static_cast<uint8_t>(rs);
    st.icon_win32 = win32;
    return false;
  }
  st.icon_stage = tstat::kIconParse;
  icons::Diag d;
  bool ok = icons::parse(text, bytes, &g_icon_table, &d);
  HeapFree(GetProcessHeap(), 0, text);
  if (!ok) {
    st.icon_status = static_cast<uint8_t>(d.status);
    st.icon_json_error = d.json_error;
    st.icon_json_offset = d.json_offset;
    st.icon_index = d.index;
    return false;
  }

  st.icon_stage = tstat::kIconPng;
  for (uint32_t i = 0; i < g_icon_table.count; ++i) {
    const icons::Entry& e = g_icon_table.e[i];
    st.icon_index = static_cast<uint8_t>(i);
    if (!theme::theme_file_path(self_path, e.png, path, kModulePathCap)) {
      st.icon_win32 = ERROR_BUFFER_OVERFLOW;
      return false;
    }
    char* data = nullptr;
    win32 = 0;
    if (read_icon_file(path, icons::kMaxPngFile, &data, &bytes, &win32) != tstat::kIconOk) {
      st.icon_win32 = win32;
      return false;
    }
    png::Image img;
    png::Error pe = png::decode(reinterpret_cast<const uint8_t*>(data), bytes, &img);
    HeapFree(GetProcessHeap(), 0, data);
    if (pe != png::kOk) {
      st.icon_png_error = static_cast<uint8_t>(pe);
      return false;
    }
    if (img.w != e.w || img.h != e.h) {
      png::release(&img);
      st.icon_status = icons::kErrSize;
      return false;
    }
    uint32_t* px = static_cast<uint32_t*>(HeapAlloc(GetProcessHeap(), 0, static_cast<SIZE_T>(e.w) * e.h * 4));
    if (px == nullptr) {
      png::release(&img);
      st.icon_win32 = ERROR_NOT_ENOUGH_MEMORY;
      return false;
    }
    png::rgba_to_argb32_premul(img.rgba, e.w, e.h, px);
    png::release(&img);
    g_icons[i].pixels = px;
    g_icons[i].hash = e.hash != 0 ? e.hash : 1;
    g_icons[i].w = static_cast<int>(e.w);
    g_icons[i].h = static_cast<int>(e.h);
  }
  st.icon_index = 0xFF;
  return true;
}

void free_icon_pixels() {
  for (uint32_t i = 0; i < icons::kMaxIcons; ++i) {
    if (g_icons[i].pixels != nullptr) {
      HeapFree(GetProcessHeap(), 0, g_icons[i].pixels);
      g_icons[i].pixels = nullptr;
    }
  }
}

// Отпустить свои ссылки на поверхности. Только когда хуки сняты и потоки дождались
// (или патчей ещё не было); паттерны 1С держат свои ссылки, память освободит cairo.
void destroy_icons() {
  g_icon_count = 0;
  g_icon_size_count = 0;
  for (uint32_t i = 0; i < icons::kMaxIcons; ++i) {
    if (g_icons[i].surface != nullptr) {
      g_surface_destroy(g_icons[i].surface);
      g_icons[i].surface = nullptr;
    }
  }
}

template <typename Fn>
void resolve_icon(HMODULE m, const char* name, tstat::IconGetter bit, Fn* out) {
  *out = reinterpret_cast<Fn>(GetProcAddress(m, name));
  if (*out == nullptr) DtThemeStats.icon_getters_missing |= 1u << bit;
}

// Свои поверхности: create → status → flush → строки через get_data/get_stride →
// mark_dirty. До патчей: 1С их ещё не видит, запись пикселей — только в свою поверхность.
// Ошибка — созданные отпускаются, значков нет (этап surface).
void build_icon_surfaces() {
  tstat::ThemeStats& st = DtThemeStats;
  st.icon_stage = tstat::kIconSurface;
  const HMODULE m = g_cairo_pin;
  resolve_icon(m, "cairo_surface_get_type", tstat::kIgSurfaceGetType, &g_surface_get_type);
  resolve_icon(m, "cairo_image_surface_get_format", tstat::kIgImageGetFormat, &g_image_get_format);
  resolve_icon(m, "cairo_image_surface_get_width", tstat::kIgImageGetWidth, &g_image_get_width);
  resolve_icon(m, "cairo_image_surface_get_height", tstat::kIgImageGetHeight, &g_image_get_height);
  resolve_icon(m, "cairo_image_surface_get_data", tstat::kIgImageGetData, &g_image_get_data);
  resolve_icon(m, "cairo_image_surface_get_stride", tstat::kIgImageGetStride, &g_image_get_stride);
  resolve_icon(m, "cairo_image_surface_create", tstat::kIgImageCreate, &g_image_create);
  resolve_icon(m, "cairo_surface_status", tstat::kIgSurfaceStatus, &g_surface_status);
  resolve_icon(m, "cairo_surface_flush", tstat::kIgSurfaceFlush, &g_surface_flush);
  resolve_icon(m, "cairo_surface_mark_dirty", tstat::kIgSurfaceMarkDirty, &g_surface_mark_dirty);
  resolve_icon(m, "cairo_surface_destroy", tstat::kIgSurfaceDestroy, &g_surface_destroy);
  if (st.icon_getters_missing != 0) return;

  const uint32_t count = g_icon_table.count;
  for (uint32_t i = 0; i < count; ++i) {
    Icon& ic = g_icons[i];
    st.icon_index = static_cast<uint8_t>(i);
    void* s = g_image_create(kCairoFormatArgb32, ic.w, ic.h);
    if (s == nullptr) {
      destroy_icons();
      return;
    }
    ic.surface = s;  // ошибочная (nil) поверхность cairo тоже отпускается destroy
    if (g_surface_status(s) != kCairoStatusSuccess) {
      destroy_icons();
      return;
    }
    g_surface_flush(s);
    unsigned char* data = g_image_get_data(s);
    const int stride = g_image_get_stride(s);
    if (data == nullptr || stride < 4 * ic.w) {
      destroy_icons();
      return;
    }
    for (int y = 0; y < ic.h; ++y) {
      memcpy(data + static_cast<size_t>(y) * stride, ic.pixels + static_cast<size_t>(y) * ic.w,
             static_cast<size_t>(ic.w) * 4);
    }
    g_surface_mark_dirty(s);
    if (!hash_argb32(data, static_cast<uint32_t>(ic.w), static_cast<uint32_t>(ic.h), static_cast<uint32_t>(stride),
                     &ic.own_hash)) {
      destroy_icons();
      return;
    }
  }
  st.icon_index = 0xFF;
  uint32_t ns = 0;
  for (uint32_t i = 0; i < count; ++i) {
    bool seen = false;
    for (uint32_t j = 0; j < ns && !seen; ++j) {
      seen = g_icon_sizes[j].w == g_icons[i].w && g_icon_sizes[j].h == g_icons[i].h;
    }
    if (!seen) g_icon_sizes[ns++] = IconSize{g_icons[i].w, g_icons[i].h};
  }
  g_icon_size_count = ns;
  g_icon_count = count;
  st.icons_loaded = static_cast<uint8_t>(count);
  st.icon_stage = tstat::kIconOk;
}

// DtStop после ожидания потоков: наша поверхность не должна меняться (1С в неё не пишет).
void check_icons_mutated() {
  for (uint32_t i = 0; i < g_icon_count; ++i) {
    const Icon& ic = g_icons[i];
    const unsigned char* data = g_image_get_data(ic.surface);
    const int stride = g_image_get_stride(ic.surface);
    uint64_t hv = 0;
    if (data == nullptr || stride < 4 * ic.w ||
        !hash_argb32(data, static_cast<uint32_t>(ic.w), static_cast<uint32_t>(ic.h), static_cast<uint32_t>(stride),
                     &hv) ||
        hv != ic.own_hash) {
      bump(tstat::kIconMutated);
    }
  }
}

// Откат после неудачного DtStart (шаг 5 и дальше): хуки не активны, но поток мог войти
// в хук и вызвать исходную функцию — ждём его, прежде чем загрузчик выгрузит DLL. Не
// дождались — DLL выгружать нельзя: ссылка на cairo и защита остаются, код с флагом
// kStartKeepLoaded (загрузчик — 19 без FreeLibrary; восстановление — unload).
DWORD abort_start(DWORD code) {
  uint32_t journal = g_engine.journal_size();
  g_engine.unpatch();
  copy_patch_stats(journal);
  if (!g_inflight.wait_idle(3000)) {
    InterlockedExchange(&g_active, 0);
    return kStartKeepLoaded | code;
  }
  Sleep(100);  // поток мог пройти стаб, но ещё не войти в счётчик
  destroy_icons();
  release_cairo();
  close_guard();
  return code;
}

DWORD start_steps() {
  tstat::ThemeStats& st = DtThemeStats;
  // (2) процесс.
  if (!process_is_1cv8()) {
    close_guard();
    return kStartNoTarget;
  }
  // (3)–(4) палитра; патчей ещё нет.
  DWORD prc = load_palette();
  if (prc != kStartOk) {
    close_guard();
    return prc;
  }
  // (4a) значки, M7: файлы до cairo; ошибка — без значков, тема продолжает.
  const bool icon_files = load_icon_files();
  // (5) cairo.dll, геттеры (адреса до патча — исходные), хуки, IAT.
  if (!GetModuleHandleExW(0, L"cairo.dll", &g_cairo_pin)) {
    g_cairo_pin = nullptr;
    close_guard();
    return kStartNoTarget;
  }
  resolve(g_cairo_pin, "cairo_save", tstat::kGetSave, &g_save);
  resolve(g_cairo_pin, "cairo_restore", tstat::kGetRestore, &g_restore);
  resolve(g_cairo_pin, "cairo_get_source", tstat::kGetSource, &g_get_source);
  resolve(g_cairo_pin, "cairo_pattern_get_type", tstat::kGetPatternType, &g_pattern_get_type);
  resolve(g_cairo_pin, "cairo_pattern_get_rgba", tstat::kGetRgba, &g_pattern_get_rgba);
  if (st.getters_missing != 0) {
    release_cairo();
    close_guard();
    return kStartNoTarget;
  }
  // Контекст editor — адреса возврата в образе grphcs.dll (без ссылки: модуль ядра 1С).
  g_grphcs_base = 0;
  g_grphcs_size = 0;
  HMODULE gm = GetModuleHandleW(L"grphcs.dll");
  pe::Image gi = {};
  if (gm != nullptr && pe::open(gm, static_cast<size_t>(-1), &gi)) {
    g_grphcs_base = reinterpret_cast<uintptr_t>(gm);
    g_grphcs_size = gi.size;
    st.grphcs = 1;
  }
  g_slots.reset();
  // (4b) свои поверхности значков — до патчей; дальше откат только через abort_start.
  if (icon_files) build_icon_surfaces();

  g_engine.init(g_instance);
  struct Spec {
    void* hook;
    void** orig;
    bool required;
  };
  const Spec specs[tstat::kHooks] = {
      {reinterpret_cast<void*>(&hook_set_source_rgb), reinterpret_cast<void**>(&g_orig_set_rgb), true},
      {reinterpret_cast<void*>(&hook_set_source_rgba), reinterpret_cast<void**>(&g_orig_rgba), true},
      {reinterpret_cast<void*>(&hook_show_glyphs), reinterpret_cast<void**>(&g_orig_glyphs), true},
      {reinterpret_cast<void*>(&hook_pattern_add_color_stop_rgba), reinterpret_cast<void**>(&g_orig_stop_rgba),
       false},
      {reinterpret_cast<void*>(&hook_pattern_create_for_surface), reinterpret_cast<void**>(&g_orig_pattern), false},
  };
  for (uint32_t k = 0; k < tstat::kHooks; ++k) {
    // Значков нет — хук значков не ставится (off).
    if (k == tstat::kHookPatternSurface && g_icon_count == 0) continue;
    patch::Status s = g_engine.hook_export(g_cairo_pin, tstat::kHookNames[k], specs[k].hook, specs[k].orig);
    st.hook_patch[k] = static_cast<uint8_t>(s);
    if (s == patch::kOk) {
      st.hook_state[k] = tstat::kHookOk;
    } else if (s == patch::kErrNotFound || s == patch::kErrForwarder) {
      st.hook_state[k] = tstat::kHookAbsent;
      if (specs[k].required) return abort_start(kStartNoTarget);
    } else {
      st.hook_state[k] = tstat::kHookFailed;
      return abort_start((s == patch::kErrProtect || s == patch::kErrNoStubSpace) ? kStartNoStubs : kStartPatch);
    }
  }
  if (g_engine.patch_iats() != patch::kOk) return abort_start(kStartPatch);
  copy_patch_stats(g_engine.journal_size());

  // (6) счётчики с нуля, затем хуки активны.
  memset(st.hooks, 0, sizeof(st.hooks));
  memset(st.counters, 0, sizeof(st.counters));
  memset(st.how_sampled, 0, sizeof(st.how_sampled));
  InterlockedExchange(&g_active, 1);
  st.active = 1;
  return kStartOk;
}

DWORD start_locked() {
  // (1) защита от повтора.
  wchar_t name[32];
  guard_name(name);
  HANDLE h = CreateMutexW(nullptr, FALSE, name);
  if (h == nullptr) return kStartError;
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(h);
    return kStartAlready;
  }
  g_guard = h;

  // Диагностика заполняется с начала: загрузчик читает её и при коде ≠ 0.
  tstat::ThemeStats& st = DtThemeStats;
  memset(&st, 0, sizeof(st));
  st.magic = tstat::kMagic;
  st.version = tstat::kVersion;
  st.size = sizeof(st);
#if defined(_WIN64)
  st.machine = IMAGE_FILE_MACHINE_AMD64;
#else
  st.machine = IMAGE_FILE_MACHINE_I386;
#endif
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  st.qpc_freq = static_cast<uint64_t>(f.QuadPart);
  st.start_tick = GetTickCount64();
  const uint64_t q0 = qpc();

  DWORD rc = start_steps();
  free_icon_pixels();  // пиксели PNG нужны только для заполнения поверхностей

  const uint64_t ticks = qpc() - q0;
  st.start_ms = st.qpc_freq != 0 ? static_cast<uint32_t>(ticks * 1000 / st.qpc_freq) : 0;
  st.start_code = rc;
  return rc;
}

}  // namespace

// DllMain — под loader lock: на attach только HINSTANCE, DisableThreadLibraryCalls и
// критическая секция. На detach с reserved == NULL без DtStop (журнал или хуки не пусты) —
// аварийный откат unpatch(kLoaderLock): без FreeLibrary, второго обхода и ожидания;
// ссылка на cairo.dll и ссылки на свои поверхности значков не освобождаются (намеренная
// утечка: cairo под loader lock не вызывается). Затем закрыть защиту и удалить критическую
// секцию. g_lock не берётся; файлов нет.
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_instance = instance;
    DisableThreadLibraryCalls(instance);
    InitializeCriticalSection(&g_lock);
    g_lock_ready = true;
  } else if (reason == DLL_PROCESS_DETACH) {
    // reserved != NULL — процесс завершается: ничего не делать.
    if (reserved == nullptr && g_lock_ready) {
      if (g_engine.journal_size() != 0 || g_engine.hook_count() != 0) {
        InterlockedExchange(&g_active, 0);
        g_engine.unpatch(patch::kLoaderLock);
      }
      close_guard();
      DeleteCriticalSection(&g_lock);
      g_lock_ready = false;
    }
  }
  return TRUE;
}

// 0 — хуки стоят; 1 — тема или probe уже активны; 2 — общая ошибка; 3 — не 1cv8.exe, нет
// cairo.dll, обязательного хука или геттера; 4 — стабы запрещены; 5 — ошибка патча;
// 6 — файл палитры не прочитан; 7 — палитра не разобрана или не прошла Engine::init.
// 0x100 | причина (0x103, 0x104, 0x105) — откат не дождался потока в хуке: DLL не
// выгружать, ссылка на cairo и защита остаются до DtStop.
extern "C" DWORD WINAPI DtStart(LPVOID) {
  EnterCriticalSection(&g_lock);
  DWORD rc = g_guard != nullptr ? kStartAlready : start_locked();
  LeaveCriticalSection(&g_lock);
  return rc;
}

// 0 — хуки сняты, защита освобождена; 1 — не дождались выхода потоков из хуков
// (защита и ссылка на cairo остаются, повторный вызов безопасен). Счётчики в
// DtThemeStats остаются до следующего DtStart: загрузчик читает их до FreeLibrary.
extern "C" DWORD WINAPI DtStop(LPVOID) {
  EnterCriticalSection(&g_lock);
  DWORD rc = 0;
  if (g_guard != nullptr) {
    InterlockedExchange(&g_active, 0);
    DtThemeStats.active = 0;
    uint32_t journal = g_engine.journal_size();
    g_engine.unpatch();
    if (journal != 0) copy_patch_stats(journal);
    if (g_inflight.wait_idle(3000)) {
      Sleep(100);  // поток мог пройти стаб, но ещё не войти в счётчик
      // GDI-объектов на M4a нет. Свои поверхности значков — только после ожидания.
      check_icons_mutated();
      destroy_icons();
      release_cairo();
      close_guard();
    } else {
      rc = 1;
    }
  }
  LeaveCriticalSection(&g_lock);
  return rc;
}
