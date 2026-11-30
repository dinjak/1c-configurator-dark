// SPDX-License-Identifier: MIT
// DLL темы. M4a: четыре хука cairo.dll через patch::Engine (EAT со стабами + IAT, включая
// delay-load): cairo_set_source_rgb и cairo_set_source_rgba — карта заливок,
// cairo_show_glyphs — карта текста, cairo_pattern_add_color_stop_rgba — карта заливок для
// цвета стопа (необязательный: нет экспорта — absent). Хуков GDI и user32 на M4a нет.
// Контекст — по адресу возврата: grphcs.dll → editor, прочие → help (без BeginPaint).
// Палитра — <каталог DLL>\themes\default\palette.json, читается в DtStart.
//
// SKIP-ONLY: меняются только аргументы цвета до отрисовки; у текста — cairo_save →
// исходная set_source_rgba(текст, та же альфа) → исходная show_glyphs → cairo_restore.
// Пиксели не пишутся, ничего не дорисовывается.
//
// В хуке: нет выделения памяти, блокировок, файлов, GetModuleHandle*; только Interlocked.
// DllMain и хуки g_lock не берут; своих потоков нет. Счётчики и диагностика — прямо в
// экспорте DtThemeStats (DATA, POD theme/stats.h), загрузчик читает его ReadProcessMemory.
#include <windows.h>
#include <intrin.h>
#include <string.h>

#include "core/color.h"
#include "core/dtstart.h"
#include "core/json.h"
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

// Константы cairo (cairo.h, стабильны с 1.0).
const int kCairoPatternSolid = 0;  // CAIRO_PATTERN_TYPE_SOLID
const int kCairoStatusSuccess = 0;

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
  };
  for (uint32_t k = 0; k < tstat::kHooks; ++k) {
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

  const uint64_t ticks = qpc() - q0;
  st.start_ms = st.qpc_freq != 0 ? static_cast<uint32_t>(ticks * 1000 / st.qpc_freq) : 0;
  st.start_code = rc;
  return rc;
}

}  // namespace

// DllMain — под loader lock: на attach только HINSTANCE, DisableThreadLibraryCalls и
// критическая секция. На detach с reserved == NULL без DtStop (журнал или хуки не пусты) —
// аварийный откат unpatch(kLoaderLock): без FreeLibrary, второго обхода и ожидания;
// ссылка на cairo.dll не освобождается (намеренная утечка). Затем закрыть защиту и удалить
// критическую секцию. g_lock не берётся; файлов нет.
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
      // GDI-объектов на M4a нет.
      release_cairo();
      close_guard();
    } else {
      rc = 1;
    }
  }
  LeaveCriticalSection(&g_lock);
  return rc;
}
