// SPDX-License-Identifier: MIT
// Нативный загрузчик темы и probe: cfgdark_x86.exe и cfgdark_x64.exe из одного исходника.
// Цель — только образ 1cv8.exe с видимым окном «Конфигуратор». До проверок образа, окна и
// битности процесс открывается только с PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;
// память цели (снимок модулей Toolhelp, заголовок модуля при выгрузке) читается только после
// них, права на запись — только после всех проверок. Операции над одним pid сериализует
// Local\cfgdark-op-<pid>. DLL — только соседний с загрузчиком файл с фиксированным именем;
// параметра --dll нет. Коды выхода — таблица docs/architecture.md, «Загрузчик».
// probe-dump вызывает DtDump probe и печатает снимок DtSnapshot как JSON в stdout.
// theme-stats читает экспорт темы DtThemeStats ReadProcessMemory, без удалённого потока.
// redraw (M5) перерисовывает окна цели механизмом R1–R5/R3x без DLL и без записи в процесс.
// probe-surface (v3) копирует пиксели одной поверхности по хешу (DtCaptureArm/DtCapture) в PNG,
// только для справки: файл — по пути пользователя, не в каталоге загрузчика.
#include <windows.h>
#include <tlhelp32.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "core/dtstart.h"
#include "core/hash.h"
#include "core/png.h"
#include "loader/surface_check.h"
#include "probe/snapshot.h"
#include "theme/stats.h"

namespace {

enum : int {
  kOk = 0,
  kUsage = 2,
  kNoTarget = 3,
  kAmbiguous = 4,
  kNotSettled = 5,
  kBitness = 6,
  kBadDll = 7,
  kAlready = 10,
  kWinApi = 11,
  kStartFailed = 12,
  kNotLoaded = 13,
  kStopFailed = 14,
  kStillLoaded = 15,
  kForeign = 16,
  kBusy = 17,
  kDumpFailed = 18,  // probe-dump / theme-stats: данные не получены или не прошли проверку
  kStartKept = 19,  // DtStart не завершён, модуль оставлен в процессе
  kRedrawIncomplete = 20,  // основная операция выполнена, перерисовка не завершена
  kSurfaceMissing = 21,    // probe-surface: поверхность не встретилась за --wait или больше захвата
};

#if defined(_M_X64)
const wchar_t kArch[] = L"x64";
const WORD kMachine = IMAGE_FILE_MACHINE_AMD64;
const int kArchIndex = 1;
#elif defined(_M_IX86)
const wchar_t kArch[] = L"x86";
const WORD kMachine = IMAGE_FILE_MACHINE_I386;
const int kArchIndex = 0;
#else
#error "loader: only x86 and x64"
#endif

enum Kind { kTheme = 0, kProbe = 1 };

// [вид][битность]: модули темы и probe любой битности.
const wchar_t* const kDllNames[2][2] = {
    {L"cfgdark_theme_x86.dll", L"cfgdark_theme_x64.dll"},
    {L"cfgdark_probe_x86.dll", L"cfgdark_probe_x64.dll"},
};
const wchar_t* const kKindText[2] = {L"тема", L"probe"};

const wchar_t kImageName[] = L"1cv8.exe";
const wchar_t kTitleWord[] = L"Конфигуратор";

const DWORD kSettleMs = 25000;  // окно и процесс живут не меньше; обхода нет
const DWORD kPollMs = 250;
const DWORD kLoadTimeoutMs = 15000;
const DWORD kStartTimeoutMs = 10000;
const DWORD kStopTimeoutMs = 5000;
const DWORD kFreeTimeoutMs = 10000;
const DWORD kDumpTimeoutMs = 5000;
const DWORD kMaxDllBytes = 16u << 20;

// Коды DtStart — core/dtstart.h (те же, что в theme/theme.cpp и probe/probe.cpp).
const DWORD kDtStartAlready = dt::kStartAlready;

// Права после всех проверок: удалённый поток, строка пути, чтение заголовка модуля.
const DWORD kWriteAccess = PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                           PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_OPERATION |
                           PROCESS_VM_READ | PROCESS_VM_WRITE | SYNCHRONIZE;

// ---------------------------------------------------------------------------
// Вывод

void write_text(DWORD std_handle, const wchar_t* text) {
  HANDLE h = GetStdHandle(std_handle);
  if (h == nullptr || h == INVALID_HANDLE_VALUE) return;
  DWORD len = static_cast<DWORD>(lstrlenW(text));
  DWORD mode, done;
  if (GetConsoleMode(h, &mode)) {
    WriteConsoleW(h, text, len, &done, nullptr);
    return;
  }
  // Перенаправленный вывод — UTF-8.
  char buf[4096];
  int n = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(len), buf, sizeof(buf), nullptr, nullptr);
  if (n > 0) WriteFile(h, buf, static_cast<DWORD>(n), &done, nullptr);
}

void vformat(wchar_t* buf, const wchar_t* fmt, va_list ap) {
  // wvsprintfW пишет не больше 1024 символов; буфер на 1025.
  buf[0] = 0;
  wvsprintfW(buf, fmt, ap);
  buf[1024] = 0;
}

void say(const wchar_t* fmt, ...) {
  wchar_t buf[1025];
  va_list ap;
  va_start(ap, fmt);
  vformat(buf, fmt, ap);
  va_end(ap);
  write_text(STD_OUTPUT_HANDLE, buf);
}

void warn(const wchar_t* fmt, ...) {
  wchar_t buf[1025];
  va_list ap;
  va_start(ap, fmt);
  vformat(buf, fmt, ap);
  va_end(ap);
  write_text(STD_ERROR_HANDLE, buf);
}

// Печатает причину отказа и возвращает код выхода.
int fail(int code, const wchar_t* fmt, ...) {
  wchar_t msg[1025];
  va_list ap;
  va_start(ap, fmt);
  vformat(msg, fmt, ap);
  va_end(ap);
  warn(L"отказ (%d): %s\n", code, msg);
  return code;
}

const wchar_t kUsageText[] =
    L"cfgdark — тёмная тема конфигуратора 1С\n"
    L"\n"
    L"Использование: cfgdark_<x86|x64> <команда> [параметры] [--pid N]\n"
    L"  load [--no-redraw]    загрузить тему в открытый конфигуратор, затем перерисовка\n"
    L"                        R1 (all) и R4 (webkit; нет WebKit.dll — R4 пропускается)\n"
    L"  unload [--no-redraw]  выгрузить тему, затем та же перерисовка R1 all + R4 webkit\n"
    L"  status        состояние: цель, битность, загружены ли тема и probe\n"
    L"  probe-load    загрузить диагностическую DLL\n"
    L"  probe-dump    снять данные probe: JSON в stdout, счётчики эпохи обнуляются\n"
    L"  probe-unload  выгрузить probe\n"
    L"  probe-surface <hash16> --out X:\\путь\\файл.png [--wait С] [--no-redraw]\n"
    L"                пиксели поверхности вне 8…48 с этим хешем (из ext_surfaces) в новый\n"
    L"                PNG, только для справки; R1 (all), ожидание до С с (по умолчанию 10,\n"
    L"                максимум 120); файл не в каталоге загрузчика; только x64\n"
    L"  theme-stats   счётчики темы: JSON в stdout, только чтение памяти\n"
    L"  redraw <list|R1|R2|R3|R3x|R4|R5> [--scope all|top|child|webkit] [--list]\n"
    L"                перерисовать окна цели, без DLL и записи в процесс; list — только\n"
    L"                перечень окон; область по умолчанию: R1, R2, R4 — all, R3 — top,\n"
    L"                R3x, R5 — webkit; --list — строка на окно (без заголовков)\n"
    L"  --no-redraw   load/unload без перерисовки (ни R1, ни R4), probe-surface без R1\n"
    L"  --pid N       выбрать процесс; все проверки цели остаются\n"
    L"\n"
    L"Цель — 1cv8.exe с видимым окном «Конфигуратор». Перед загрузкой загрузчик\n"
    L"сам наблюдает окно 25 с. DLL берётся только из каталога загрузчика.\n"
    L"Коды выхода: 0 успех, 2 использование, 3 нет цели, 4 цель неоднозначна,\n"
    L"5 окно не простояло 25 с (redraw: процессу меньше 25 с), 6 битность, 7 DLL,\n"
    L"10 уже загружено, 11 WinAPI,\n"
    L"12 DtStart вернул ошибку (DLL выгружена), 13 не загружено, 14 DtStop, 15 модуль остался,\n"
    L"16 чужой модуль, 17 над pid уже идёт операция другого загрузчика,\n"
    L"18 probe-dump: DtDump не завершился за 5 с, вернул ошибку или снимок не прошёл проверку;\n"
    L"   theme-stats: счётчики темы не прошли проверку; probe-surface: DtCaptureArm вернул\n"
    L"   ошибку, заголовок или хеш копии не прошли проверку,\n"
    L"19 DtStart не завершён, модуль оставлен в процессе (выгрузка — unload / probe-unload),\n"
    L"20 перерисовка не завершена (таймаут, не отвечает, окно не вернулось, переполнение\n"
    L"   перечня); основная операция load/unload выполнена, причина в stderr,\n"
    L"21 probe-surface: поверхность не встретилась за --wait или больше захвата.\n";

int usage() {
  write_text(STD_OUTPUT_HANDLE, kUsageText);
  return kUsage;
}

// ---------------------------------------------------------------------------
// Строки

bool eq(const wchar_t* a, const wchar_t* b) {
  return CompareStringOrdinal(a, -1, b, -1, FALSE) == CSTR_EQUAL;
}

bool ieq(const wchar_t* a, const wchar_t* b) {
  return CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL;
}

const wchar_t* base_name(const wchar_t* path) {
  const wchar_t* b = path;
  for (const wchar_t* p = path; *p; ++p) {
    if (*p == L'\\' || *p == L'/') b = p + 1;
  }
  return b;
}

// Копия с явным нулём; не влезло — пустая строка и ложь.
bool copy_str(wchar_t* dst, size_t cap, const wchar_t* src) {
  size_t i = 0;
  for (; src[i]; ++i) {
    if (i + 1 >= cap) {
      dst[0] = 0;
      return false;
    }
    dst[i] = src[i];
  }
  dst[i] = 0;
  return true;
}

bool parse_pid(const wchar_t* s, DWORD* out) {
  ULONGLONG v = 0;
  int n = 0;
  for (; s[n]; ++n) {
    if (n >= 10 || s[n] < L'0' || s[n] > L'9') return false;
    v = v * 10 + static_cast<ULONGLONG>(s[n] - L'0');
  }
  if (n == 0 || v == 0 || v > 0xFFFFFFFFull) return false;
  *out = static_cast<DWORD>(v);
  return true;
}

const wchar_t* machine_name(WORD m) {
  switch (m) {
    case IMAGE_FILE_MACHINE_I386: return L"x86";
    case IMAGE_FILE_MACHINE_AMD64: return L"x64";
    case IMAGE_FILE_MACHINE_ARM64: return L"arm64";
    default: return L"?";
  }
}

// ---------------------------------------------------------------------------
// Окно «Конфигуратор»

// Единственное правило заголовка (решение владельца 2026-11-22): подстрока «Конфигуратор»
// в любом месте. Формат 8.3.27: «<активное окно> - Конфигуратор - <конфигурация>», часть
// до слова меняется при переключении окон внутри 1С.
bool classify_title(const wchar_t* title, int len) {
  const int n = static_cast<int>(ARRAYSIZE(kTitleWord)) - 1;
  for (int i = 0; i + n <= len; ++i) {
    if (CompareStringOrdinal(title + i, n, kTitleWord, n, FALSE) == CSTR_EQUAL) return true;
  }
  return false;
}

// Видимое окно pid без владельца (верхний уровень обеспечивает вызывающий).
bool window_candidate(HWND hwnd, DWORD pid) {
  DWORD owner_pid = 0;
  GetWindowThreadProcessId(hwnd, &owner_pid);
  return owner_pid == pid && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == nullptr;
}

// Заголовок окна чужого процесса GetWindowTextW берёт без WM_GETTEXT; не печатается.
bool window_title_matches(HWND hwnd) {
  wchar_t title[256];
  int len = GetWindowTextW(hwnd, title, ARRAYSIZE(title));
  if (len < 0) len = 0;
  title[ARRAYSIZE(title) - 1] = 0;
  return classify_title(title, len);
}

struct WindowScan {
  DWORD pid;
  int visible;  // видимых окон верхнего уровня без владельца
  HWND match;   // первое из них со словом в заголовке или nullptr
};

BOOL CALLBACK scan_window(HWND hwnd, LPARAM lp) {
  WindowScan* s = reinterpret_cast<WindowScan*>(lp);
  if (!window_candidate(hwnd, s->pid)) return TRUE;
  ++s->visible;
  if (s->match == nullptr && window_title_matches(hwnd)) s->match = hwnd;
  return TRUE;
}

WindowScan scan_windows(DWORD pid) {
  WindowScan s = {pid, 0, nullptr};
  EnumWindows(scan_window, reinterpret_cast<LPARAM>(&s));
  return s;
}

// Наблюдение держится за окно, а не за текст заголовка: тот же HWND, тот же pid,
// верхний уровень, видимое, без владельца, слово по-прежнему в заголовке.
bool window_still_target(HWND hwnd, DWORD pid) {
  return hwnd != nullptr && IsWindow(hwnd) && GetAncestor(hwnd, GA_PARENT) == GetDesktopWindow() &&
         window_candidate(hwnd, pid) && window_title_matches(hwnd);
}

// ---------------------------------------------------------------------------
// Процесс-цель

struct Target {
  DWORD pid;
  HANDLE query;  // PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE — не запись
  FILETIME created;
  WORD machine;
  WindowScan win;
};

bool image_is_1cv8(HANDLE h) {
  wchar_t path[1024];
  DWORD size = ARRAYSIZE(path);
  if (!QueryFullProcessImageNameW(h, 0, path, &size) || size >= ARRAYSIZE(path)) return false;
  path[size] = 0;
  return ieq(base_name(path), kImageName);
}

bool process_machine(HANDLE h, WORD* out) {
  USHORT process = 0, native = 0;
  if (!IsWow64Process2(h, &process, &native)) return false;
  *out = process != IMAGE_FILE_MACHINE_UNKNOWN ? process : native;
  return true;
}

ULONGLONG process_age_ms(const FILETIME& created) {
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  ULARGE_INTEGER a, b;
  a.LowPart = created.dwLowDateTime;
  a.HighPart = created.dwHighDateTime;
  b.LowPart = now.dwLowDateTime;
  b.HighPart = now.dwHighDateTime;
  return b.QuadPart > a.QuadPart ? (b.QuadPart - a.QuadPart) / 10000 : 0;
}

enum Inspect { kInspOk, kInspGone, kInspDenied, kInspNotImage, kInspError };

// Только PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE.
Inspect inspect(DWORD pid, Target* t, DWORD* err) {
  ZeroMemory(t, sizeof(*t));
  t->pid = pid;
  *err = 0;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
  if (h == nullptr) {
    *err = GetLastError();
    if (*err == ERROR_INVALID_PARAMETER) return kInspGone;
    if (*err == ERROR_ACCESS_DENIED) return kInspDenied;
    return kInspError;
  }
  if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
    CloseHandle(h);
    return kInspGone;
  }
  if (!image_is_1cv8(h)) {
    CloseHandle(h);
    return kInspNotImage;
  }
  FILETIME exit_time, kernel_time, user_time;
  if (!GetProcessTimes(h, &t->created, &exit_time, &kernel_time, &user_time) ||
      !process_machine(h, &t->machine)) {
    *err = GetLastError();
    CloseHandle(h);
    return kInspError;
  }
  t->win = scan_windows(pid);
  t->query = h;
  return kInspOk;
}

void close_target(Target* t) {
  if (t->query != nullptr) CloseHandle(t->query);
  t->query = nullptr;
}

// Цель: 1cv8.exe с видимым окном «Конфигуратор». Без --pid несколько целей — отказ.
int select_target(DWORD want, Target* out) {
  DWORD err = 0;
  ZeroMemory(out, sizeof(*out));
  if (want != 0) {
    switch (inspect(want, out, &err)) {
      case kInspGone: return fail(kNoTarget, L"процесса %lu нет", want);
      case kInspDenied: return fail(kWinApi, L"нет доступа к сведениям процесса %lu (ошибка %lu)", want, err);
      case kInspError: return fail(kWinApi, L"сведения процесса %lu: ошибка %lu", want, err);
      case kInspNotImage: return fail(kNoTarget, L"процесс %lu — не %s", want, kImageName);
      case kInspOk: break;
    }
    if (out->win.match == nullptr) {
      close_target(out);
      return fail(kNoTarget, L"у процесса %lu нет видимого окна «Конфигуратор»", want);
    }
    return kOk;
  }

  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return fail(kWinApi, L"снимок процессов: ошибка %lu", GetLastError());
  int found = 0;
  wchar_t pids[256];
  pids[0] = 0;
  PROCESSENTRY32W pe;
  pe.dwSize = sizeof(pe);
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
    if (!ieq(pe.szExeFile, kImageName)) continue;
    Target t;
    Inspect r = inspect(pe.th32ProcessID, &t, &err);
    if (r == kInspDenied || r == kInspError) {
      warn(L"pid %lu: сведения недоступны (ошибка %lu), пропущен\n", pe.th32ProcessID, err);
      continue;
    }
    if (r != kInspOk) continue;
    if (t.win.match == nullptr) {
      close_target(&t);
      continue;
    }
    if (found == 0) {
      *out = t;
    } else {
      close_target(&t);
    }
    int len = lstrlenW(pids);
    if (len < 200) wsprintfW(pids + len, found == 0 ? L"%lu" : L", %lu", pe.th32ProcessID);
    ++found;
  }
  CloseHandle(snap);
  if (found == 0) return fail(kNoTarget, L"нет %s с видимым окном «Конфигуратор»", kImageName);
  if (found > 1) {
    close_target(out);
    return fail(kAmbiguous, L"подходящих процессов %d (pid %s), укажите --pid", found, pids);
  }
  return kOk;
}

int check_bitness(const Target& t) {
  if (t.machine != kMachine) {
    return fail(kBitness, L"битность pid %lu — %s, загрузчика — %s", t.pid, machine_name(t.machine), kArch);
  }
  return kOk;
}

// Наблюдение: то же окно «Конфигуратор» подходит на каждом опросе 25 с подряд, процесс жив,
// в конце возраст процесса не меньше 25 с.
int observe(const Target& t) {
  say(L"pid %lu: наблюдаю окно «Конфигуратор» %lu с…\n", t.pid, kSettleMs / 1000);
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    if (WaitForSingleObject(t.query, 0) == WAIT_OBJECT_0) {
      return fail(kNotSettled, L"pid %lu завершился во время наблюдения", t.pid);
    }
    if (!window_still_target(t.win.match, t.pid)) {
      return fail(kNotSettled, L"окно «Конфигуратор» pid %lu пропало до 25 с", t.pid);
    }
    if (GetTickCount64() - start >= kSettleMs) break;
    Sleep(kPollMs);
  }
  if (process_age_ms(t.created) < kSettleMs) {
    return fail(kNotSettled, L"возраст pid %lu меньше 25 с", t.pid);
  }
  return kOk;
}

// Повторно после OpenProcess: тот же образ и то же время создания.
int open_checked(const Target& t, DWORD access, HANDLE* out) {
  *out = nullptr;
  HANDLE h = OpenProcess(access, FALSE, t.pid);
  if (h == nullptr) return fail(kWinApi, L"OpenProcess pid %lu: ошибка %lu", t.pid, GetLastError());
  FILETIME created, exit_time, kernel_time, user_time;
  if (!image_is_1cv8(h) || !GetProcessTimes(h, &created, &exit_time, &kernel_time, &user_time) ||
      CompareFileTime(&created, &t.created) != 0 || WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
    CloseHandle(h);
    return fail(kNoTarget, L"pid %lu сменился между проверками", t.pid);
  }
  *out = h;
  return kOk;
}

int open_for_write(const Target& t, HANDLE* out) { return open_checked(t, kWriteAccess, out); }

// theme-stats: только чтение памяти, без прав на запись и удалённый поток.
int open_for_read(const Target& t, HANDLE* out) {
  return open_checked(t, PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ | SYNCHRONIZE, out);
}

// ---------------------------------------------------------------------------
// Файл DLL: соседний с загрузчиком, фиксированное имя, Machine и экспорты из файла

struct FileView {
  const BYTE* data;
  DWORD size;
};

bool view_range(const FileView& v, DWORD off, DWORD len) {
  return off <= v.size && len <= v.size - off;
}

// Заголовки PE (IMAGE_NT_HEADERS своей разрядности); Machine проверяет вызывающий.
const IMAGE_NT_HEADERS* nt_headers(const FileView& v) {
  if (!view_range(v, 0, sizeof(IMAGE_DOS_HEADER))) return nullptr;
  const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(v.data);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return nullptr;
  DWORD off = static_cast<DWORD>(dos->e_lfanew);
  if (!view_range(v, off, sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER))) return nullptr;
  const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(v.data + off);
  if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
  return nt;
}

struct Sections {
  const IMAGE_SECTION_HEADER* sec;
  WORD count;
  DWORD size_of_headers;
};

// RVA → смещение в файле; chars — атрибуты секции (0 для заголовков).
bool rva_to_off(const FileView& v, const Sections& s, DWORD rva, DWORD len, DWORD* off, DWORD* chars) {
  if (rva < s.size_of_headers) {
    if (len > s.size_of_headers - rva || !view_range(v, rva, len)) return false;
    *off = rva;
    if (chars) *chars = 0;
    return true;
  }
  for (WORD i = 0; i < s.count; ++i) {
    const IMAGE_SECTION_HEADER& h = s.sec[i];
    if (rva < h.VirtualAddress || rva - h.VirtualAddress >= h.SizeOfRawData) continue;
    DWORD in = rva - h.VirtualAddress;
    if (len > h.SizeOfRawData - in) return false;
    DWORD o = h.PointerToRawData + in;
    if (o < h.PointerToRawData || !view_range(v, o, len)) return false;
    *off = o;
    if (chars) *chars = h.Characteristics;
    return true;
  }
  return false;
}

// Секция, целиком содержащая [rva, rva + len) по виртуальному размеру (данные .bss
// в файле не лежат, поэтому rva_to_off для них не годится).
bool rva_section(const Sections& s, DWORD rva, DWORD len, DWORD* chars) {
  for (WORD i = 0; i < s.count; ++i) {
    const IMAGE_SECTION_HEADER& h = s.sec[i];
    DWORD vs = h.Misc.VirtualSize != 0 ? h.Misc.VirtualSize : h.SizeOfRawData;
    if (rva < h.VirtualAddress || rva - h.VirtualAddress >= vs) continue;
    if (len > vs - (rva - h.VirtualAddress)) return false;
    *chars = h.Characteristics;
    return true;
  }
  return false;
}

bool ascii_eq(const FileView& v, DWORD off, const char* want) {
  for (DWORD i = 0;; ++i) {
    if (off + i < off || off + i >= v.size) return false;
    char c = static_cast<char>(v.data[off + i]);
    if (c != want[i]) return false;
    if (c == 0) return true;
  }
}

enum DllStatus {
  kDllOk,
  kDllExePath,
  kDllMissing,
  kDllOpen,
  kDllPath,
  kDllSize,
  kDllRead,
  kDllMachine,
  kDllBad,
  kDllNoExport,
  kDllNoProbeExport,
  kDllNoThemeExport,
  kDllNoCaptureExport,
};

const wchar_t* dll_status_text(DllStatus s) {
  switch (s) {
    case kDllOk: return L"готова";
    case kDllExePath: return L"путь загрузчика не разобран (не локальный диск или длиннее MAX_PATH)";
    case kDllMissing: return L"нет файла рядом с загрузчиком";
    case kDllOpen: return L"файл не открыт на чтение (занят записью?)";
    case kDllPath: return L"путь после разрешения ссылок не совпал с каталогом загрузчика";
    case kDllSize: return L"неверный размер файла";
    case kDllRead: return L"ошибка чтения файла";
    case kDllMachine: return L"Machine не совпадает с битностью загрузчика";
    case kDllBad: return L"файл не PE-DLL или повреждён";
    case kDllNoExport: return L"нет экспортов DtStart/DtStop";
    case kDllNoProbeExport: return L"нет экспортов probe DtDump/DtSnapshot";
    case kDllNoThemeExport: return L"нет экспорта темы DtThemeStats";
    case kDllNoCaptureExport: return L"нет экспортов probe DtCaptureArm/DtCapture (probe до v3)";
  }
  return L"?";
}

struct DllImage {
  wchar_t path[MAX_PATH];  // нормализованный полный путь «X:\…»
  HANDLE file;             // открыт без общего доступа на запись до конца операции
  DWORD rva_start;
  DWORD rva_stop;
  DWORD rva_dump;      // только probe
  DWORD rva_snapshot;  // только probe: DtSnapshot (DATA)
  DWORD rva_stats;     // только тема: DtThemeStats (DATA)
  DWORD rva_cap_arm;   // только probe: DtCaptureArm (нужен только probe-surface)
  DWORD rva_capture;   // только probe: DtCapture (DATA, нужен только probe-surface)
  DWORD time_stamp;
  DWORD size_of_image;
};

DllStatus parse_dll(Kind kind, const FileView& v, DllImage* out) {
  const IMAGE_NT_HEADERS* nt = nt_headers(v);
  if (nt == nullptr) return kDllBad;
  const IMAGE_FILE_HEADER& fh = nt->FileHeader;
  if (fh.Machine != kMachine) return kDllMachine;
  if (!(fh.Characteristics & IMAGE_FILE_DLL)) return kDllBad;
  DWORD opt_off = static_cast<DWORD>(reinterpret_cast<const BYTE*>(&nt->OptionalHeader) - v.data);
  if (fh.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER) || !view_range(v, opt_off, fh.SizeOfOptionalHeader)) {
    return kDllBad;
  }
  const IMAGE_OPTIONAL_HEADER& oh = nt->OptionalHeader;
  if (oh.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC) return kDllMachine;
  if (oh.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT) return kDllNoExport;

  DWORD sec_off = opt_off + fh.SizeOfOptionalHeader;
  DWORD sec_len = static_cast<DWORD>(fh.NumberOfSections) * static_cast<DWORD>(sizeof(IMAGE_SECTION_HEADER));
  if (fh.NumberOfSections == 0 || !view_range(v, sec_off, sec_len)) return kDllBad;
  Sections s = {reinterpret_cast<const IMAGE_SECTION_HEADER*>(v.data + sec_off), fh.NumberOfSections,
                oh.SizeOfHeaders};

  const IMAGE_DATA_DIRECTORY& ed = oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (ed.VirtualAddress == 0 || ed.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) return kDllNoExport;
  DWORD off = 0;
  if (!rva_to_off(v, s, ed.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY), &off, nullptr)) return kDllBad;
  const IMAGE_EXPORT_DIRECTORY* ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(v.data + off);
  DWORD nfun = ex->NumberOfFunctions;
  DWORD nname = ex->NumberOfNames;
  if (nfun == 0 || nfun > 65536 || nname > nfun) return kDllBad;
  DWORD off_fun = 0, off_name = 0, off_ord = 0;
  if (!rva_to_off(v, s, ex->AddressOfFunctions, nfun * 4, &off_fun, nullptr)) return kDllBad;
  if (nname != 0 && (!rva_to_off(v, s, ex->AddressOfNames, nname * 4, &off_name, nullptr) ||
                     !rva_to_off(v, s, ex->AddressOfNameOrdinals, nname * 2, &off_ord, nullptr))) {
    return kDllBad;
  }
  const DWORD* funs = reinterpret_cast<const DWORD*>(v.data + off_fun);
  const DWORD* names = reinterpret_cast<const DWORD*>(v.data + off_name);
  const WORD* ords = reinterpret_cast<const WORD*>(v.data + off_ord);

  DWORD rva_start = 0, rva_stop = 0, rva_dump = 0, rva_snapshot = 0, rva_stats = 0, rva_cap_arm = 0, rva_capture = 0;
  for (DWORD i = 0; i < nname; ++i) {
    DWORD name_off = 0;
    if (!rva_to_off(v, s, names[i], 1, &name_off, nullptr)) return kDllBad;
    DWORD* slot = nullptr;
    bool data = false;
    DWORD need = 0;  // размер данных DATA-экспорта
    if (ascii_eq(v, name_off, "DtStart")) {
      slot = &rva_start;
    } else if (ascii_eq(v, name_off, "DtStop")) {
      slot = &rva_stop;
    } else if (kind == kProbe && ascii_eq(v, name_off, "DtDump")) {
      slot = &rva_dump;
    } else if (kind == kProbe && ascii_eq(v, name_off, "DtSnapshot")) {
      slot = &rva_snapshot;
      data = true;
      need = static_cast<DWORD>(sizeof(dt::snap::ProbeSnapshot));
    } else if (kind == kProbe && ascii_eq(v, name_off, "DtCaptureArm")) {
      slot = &rva_cap_arm;
    } else if (kind == kProbe && ascii_eq(v, name_off, "DtCapture")) {
      slot = &rva_capture;
      data = true;
      need = static_cast<DWORD>(sizeof(dt::snap::Capture));
    } else if (kind == kTheme && ascii_eq(v, name_off, "DtThemeStats")) {
      slot = &rva_stats;
      data = true;
      need = static_cast<DWORD>(sizeof(dt::tstat::ThemeStats));
    } else {
      continue;
    }
    if (ords[i] >= nfun) return kDllBad;
    DWORD fr = funs[ords[i]];
    if (fr == 0 || fr >= oh.SizeOfImage) return kDllBad;
    if (fr >= ed.VirtualAddress && fr - ed.VirtualAddress < ed.Size) return kDllBad;  // форвардер
    if (data) {
      // Снимок или захват probe, счётчики темы: целиком в образе, в неисполняемой секции с записью.
      DWORD chars = 0;
      if (need > oh.SizeOfImage - fr || !rva_section(s, fr, need, &chars) || (chars & IMAGE_SCN_MEM_EXECUTE) ||
          !(chars & IMAGE_SCN_MEM_WRITE)) {
        return kDllBad;
      }
    } else {
      DWORD fo = 0, chars = 0;
      if (!rva_to_off(v, s, fr, 1, &fo, &chars) || !(chars & IMAGE_SCN_MEM_EXECUTE)) return kDllBad;
    }
    *slot = fr;
  }
  if (rva_start == 0 || rva_stop == 0) return kDllNoExport;
  if (kind == kProbe && (rva_dump == 0 || rva_snapshot == 0)) return kDllNoProbeExport;
  if (kind == kTheme && rva_stats == 0) return kDllNoThemeExport;
  out->rva_start = rva_start;
  out->rva_stop = rva_stop;
  out->rva_dump = rva_dump;
  out->rva_snapshot = rva_snapshot;
  out->rva_stats = rva_stats;
  out->rva_cap_arm = rva_cap_arm;
  out->rva_capture = rva_capture;
  out->time_stamp = fh.TimeDateStamp;
  out->size_of_image = oh.SizeOfImage;
  return kDllOk;
}

// Полный путь после разрешения ссылок; только локальный «X:\…» короче MAX_PATH.
bool final_path(HANDLE h, wchar_t* out) {
  wchar_t buf[MAX_PATH + 8];
  DWORD n = GetFinalPathNameByHandleW(h, buf, ARRAYSIZE(buf), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (n == 0 || n >= ARRAYSIZE(buf)) return false;
  buf[n] = 0;
  const wchar_t* p = buf;
  if (p[0] == L'\\' && p[1] == L'\\' && p[2] == L'?' && p[3] == L'\\') p += 4;
  bool letter = (p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z');
  if (!letter || p[1] != L':' || p[2] != L'\\') return false;  // UNC и прочие формы — отказ
  return copy_str(out, MAX_PATH, p);
}

void close_dll(DllImage* d) {
  if (d->file != INVALID_HANDLE_VALUE) CloseHandle(d->file);
  d->file = INVALID_HANDLE_VALUE;
}

DllStatus open_dll(Kind kind, DllImage* out) {
  ZeroMemory(out, sizeof(*out));
  out->file = INVALID_HANDLE_VALUE;

  wchar_t exe[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return kDllExePath;
  HANDLE eh = CreateFileW(exe, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (eh == INVALID_HANDLE_VALUE) return kDllExePath;
  wchar_t expect[MAX_PATH];
  bool ok = final_path(eh, expect);
  CloseHandle(eh);
  if (!ok) return kDllExePath;
  wchar_t* dir_end = const_cast<wchar_t*>(base_name(expect));
  *dir_end = 0;
  size_t dir_len = static_cast<size_t>(dir_end - expect);
  if (!copy_str(dir_end, MAX_PATH - dir_len, kDllNames[kind][kArchIndex])) return kDllExePath;

  HANDLE fh = CreateFileW(expect, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (fh == INVALID_HANDLE_VALUE) {
    DWORD e = GetLastError();
    return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? kDllMissing : kDllOpen;
  }
  out->file = fh;
  // Файл-ссылка ведёт в другой каталог — отказ.
  if (!final_path(fh, out->path) || !ieq(out->path, expect)) {
    close_dll(out);
    return kDllPath;
  }

  LARGE_INTEGER size;
  if (!GetFileSizeEx(fh, &size) || size.QuadPart < 512 || size.QuadPart > kMaxDllBytes) {
    close_dll(out);
    return kDllSize;
  }
  DWORD bytes = static_cast<DWORD>(size.QuadPart);
  BYTE* data = static_cast<BYTE*>(HeapAlloc(GetProcessHeap(), 0, bytes));
  if (data == nullptr) {
    close_dll(out);
    return kDllRead;
  }
  DWORD got = 0;
  while (got < bytes) {
    DWORD chunk = 0;
    if (!ReadFile(fh, data + got, bytes - got, &chunk, nullptr) || chunk == 0) break;
    got += chunk;
  }
  DllStatus st = kDllRead;
  if (got == bytes) {
    FileView v = {data, bytes};
    st = parse_dll(kind, v, out);
  }
  HeapFree(GetProcessHeap(), 0, data);
  if (st != kDllOk) close_dll(out);
  return st;
}

// ---------------------------------------------------------------------------
// Модули цели (снимок Toolhelp — только чтение)

typedef bool (*ModuleFn)(void* ctx, const MODULEENTRY32W& me);  // ложь — прервать обход

bool walk_modules(DWORD pid, ModuleFn fn, void* ctx, DWORD* err) {
  HANDLE snap = INVALID_HANDLE_VALUE;
  DWORD e = 0;
  for (int i = 0; i < 8; ++i) {
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap != INVALID_HANDLE_VALUE) break;
    e = GetLastError();
    if (e != ERROR_BAD_LENGTH) break;
  }
  if (snap == INVALID_HANDLE_VALUE) {
    *err = e;
    return false;
  }
  MODULEENTRY32W me;
  me.dwSize = sizeof(me);
  for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
    me.szModule[ARRAYSIZE(me.szModule) - 1] = 0;
    me.szExePath[ARRAYSIZE(me.szExePath) - 1] = 0;
    if (!fn(ctx, me)) break;
  }
  CloseHandle(snap);
  return true;
}

struct OurModules {
  const wchar_t* expect[2];  // ожидаемый полный путь по виду (nullptr — не сверять)
  bool any[2];               // модуль с нашим именем любой битности
  bool ours[2];              // полный путь совпал с ожидаемым
  bool foreign[2];           // имя наше, путь другой
  BYTE* base[2];
};

bool collect_ours(void* ctx, const MODULEENTRY32W& me) {
  OurModules* m = static_cast<OurModules*>(ctx);
  for (int k = 0; k < 2; ++k) {
    for (int a = 0; a < 2; ++a) {
      if (!ieq(me.szModule, kDllNames[k][a])) continue;
      m->any[k] = true;
      if (m->expect[k] != nullptr && ieq(me.szExePath, m->expect[k])) {
        m->ours[k] = true;
        m->base[k] = me.modBaseAddr;
      } else {
        m->foreign[k] = true;
      }
    }
  }
  return true;
}

bool scan_our_modules(DWORD pid, const wchar_t* expect_theme, const wchar_t* expect_probe, OurModules* m,
                      DWORD* err) {
  ZeroMemory(m, sizeof(*m));
  m->expect[kTheme] = expect_theme;
  m->expect[kProbe] = expect_probe;
  return walk_modules(pid, collect_ours, m, err);
}

struct SysLookup {
  const wchar_t* name;
  BYTE* base;
};

bool find_sys(void* ctx, const MODULEENTRY32W& me) {
  SysLookup* s = static_cast<SysLookup*>(ctx);
  if (!ieq(me.szModule, s->name)) return true;
  s->base = me.modBaseAddr;
  return false;
}

// Адрес функции kernel32 (LoadLibraryW, FreeLibrary) в цели той же битности:
// смещение в модуле-владельце у себя + база того же модуля в цели по снимку.
bool remote_kernel_proc(DWORD pid, const char* proc, void** out, DWORD* err) {
  *err = 0;
  HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
  FARPROC fp = k32 != nullptr ? GetProcAddress(k32, proc) : nullptr;
  HMODULE owner = nullptr;
  wchar_t path[MAX_PATH];
  if (fp == nullptr ||
      !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(fp), &owner) ||
      GetModuleFileNameW(owner, path, MAX_PATH) == 0) {
    *err = GetLastError();
    return false;
  }
  path[MAX_PATH - 1] = 0;
  SysLookup s = {base_name(path), nullptr};
  if (!walk_modules(pid, find_sys, &s, err)) return false;
  if (s.base == nullptr) {
    *err = ERROR_MOD_NOT_FOUND;
    return false;
  }
  *out = s.base + (reinterpret_cast<BYTE*>(fp) - reinterpret_cast<BYTE*>(owner));
  return true;
}

// ---------------------------------------------------------------------------
// Защита от повторной загрузки: Local\cfgdark-<pid>, общий для темы и probe

enum Guard { kGuardAbsent, kGuardPresent, kGuardError };

Guard guard_state(DWORD pid, DWORD* err) {
  wchar_t name[64];
  wsprintfW(name, L"Local\\cfgdark-%lu", pid);
  HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, name);
  if (h != nullptr) {
    CloseHandle(h);
    return kGuardPresent;
  }
  DWORD e = GetLastError();
  if (e == ERROR_FILE_NOT_FOUND) return kGuardAbsent;
  // Нет доступа или имя занято объектом другого типа — считаем, что занято.
  if (e == ERROR_ACCESS_DENIED || e == ERROR_INVALID_HANDLE) return kGuardPresent;
  *err = e;
  return kGuardError;
}

const wchar_t* guard_text(Guard g) {
  switch (g) {
    case kGuardPresent: return L"есть";
    case kGuardAbsent: return L"нет";
    default: return L"не прочитан";
  }
}

// ---------------------------------------------------------------------------
// Блокировка операции: Local\cfgdark-op-<pid>. Создаёт и держит только загрузчик —
// load/unload/probe-load/probe-unload над одним pid не идут одновременно. Берётся после
// проверки битности и до первой проверки модулей, держится всю команду. Решение — по
// захвату, не по ERROR_ALREADY_EXISTS. status её не открывает.

int acquire_op_lock(DWORD pid, HANDLE* out) {
  *out = nullptr;
  wchar_t name[64];
  wsprintfW(name, L"Local\\cfgdark-op-%lu", pid);
  HANDLE h = CreateMutexW(nullptr, FALSE, name);
  if (h == nullptr) {
    DWORD e = GetLastError();
    // Нет доступа или имя занято объектом другого типа — считаем, что занято.
    if (e == ERROR_ACCESS_DENIED || e == ERROR_INVALID_HANDLE) {
      return fail(kBusy, L"блокировка операции над pid %lu недоступна (ошибка %lu)", pid, e);
    }
    return fail(kWinApi, L"блокировка операции над pid %lu: ошибка %lu", pid, e);
  }
  DWORD w = WaitForSingleObject(h, 0);
  if (w == WAIT_TIMEOUT) {
    CloseHandle(h);
    return fail(kBusy, L"над pid %lu уже идёт операция другого загрузчика", pid);
  }
  if (w == WAIT_ABANDONED) {
    // Захвачена: прежний владелец завершился, не освободив. Все проверки идут дальше под ней.
    warn(L"предупреждение: предыдущая операция над pid %lu прервана; состояние проверяется заново\n", pid);
  } else if (w != WAIT_OBJECT_0) {
    DWORD e = GetLastError();
    CloseHandle(h);
    return fail(kWinApi, L"блокировка операции над pid %lu: ошибка ожидания %lu", pid, e);
  }
  *out = h;
  return kOk;
}

void release_op_lock(HANDLE* h) {
  if (*h == nullptr) return;
  ReleaseMutex(*h);
  CloseHandle(*h);
  *h = nullptr;
}

// Проверка 5: в процессе нет темы и probe любой битности.
int check_not_loaded(const Target& t) {
  DWORD err = 0;
  Guard g = guard_state(t.pid, &err);
  if (g == kGuardError) return fail(kWinApi, L"объект активности pid %lu: ошибка %lu", t.pid, err);
  if (g == kGuardPresent) return fail(kAlready, L"в pid %lu уже активна тема или probe", t.pid);
  OurModules m;
  if (!scan_our_modules(t.pid, nullptr, nullptr, &m, &err)) {
    return fail(kWinApi, L"снимок модулей pid %lu: ошибка %lu", t.pid, err);
  }
  if (m.any[kTheme]) return fail(kAlready, L"в pid %lu уже есть модуль темы", t.pid);
  if (m.any[kProbe]) return fail(kAlready, L"в pid %lu уже есть модуль probe", t.pid);
  return kOk;
}

// ---------------------------------------------------------------------------
// Удалённые вызовы

enum CallResult { kCallOk, kCallTimeout, kCallError };

CallResult remote_call(HANDLE proc, void* fn, void* arg, DWORD timeout, DWORD* code, DWORD* err) {
  *code = 0;
  *err = 0;
  HANDLE th = CreateRemoteThread(proc, nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(fn), arg, 0, nullptr);
  if (th == nullptr) {
    *err = GetLastError();
    return kCallError;
  }
  DWORD w = WaitForSingleObject(th, timeout);
  if (w != WAIT_OBJECT_0) {
    // Поток мог остаться внутри модуля — вызывающий ничего не освобождает.
    *err = w == WAIT_TIMEOUT ? static_cast<DWORD>(WAIT_TIMEOUT) : GetLastError();
    CloseHandle(th);
    return kCallTimeout;
  }
  if (!GetExitCodeThread(th, code)) {
    *err = GetLastError();
    CloseHandle(th);
    return kCallError;
  }
  CloseHandle(th);
  return kCallOk;
}

// Заголовок модуля в памяти совпадает с файлом: Machine, TimeDateStamp, SizeOfImage.
bool headers_match(HANDLE proc, BYTE* base, const DllImage& dll) {
  BYTE buf[4096];
  SIZE_T got = 0;
  if (!ReadProcessMemory(proc, base, buf, sizeof(buf), &got) || got != sizeof(buf)) return false;
  FileView v = {buf, static_cast<DWORD>(got)};
  const IMAGE_NT_HEADERS* nt = nt_headers(v);
  if (nt == nullptr ||
      !view_range(v, static_cast<DWORD>(reinterpret_cast<const BYTE*>(nt) - buf), sizeof(IMAGE_NT_HEADERS))) {
    return false;
  }
  return nt->FileHeader.Machine == kMachine && nt->FileHeader.TimeDateStamp == dll.time_stamp &&
         nt->OptionalHeader.SizeOfImage == dll.size_of_image;
}

bool find_own_module(DWORD pid, Kind kind, const DllImage& dll, BYTE** base, DWORD* err) {
  OurModules m;
  if (!scan_our_modules(pid, kind == kTheme ? dll.path : nullptr, kind == kProbe ? dll.path : nullptr, &m, err)) {
    return false;
  }
  *base = m.ours[kind] ? m.base[kind] : nullptr;
  return true;
}

// FreeLibrary удалённым потоком и проверка, что модуль ушёл.
int free_module(HANDLE proc, DWORD pid, Kind kind, const DllImage& dll, BYTE* base) {
  void* free_fn = nullptr;
  DWORD err = 0, code = 0;
  if (!remote_kernel_proc(pid, "FreeLibrary", &free_fn, &err)) {
    return fail(kWinApi, L"адрес FreeLibrary в pid %lu: ошибка %lu", pid, err);
  }
  CallResult r = remote_call(proc, free_fn, base, kFreeTimeoutMs, &code, &err);
  if (r == kCallTimeout) {
    return fail(kWinApi, L"FreeLibrary в pid %lu не завершился за %lu с", pid, kFreeTimeoutMs / 1000);
  }
  if (r == kCallError) return fail(kWinApi, L"поток FreeLibrary в pid %lu: ошибка %lu", pid, err);
  BYTE* left = nullptr;
  if (!find_own_module(pid, kind, dll, &left, &err)) {
    return fail(kWinApi, L"снимок модулей pid %lu после FreeLibrary: ошибка %lu", pid, err);
  }
  if (left != nullptr) return fail(kStillLoaded, L"%s осталась в pid %lu после FreeLibrary", kKindText[kind], pid);
  return kOk;
}

// ---------------------------------------------------------------------------
// Перерисовка (M5): R1–R5 и R3x только окнам целевого pid. Без широковещания, PostMessage и
// SendNotifyMessage; сообщения — только скалярные (lParam без указателей) через
// SendMessageTimeoutW, 1000 мс на сообщение, 10 с на команду. Процесс на запись не открывается.
// Сначала снимок окон, потом действия сверху вниз; перед каждым действием окно перепроверяется
// (IsWindow и тот же pid). Первый таймаут или зависшее окно верхнего уровня — дальше ничего не
// шлём, код 20. Заголовки окон не читаются и не печатаются.

enum Mech { kMechList, kMechR1, kMechR2, kMechR3, kMechR3x, kMechR4, kMechR5, kMechCount };
const wchar_t* const kMechNames[kMechCount] = {L"list", L"R1", L"R2", L"R3", L"R3x", L"R4", L"R5"};

enum Scope { kScopeAll, kScopeTop, kScopeChild, kScopeWebkit, kScopeCount };
const wchar_t* const kScopeNames[kScopeCount] = {L"all", L"top", L"child", L"webkit"};
// Область по умолчанию: list, R1, R2, R4 — all; R3 — top; R3x, R5 — webkit.
const int kMechScope[kMechCount] = {kScopeAll, kScopeAll, kScopeAll, kScopeTop, kScopeWebkit, kScopeAll, kScopeWebkit};

const DWORD kMsgTimeoutMs = 1000;     // одно сообщение
const DWORD kRedrawBudgetMs = 10000;  // вся перерисовка
const DWORD kRespondTimeoutMs = 2000;  // WM_NULL окну «Конфигуратор» после действий
const DWORD kRestorePollMs = 1000;     // R5: ожидание возврата размера
const DWORD kRestoreStepMs = 20;
const int kMaxWins = 1024;
const int kMaxMods = 1024;
const wchar_t kWebKitName[] = L"WebKit.dll";

enum : DWORD {
  kWfVisible = 1,
  kWfChild = 2,  // стиль WS_CHILD
  kWfZoomed = 4,
  kWfIconic = 8,
  kWfLayered = 16,
  kWfWebkit = 32,  // GWLP_HINSTANCE в образе WebKit.dll цели
  kWfTarget = 64,
};

enum WinResult : BYTE {
  kResTarget,      // цель, действие ещё не выполнялось (list)
  kResOutOfScope,  // не цель
  kResDone,
  kResGone,
  kResIconic,
  kResZoomed,
  kResTimeout,
  kResNotRestored,
  kResError,
  kResNotSent,  // после таймаута, зависшего окна или исчерпания 10 с
};
const wchar_t* const kResNames[] = {L"target",         L"out_of_scope", L"done",         L"gone",  L"skipped_iconic",
                                    L"skipped_zoomed", L"timeout",      L"not_restored", L"error", L"not_sent"};

struct WinEntry {
  HWND hwnd;
  int depth;  // 0 — верхний уровень
  DWORD flags;
  BYTE result;
  LONG w, h;  // R5: исходный размер окна (GetWindowRect в DPI-контексте окна)
};

// Перечень — статический, одна команда на процесс загрузчика.
WinEntry g_wins[kMaxWins];
int g_nwins = 0;
bool g_wins_overflow = false;

struct ModRange {
  BYTE* base;
  DWORD size;
  wchar_t name[65];  // basename, не длиннее 64
};
ModRange g_mods[kMaxMods];
int g_nmods = 0;

struct ModScan {
  bool table;  // заполнять g_mods (только --list)
  bool webkit;
  BYTE* wk_base;
  DWORD wk_size;
};

bool collect_mods(void* ctx, const MODULEENTRY32W& me) {
  ModScan* s = static_cast<ModScan*>(ctx);
  if (!s->webkit && ieq(me.szModule, kWebKitName)) {
    s->webkit = true;
    s->wk_base = me.modBaseAddr;
    s->wk_size = me.modBaseSize;
  }
  if (s->table && g_nmods < kMaxMods) {
    ModRange& m = g_mods[g_nmods++];
    m.base = me.modBaseAddr;
    m.size = me.modBaseSize;
    int i = 0;
    for (; i < 64 && me.szModule[i]; ++i) m.name[i] = me.szModule[i];
    m.name[i] = 0;
  }
  return true;
}

bool in_range(const void* p, const BYTE* base, DWORD size) {
  const BYTE* b = static_cast<const BYTE*>(p);
  return base != nullptr && b >= base && static_cast<SIZE_T>(b - base) < size;
}

const wchar_t* module_of(HWND h) {
  const void* hi = reinterpret_cast<const void*>(GetWindowLongPtrW(h, GWLP_HINSTANCE));
  for (int i = 0; i < g_nmods; ++i) {
    if (in_range(hi, g_mods[i].base, g_mods[i].size)) return g_mods[i].name;
  }
  return L"?";
}

bool window_alive(HWND h, DWORD pid) {
  if (h == nullptr || !IsWindow(h)) return false;
  DWORD p = 0;
  GetWindowThreadProcessId(h, &p);
  return p == pid;
}

// --- снимок окон

struct WinEnum {
  DWORD pid;
  HWND root;
  HWND desktop;
};

bool push_window(HWND h, int depth) {
  if (g_nwins >= kMaxWins) {
    g_wins_overflow = true;
    return false;
  }
  WinEntry& e = g_wins[g_nwins++];
  e.hwnd = h;
  e.depth = depth;
  e.flags = 0;
  e.result = kResOutOfScope;
  e.w = e.h = 0;
  return true;
}

BOOL CALLBACK enum_top_pid(HWND h, LPARAM lp) {
  const WinEnum* c = reinterpret_cast<const WinEnum*>(lp);
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  if (pid != c->pid) return TRUE;
  return push_window(h, 0) ? TRUE : FALSE;
}

// Глубина по цепочке родителей (GA_PARENT: у всплывающих окон GetParent вернул бы владельца).
int depth_under(HWND h, const WinEnum& c) {
  int d = 1;
  HWND p = GetAncestor(h, GA_PARENT);
  for (; d < 64 && p != nullptr && p != c.root && p != c.desktop; ++d) p = GetAncestor(p, GA_PARENT);
  return d;
}

BOOL CALLBACK enum_child_pid(HWND h, LPARAM lp) {
  const WinEnum* c = reinterpret_cast<const WinEnum*>(lp);
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  if (pid != c->pid) return TRUE;
  return push_window(h, depth_under(h, *c)) ? TRUE : FALSE;
}

// Верхний уровень pid (в т.ч. с владельцем, видимые и скрытые) и все их потомки того же pid.
void snapshot_windows(DWORD pid) {
  g_nwins = 0;
  g_wins_overflow = false;
  WinEnum c = {pid, nullptr, GetDesktopWindow()};
  EnumWindows(enum_top_pid, reinterpret_cast<LPARAM>(&c));
  const int ntop = g_nwins;
  for (int i = 0; i < ntop && !g_wins_overflow; ++i) {
    c.root = g_wins[i].hwnd;
    EnumChildWindows(c.root, enum_child_pid, reinterpret_cast<LPARAM>(&c));
  }
  // Действия сверху вниз: устойчивая сортировка по глубине.
  for (int i = 1; i < g_nwins; ++i) {
    WinEntry e = g_wins[i];
    int j = i;
    for (; j > 0 && g_wins[j - 1].depth > e.depth; --j) g_wins[j] = g_wins[j - 1];
    g_wins[j] = e;
  }
}

void fill_flags(WinEntry* e, const ModScan& ms) {
  HWND h = e->hwnd;
  const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
  const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
  DWORD f = 0;
  if (IsWindowVisible(h)) f |= kWfVisible;
  if (style & WS_CHILD) f |= kWfChild;
  if (IsZoomed(h)) f |= kWfZoomed;
  if (IsIconic(h)) f |= kWfIconic;
  if (ex & WS_EX_LAYERED) f |= kWfLayered;
  if (ms.webkit &&
      in_range(reinterpret_cast<const void*>(GetWindowLongPtrW(h, GWLP_HINSTANCE)), ms.wk_base, ms.wk_size)) {
    f |= kWfWebkit;
  }
  e->flags = f;
}

bool in_scope(const WinEntry& e, int scope) {
  const bool vis = (e.flags & kWfVisible) != 0;  // IsWindowVisible учитывает и предков
  switch (scope) {
    case kScopeAll: return vis;
    case kScopeTop: return vis && e.depth == 0;
    case kScopeChild: return vis && (e.flags & kWfChild) != 0;
    case kScopeWebkit: return (e.flags & kWfWebkit) != 0;  // видимые и скрытые (решение владельца)
  }
  return false;
}

// --- DPI: размеры окна в его собственном DPI-контексте. Функции user32 Windows 10 1607+
// берутся через GetProcAddress: на старой системе — без переключения, загрузчик стартует.

typedef DPI_AWARENESS_CONTEXT(WINAPI* GetWindowDpiCtxFn)(HWND);
typedef DPI_AWARENESS_CONTEXT(WINAPI* SetThreadDpiCtxFn)(DPI_AWARENESS_CONTEXT);

struct DpiApi {
  bool init;
  GetWindowDpiCtxFn get;
  SetThreadDpiCtxFn set;
};
DpiApi g_dpi = {false, nullptr, nullptr};

DPI_AWARENESS_CONTEXT dpi_enter(HWND h) {
  if (!g_dpi.init) {
    g_dpi.init = true;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32 != nullptr) {
      g_dpi.get = reinterpret_cast<GetWindowDpiCtxFn>(
          reinterpret_cast<void*>(GetProcAddress(u32, "GetWindowDpiAwarenessContext")));
      g_dpi.set = reinterpret_cast<SetThreadDpiCtxFn>(
          reinterpret_cast<void*>(GetProcAddress(u32, "SetThreadDpiAwarenessContext")));
    }
  }
  if (g_dpi.get == nullptr || g_dpi.set == nullptr) return nullptr;
  DPI_AWARENESS_CONTEXT c = g_dpi.get(h);
  return c != nullptr ? g_dpi.set(c) : nullptr;
}

void dpi_leave(DPI_AWARENESS_CONTEXT prev) {
  if (prev != nullptr && g_dpi.set != nullptr) g_dpi.set(prev);
}

bool client_size(HWND h, LONG* cx, LONG* cy) {
  DPI_AWARENESS_CONTEXT prev = dpi_enter(h);
  RECT r;
  bool ok = GetClientRect(h, &r) != 0;
  dpi_leave(prev);
  if (!ok) return false;
  *cx = r.right - r.left;
  *cy = r.bottom - r.top;
  return true;
}

// Вызывающий держит DPI-контекст окна.
bool window_size(HWND h, LONG* w, LONG* hgt) {
  RECT r;
  if (!GetWindowRect(h, &r)) return false;
  *w = r.right - r.left;
  *hgt = r.bottom - r.top;
  return true;
}

// --- действия

WinResult gone_or(HWND h, DWORD pid, WinResult r) { return window_alive(h, pid) ? r : kResGone; }

WinResult send_scalar(HWND h, DWORD pid, UINT msg, WPARAM w, LPARAM l) {
  DWORD_PTR res = 0;
  SetLastError(ERROR_SUCCESS);
  if (SendMessageTimeoutW(h, msg, w, l, SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT, kMsgTimeoutMs, &res) != 0) {
    return kResDone;
  }
  DWORD e = GetLastError();
  if (!window_alive(h, pid)) return kResGone;
  // Таймаут и отказ по SMTO_ABORTIFHUNG (ошибка 0 или ERROR_TIMEOUT) — прекращаем рассылку.
  return (e == ERROR_TIMEOUT || e == ERROR_SUCCESS) ? kResTimeout : kResError;
}

WinResult act_r1(HWND h, DWORD pid) {
  // Без RDW_UPDATENOW / RDW_ERASENOW: окно рисует себя само, загрузчик не ждёт его потока.
  if (RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_NOCHILDREN)) return kResDone;
  return gone_or(h, pid, kResError);
}

WinResult act_r2(HWND h, DWORD pid) {
  const UINT f = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED |
                 SWP_ASYNCWINDOWPOS;
  if (SetWindowPos(h, nullptr, 0, 0, 0, 0, f)) return kResDone;
  return gone_or(h, pid, kResError);
}

LPARAM size_lparam(LONG cx, LONG cy) {
  if (cx < 0) cx = 0;
  if (cy < 0) cy = 0;
  if (cx > 0xFFFF) cx = 0xFFFF;
  if (cy > 0xFFFF) cy = 0xFFFF;
  return MAKELPARAM(static_cast<WORD>(cx), static_cast<WORD>(cy));
}

// R3: WM_SIZE с текущим размером клиентской области; R3x: сначала (cx − 1, cy), затем (cx, cy).
// Реального ресайза нет: окно только пересчитывает раскладку.
WinResult act_size(HWND h, DWORD pid, bool twice) {
  if (IsIconic(h)) return kResIconic;
  LONG cx = 0, cy = 0;
  if (!client_size(h, &cx, &cy)) return gone_or(h, pid, kResError);
  const WPARAM kind = IsZoomed(h) ? SIZE_MAXIMIZED : SIZE_RESTORED;
  if (twice) {
    WinResult r = send_scalar(h, pid, WM_SIZE, kind, size_lparam(cx > 0 ? cx - 1 : 0, cy));
    if (r != kResDone) return r;
  }
  return send_scalar(h, pid, WM_SIZE, kind, size_lparam(cx, cy));
}

WinResult act_msgs(HWND h, DWORD pid, const UINT* msgs, int n) {
  for (int i = 0; i < n; ++i) {
    WinResult r = send_scalar(h, pid, msgs[i], 0, 0);
    if (r != kResDone) return r;
  }
  return kResDone;
}

bool poll_size(HWND h, LONG w, LONG hgt, DWORD ms) {
  const ULONGLONG start = GetTickCount64();
  for (;;) {
    Sleep(kRestoreStepMs);
    LONG cw = 0, ch = 0;
    if (window_size(h, &cw, &ch) && cw == w && ch == hgt) return true;
    if (GetTickCount64() - start >= ms) return false;
  }
}

// R5: асинхронный ресайз на +1 px по ширине и возврат; развёрнутые и свёрнутые не трогаются.
WinResult act_r5(WinEntry* e, DWORD pid) {
  HWND h = e->hwnd;
  if (IsIconic(h)) return kResIconic;
  if (IsZoomed(h)) return kResZoomed;
  const UINT f = SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;
  DPI_AWARENESS_CONTEXT prev = dpi_enter(h);
  WinResult res = kResNotRestored;
  LONG w = 0, hgt = 0;
  if (!window_size(h, &w, &hgt)) {
    res = kResError;
  } else {
    e->w = w;
    e->h = hgt;
    if (!SetWindowPos(h, nullptr, 0, 0, w + 1, hgt, f)) {
      res = kResError;  // запрос на рост не принят — размер не менялся
    } else {
      // Второй асинхронный возврат — только если первый не дошёл за 1000 мс.
      bool posted = SetWindowPos(h, nullptr, 0, 0, w, hgt, f) != 0;
      if (posted && poll_size(h, w, hgt, kRestorePollMs)) {
        res = kResDone;
      } else if (SetWindowPos(h, nullptr, 0, 0, w, hgt, f) && poll_size(h, w, hgt, kRestorePollMs)) {
        res = kResDone;
      }
    }
  }
  dpi_leave(prev);
  return res == kResDone ? res : gone_or(h, pid, res);
}

// --- прогон

struct RedrawReport {
  bool acted;  // механизм выполнялся (не list)
  bool webkit_checked;
  bool webkit;
  bool responds;
  int listed, targets, done, iconic, zoomed, gone, timeout, not_restored, errors, not_sent;
  ULONGLONG ms;
};

void class_ascii(HWND h, wchar_t* out) {
  wchar_t cls[257];
  int n = GetClassNameW(h, cls, ARRAYSIZE(cls));
  if (n <= 0) {
    out[0] = L'?';
    out[1] = 0;
    return;
  }
  int i = 0;
  for (; i < n && i < 64; ++i) out[i] = (cls[i] > 0x20 && cls[i] < 0x7F) ? cls[i] : L'_';
  out[i] = 0;
}

void print_window_line(int i, const WinEntry& e) {
  wchar_t cls[65];
  class_ascii(e.hwnd, cls);
  wchar_t size[32];
  LONG cx = 0, cy = 0;
  if (client_size(e.hwnd, &cx, &cy)) {
    wsprintfW(size, L"%ldx%ld", cx, cy);
  } else {
    copy_str(size, ARRAYSIZE(size), L"-");
  }
  say(L"#%d d=%d class=%s %s %s%s%s%s module=%s %s %s\n", i, e.depth, cls, e.depth == 0 ? L"top" : L"child",
      (e.flags & kWfVisible) ? L"vis" : L"hid", (e.flags & kWfZoomed) ? L" zoomed" : L"",
      (e.flags & kWfIconic) ? L" iconic" : L"", (e.flags & kWfLayered) ? L" layered" : L"", module_of(e.hwnd), size,
      kResNames[e.result]);
}

// Отвечает ли окно «Конфигуратор» после действий: WM_NULL, 2 с.
bool target_responds(const Target& t) {
  HWND h = t.win.match;
  if (!window_alive(h, t.pid)) return false;
  DWORD_PTR r = 0;
  return SendMessageTimeoutW(h, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, kRespondTimeoutMs, &r) != 0;
}

void incomplete(const wchar_t* fmt, ...) {
  wchar_t msg[1025];
  va_list ap;
  va_start(ap, fmt);
  vformat(msg, fmt, ap);
  va_end(ap);
  warn(L"перерисовка не завершена (20): %s\n", msg);
}

// Цель уже проверена вызывающим. Возвращает kOk, kWinApi (снимок модулей) или kRedrawIncomplete.
int run_redraw(const Target& t, int mech, int scope, bool list, RedrawReport* rep) {
  ZeroMemory(rep, sizeof(*rep));
  g_nmods = 0;
  ModScan ms = {list, false, nullptr, 0};
  // Снимок модулей (чтение памяти цели) — только для области webkit и перечня.
  if (list || scope == kScopeWebkit) {
    DWORD err = 0;
    if (!walk_modules(t.pid, collect_mods, &ms, &err)) {
      return fail(kWinApi, L"снимок модулей pid %lu: ошибка %lu", t.pid, err);
    }
    rep->webkit_checked = true;
    rep->webkit = ms.webkit;
  }

  snapshot_windows(t.pid);
  for (int i = 0; i < g_nwins; ++i) {
    WinEntry& e = g_wins[i];
    fill_flags(&e, ms);
    if (in_scope(e, scope)) {
      e.flags |= kWfTarget;
      e.result = kResTarget;
    }
  }

  bool stop = false;
  if (mech != kMechList) {
    rep->acted = true;
    // R4 в областях all/top: WM_THEMECHANGED всем целям, затем WM_SYSCOLORCHANGE и
    // WM_SETTINGCHANGE только окнам верхнего уровня; в child/webkit — все три каждому окну.
    static const UINT kR4All[3] = {WM_THEMECHANGED, WM_SYSCOLORCHANGE, WM_SETTINGCHANGE};
    const bool r4_split = mech == kMechR4 && (scope == kScopeAll || scope == kScopeTop);
    const int passes = r4_split ? 2 : 1;
    const ULONGLONG start = GetTickCount64();
    for (int pass = 0; pass < passes; ++pass) {
      for (int i = 0; i < g_nwins; ++i) {
        WinEntry& e = g_wins[i];
        if (!(e.flags & kWfTarget)) continue;
        if (pass == 1 && (e.depth != 0 || e.result != kResDone)) continue;
        if (stop) {
          e.result = kResNotSent;
          continue;
        }
        if (GetTickCount64() - start >= kRedrawBudgetMs) {
          incomplete(L"время перерисовки %lu с исчерпано на окне #%d", kRedrawBudgetMs / 1000, i);
          stop = true;
          e.result = kResNotSent;
          continue;
        }
        if (!window_alive(e.hwnd, t.pid)) {
          e.result = kResGone;
          continue;
        }
        if (e.depth == 0 && IsHungAppWindow(e.hwnd)) {
          incomplete(L"окно #%d верхнего уровня не отвечает (IsHungAppWindow), дальше ничего не шлю", i);
          stop = true;
          e.result = kResNotSent;
          continue;
        }
        WinResult r = kResError;
        switch (mech) {
          case kMechR1: r = act_r1(e.hwnd, t.pid); break;
          case kMechR2: r = act_r2(e.hwnd, t.pid); break;
          case kMechR3: r = act_size(e.hwnd, t.pid, false); break;
          case kMechR3x: r = act_size(e.hwnd, t.pid, true); break;
          case kMechR4:
            if (!r4_split) {
              r = act_msgs(e.hwnd, t.pid, kR4All, 3);
            } else if (pass == 0) {
              r = act_msgs(e.hwnd, t.pid, kR4All, 1);
            } else {
              r = act_msgs(e.hwnd, t.pid, kR4All + 1, 2);
            }
            break;
          case kMechR5: r = act_r5(&e, t.pid); break;
        }
        e.result = r;
        if (r == kResTimeout) {
          incomplete(L"таймаут %lu мс у окна #%d, дальше ничего не шлю", kMsgTimeoutMs, i);
          stop = true;
        }
      }
    }
    rep->responds = target_responds(t);
    // R5: асинхронные запросы могли дойти после опроса — итоговая сверка размера.
    if (mech == kMechR5) {
      const ULONGLONG s = GetTickCount64();
      for (int i = 0; i < g_nwins; ++i) {
        WinEntry& e = g_wins[i];
        if (e.result != kResDone) continue;
        DPI_AWARENESS_CONTEXT prev = dpi_enter(e.hwnd);
        LONG w = 0, hgt = 0;
        bool back = window_size(e.hwnd, &w, &hgt) && w == e.w && hgt == e.h;
        while (!back && GetTickCount64() - s < kRestorePollMs) {
          Sleep(kRestoreStepMs);
          back = window_size(e.hwnd, &w, &hgt) && w == e.w && hgt == e.h;
        }
        dpi_leave(prev);
        if (!back) e.result = gone_or(e.hwnd, t.pid, kResNotRestored);
      }
    }
    rep->ms = GetTickCount64() - start;
  }

  rep->listed = g_nwins;
  for (int i = 0; i < g_nwins; ++i) {
    const WinEntry& e = g_wins[i];
    if (e.flags & kWfTarget) ++rep->targets;
    switch (e.result) {
      case kResDone: ++rep->done; break;
      case kResIconic: ++rep->iconic; break;
      case kResZoomed: ++rep->zoomed; break;
      case kResGone: ++rep->gone; break;
      case kResTimeout: ++rep->timeout; break;
      case kResNotRestored: ++rep->not_restored; break;
      case kResError: ++rep->errors; break;
      case kResNotSent: ++rep->not_sent; break;
      default: break;
    }
  }
  if (list) {
    for (int i = 0; i < g_nwins; ++i) print_window_line(i, g_wins[i]);
  }

  bool ok = true;
  if (g_wins_overflow) {
    incomplete(L"в перечне больше %d окон, обработаны первые %d", kMaxWins, kMaxWins);
    ok = false;
  }
  if (rep->acted) {
    if (stop) {
      if (rep->not_sent > 0) incomplete(L"не отправлено окнам: %d", rep->not_sent);
      ok = false;
    }
    if (rep->not_restored > 0) {
      incomplete(L"окон не вернулось к исходному размеру: %d", rep->not_restored);
      ok = false;
    }
    if (rep->errors > 0) {
      incomplete(L"ошибок WinAPI: %d", rep->errors);
      ok = false;
    }
    if (!rep->responds) {
      incomplete(L"окно «Конфигуратор» pid %lu не ответило на WM_NULL за %lu с", t.pid, kRespondTimeoutMs / 1000);
      ok = false;
    }
  }
  return ok ? kOk : kRedrawIncomplete;
}

const wchar_t* webkit_text(const RedrawReport& r) {
  if (!r.webkit_checked) return L"не проверялся";
  return r.webkit ? L"есть" : L"нет";
}

// После load/unload (умолчание по замеру M5): R1 (область all), затем R4 (область webkit;
// снимок модулей — после R1) или ничего при --no-redraw. R4 только окнам WebKit: grphcs он
// не перерисовывает, а WebKit не перерисовывает страницу на R1. Нет WebKit.dll — R4 пропущен,
// это не ошибка. R1 не завершён — R4 не шлётся. Любой незавершённый шаг (в т.ч. ошибка снимка
// модулей) — код 20: основная операция уже выполнена. text — хвост строки итога.
int redraw_after(const Target& t, bool do_redraw, wchar_t* text, size_t cap) {
  if (!do_redraw) {
    copy_str(text, cap, L"перерисовка: нет");
    return kOk;
  }
  RedrawReport rep;
  int rc = run_redraw(t, kMechR1, kScopeAll, false, &rep);
  wchar_t buf[96];
  if (rc != kOk) {
    wsprintfW(buf, L"перерисовано окон: %d (R1), R4 webkit: не выполнялась", rep.done);
    copy_str(text, cap, buf);
    return kRedrawIncomplete;
  }
  const int r1_done = rep.done;
  rc = run_redraw(t, kMechR4, kScopeWebkit, false, &rep);
  if (rc == kWinApi) {
    wsprintfW(buf, L"перерисовано окон: %d (R1), R4 webkit: снимок модулей не снят", r1_done);
  } else if (!rep.webkit) {
    wsprintfW(buf, L"перерисовано окон: %d (R1), WebKit.dll: нет", r1_done);
  } else {
    wsprintfW(buf, L"перерисовано окон: %d (R1) + %d (R4 webkit)", r1_done, rep.done);
  }
  copy_str(text, cap, buf);
  return rc == kOk ? kOk : kRedrawIncomplete;
}

// redraw: проверки цели, битности и возраста процесса ≥ 25 с (без наблюдения), блокировка
// операции. Процесс открыт только PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE; DLL не нужна,
// работает без темы, с темой и с probe.
int cmd_redraw(int mech, int scope, bool list, DWORD want) {
  Target t;
  int rc = select_target(want, &t);
  if (rc != kOk) return rc;
  rc = check_bitness(t);
  if (rc == kOk && process_age_ms(t.created) < kSettleMs) {
    rc = fail(kNotSettled, L"возраст pid %lu меньше %lu с", t.pid, kSettleMs / 1000);
  }
  HANDLE op = nullptr;
  if (rc == kOk) rc = acquire_op_lock(t.pid, &op);
  if (rc == kOk && WaitForSingleObject(t.query, 0) == WAIT_OBJECT_0) {
    rc = fail(kNoTarget, L"pid %lu завершился", t.pid);
  }
  if (rc == kOk) {
    RedrawReport rep;
    rc = run_redraw(t, mech, scope, list, &rep);
    if (rc != kWinApi) {
      if (!rep.acted) {
        say(L"перечень (область %s): окон в перечне %d, целей %d; WebKit.dll: %s\n", kScopeNames[scope], rep.listed,
            rep.targets, webkit_text(rep));
      } else {
        say(L"перерисовка %s (область %s): окон в перечне %d, целей %d, выполнено %d, пропущено: свёрнуто %d, "
            L"развёрнуто %d, исчезло %d; таймаут %d, не возвращено %d, ошибок %d; WebKit.dll: %s; отвечает: %s; "
            L"%lu мс\n",
            kMechNames[mech], kScopeNames[scope], rep.listed, rep.targets, rep.done, rep.iconic, rep.zoomed, rep.gone,
            rep.timeout, rep.not_restored, rep.errors, webkit_text(rep), rep.responds ? L"да" : L"нет",
            static_cast<unsigned long>(rep.ms));
      }
    }
  }
  release_op_lock(&op);
  close_target(&t);
  return rc;
}

// ---------------------------------------------------------------------------
// Счётчики темы (DtThemeStats): определения — после вывода JSON, ниже.

bool read_theme_stats(HANDLE proc, BYTE* base, const DllImage& dll, dt::tstat::ThemeStats* s);
void print_theme_start_failed(const dt::tstat::ThemeStats& s);
void print_theme_started(const dt::tstat::ThemeStats& s);
void print_theme_stats(const dt::tstat::ThemeStats& s);

// Диагностика неудачного DtStart темы — до free_module, пока модуль в процессе.
void report_theme_start(HANDLE proc, Kind kind, const DllImage& dll, BYTE* base) {
  if (kind != kTheme) return;
  dt::tstat::ThemeStats s;
  if (read_theme_stats(proc, base, dll, &s)) {
    print_theme_start_failed(s);
  } else {
    warn(L"диагностика темы не прочитана (DtThemeStats не заполнен или не прошёл проверку)\n");
  }
}

// ---------------------------------------------------------------------------
// Загрузка

int start_in(HANDLE proc, const Target& t, Kind kind, const DllImage& dll, bool do_redraw) {
  DWORD err = 0, code = 0;
  void* load_fn = nullptr;
  if (!remote_kernel_proc(t.pid, "LoadLibraryW", &load_fn, &err)) {
    return fail(kWinApi, L"адрес LoadLibraryW в pid %lu: ошибка %lu", t.pid, err);
  }
  SIZE_T bytes = (static_cast<SIZE_T>(lstrlenW(dll.path)) + 1) * sizeof(wchar_t);
  void* mem = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  if (mem == nullptr) return fail(kWinApi, L"VirtualAllocEx в pid %lu: ошибка %lu", t.pid, GetLastError());
  SIZE_T done = 0;
  if (!WriteProcessMemory(proc, mem, dll.path, bytes, &done) || done != bytes) {
    err = GetLastError();
    VirtualFreeEx(proc, mem, 0, MEM_RELEASE);
    return fail(kWinApi, L"WriteProcessMemory в pid %lu: ошибка %lu", t.pid, err);
  }
  CallResult r = remote_call(proc, load_fn, mem, kLoadTimeoutMs, &code, &err);
  if (r == kCallTimeout) {
    return fail(kWinApi, L"LoadLibraryW в pid %lu не завершился за %lu с; проверьте status", t.pid,
                kLoadTimeoutMs / 1000);
  }
  VirtualFreeEx(proc, mem, 0, MEM_RELEASE);
  if (r == kCallError) return fail(kWinApi, L"поток LoadLibraryW в pid %lu: ошибка %lu", t.pid, err);

  // Код выхода потока — усечённый HMODULE: модуль ищется снимком по полному пути.
  BYTE* base = nullptr;
  if (!find_own_module(t.pid, kind, dll, &base, &err)) {
    return fail(kWinApi, L"снимок модулей pid %lu: ошибка %lu", t.pid, err);
  }
  if (base == nullptr) return fail(kWinApi, L"LoadLibraryW в pid %lu не загрузил DLL", t.pid);
  if (!headers_match(proc, base, dll)) {
    free_module(proc, t.pid, kind, dll, base);
    return fail(kWinApi, L"модуль в pid %lu не совпал с файлом; DLL выгружена", t.pid);
  }

  // DtStart по RVA из файла, не GetProcAddress у себя.
  r = remote_call(proc, base + dll.rva_start, nullptr, kStartTimeoutMs, &code, &err);
  const wchar_t* unload_cmd = kind == kTheme ? L"unload" : L"probe-unload";
  if (r == kCallTimeout) {
    return fail(kStartKept, L"DtStart в pid %lu не завершился за %lu с; модуль оставлен в процессе, выгрузка — %s",
                t.pid, kStartTimeoutMs / 1000, unload_cmd);
  }
  if (r == kCallError) {
    free_module(proc, t.pid, kind, dll, base);
    return fail(kWinApi, L"поток DtStart в pid %lu: ошибка %lu", t.pid, err);
  }
  if (dt::start_keep_loaded(code)) {
    // Поток не вышел из хука: FreeLibrary нельзя, DtStop дождётся его при выгрузке.
    report_theme_start(proc, kind, dll, base);
    return fail(kStartKept,
                L"DtStart в pid %lu не завершён (причина %lu, код 0x%lx): поток не вышел из хука, модуль "
                L"оставлен в процессе; выгрузка — %s",
                t.pid, dt::start_reason(code), code, unload_cmd);
  }
  if (code != 0) {
    // Тема: коды 3–7 печатаются числом; диагностика из DtThemeStats — до выгрузки.
    if (code != kDtStartAlready) report_theme_start(proc, kind, dll, base);
    int fr = free_module(proc, t.pid, kind, dll, base);
    if (code == kDtStartAlready) return fail(kAlready, L"DtStart: в pid %lu уже активна тема или probe", t.pid);
    return fail(kStartFailed, L"DtStart в pid %lu вернул %lu; DLL %s", t.pid, code,
                fr == kOk ? L"выгружена" : L"выгружена не полностью");
  }
  if (kind == kTheme) {
    dt::tstat::ThemeStats s;
    if (read_theme_stats(proc, base, dll, &s)) {
      print_theme_started(s);
    } else {
      warn(L"предупреждение: счётчики темы не прочитаны (DtThemeStats не прошёл проверку)\n");
    }
  }
  wchar_t rtext[96];
  int rc = redraw_after(t, do_redraw, rtext, ARRAYSIZE(rtext));
  say(L"%s загружена в pid %lu, %s\n", kKindText[kind], t.pid, rtext);
  if (rc != kOk) warn(L"%s загружена и активна; перерисовка не завершена (код %d)\n", kKindText[kind], rc);
  return rc;
}

int load_with_dll(const Target& t, Kind kind, const DllImage& dll, bool do_redraw) {
  int rc = check_not_loaded(t);
  if (rc != kOk) return rc;
  rc = observe(t);
  if (rc != kOk) return rc;
  rc = check_not_loaded(t);
  if (rc != kOk) return rc;
  HANDLE proc = nullptr;
  rc = open_for_write(t, &proc);
  if (rc != kOk) return rc;
  rc = start_in(proc, t, kind, dll, do_redraw);
  CloseHandle(proc);
  return rc;
}

int cmd_load(Kind kind, DWORD want, bool do_redraw) {
  Target t;
  int rc = select_target(want, &t);
  if (rc != kOk) return rc;
  rc = check_bitness(t);
  HANDLE op = nullptr;
  if (rc == kOk) rc = acquire_op_lock(t.pid, &op);
  if (rc == kOk) {
    DllImage dll;
    DllStatus ds = open_dll(kind, &dll);
    if (ds != kDllOk) {
      rc = fail(kBadDll, L"%s: %s", kDllNames[kind][kArchIndex], dll_status_text(ds));
    } else {
      rc = load_with_dll(t, kind, dll, do_redraw);
      close_dll(&dll);
    }
  }
  release_op_lock(&op);
  close_target(&t);
  return rc;
}

// ---------------------------------------------------------------------------
// Выгрузка: только свой модуль. DtStop (5 с) → FreeLibrary → проверка → перерисовка.

int stop_in(HANDLE proc, const Target& t, Kind kind, const DllImage& dll, BYTE* base, bool do_redraw) {
  DWORD code = 0, err = 0;
  CallResult r = remote_call(proc, base + dll.rva_stop, nullptr, kStopTimeoutMs, &code, &err);
  if (r == kCallTimeout) {
    return fail(kStopFailed, L"DtStop в pid %lu не завершился за %lu с; FreeLibrary не вызывался", t.pid,
                kStopTimeoutMs / 1000);
  }
  if (r == kCallError) return fail(kWinApi, L"поток DtStop в pid %lu: ошибка %lu", t.pid, err);
  if (code != 0) return fail(kStopFailed, L"DtStop в pid %lu вернул %lu; FreeLibrary не вызывался", t.pid, code);
  if (kind == kTheme) {
    // Итоговые счётчики и откат — после DtStop, до FreeLibrary: JSON как у theme-stats.
    dt::tstat::ThemeStats s;
    if (read_theme_stats(proc, base, dll, &s)) {
      print_theme_stats(s);
    } else {
      warn(L"предупреждение: счётчики темы не прочитаны (DtThemeStats не прошёл проверку)\n");
    }
  }
  int rc = free_module(proc, t.pid, kind, dll, base);
  if (rc != kOk) return rc;
  wchar_t rtext[96];
  rc = redraw_after(t, do_redraw, rtext, ARRAYSIZE(rtext));
  say(L"%s выгружена из pid %lu, %s\n", kKindText[kind], t.pid, rtext);
  if (rc != kOk) warn(L"%s выгружена; перерисовка не завершена (код %d)\n", kKindText[kind], rc);
  return rc;
}

int unload_with_dll(const Target& t, Kind kind, const DllImage& dll, bool do_redraw) {
  DWORD err = 0;
  OurModules m;
  if (!scan_our_modules(t.pid, kind == kTheme ? dll.path : nullptr, kind == kProbe ? dll.path : nullptr, &m, &err)) {
    return fail(kWinApi, L"снимок модулей pid %lu: ошибка %lu", t.pid, err);
  }
  if (!m.any[kind]) return fail(kNotLoaded, L"%s не загружена в pid %lu", kKindText[kind], t.pid);
  if (!m.ours[kind]) {
    return fail(kForeign, L"в pid %lu модуль с именем %s из другого каталога — не выгружаю", t.pid,
                kDllNames[kind][kArchIndex]);
  }
  // До открытия на запись: модуль в памяти — тот же файл (RVA DtStop берётся из файла).
  HANDLE rd = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, t.pid);
  if (rd == nullptr) return fail(kWinApi, L"OpenProcess (чтение) pid %lu: ошибка %lu", t.pid, GetLastError());
  bool same = headers_match(rd, m.base[kind], dll);
  CloseHandle(rd);
  if (!same) {
    return fail(kForeign, L"модуль в pid %lu не совпадает с файлом %s (пересобран?) — не выгружаю", t.pid,
                kDllNames[kind][kArchIndex]);
  }
  HANDLE proc = nullptr;
  int rc = open_for_write(t, &proc);
  if (rc != kOk) return rc;
  rc = stop_in(proc, t, kind, dll, m.base[kind], do_redraw);
  CloseHandle(proc);
  return rc;
}

int cmd_unload(Kind kind, DWORD want, bool do_redraw) {
  Target t;
  int rc = select_target(want, &t);
  if (rc != kOk) return rc;
  rc = check_bitness(t);
  HANDLE op = nullptr;
  if (rc == kOk) rc = acquire_op_lock(t.pid, &op);
  if (rc == kOk) {
    DllImage dll;
    DllStatus ds = open_dll(kind, &dll);
    if (ds != kDllOk) {
      rc = fail(kBadDll, L"%s: %s (нужен для RVA DtStop)", kDllNames[kind][kArchIndex], dll_status_text(ds));
    } else {
      rc = unload_with_dll(t, kind, dll, do_redraw);
      close_dll(&dll);
    }
  }
  release_op_lock(&op);
  close_target(&t);
  return rc;
}

// ---------------------------------------------------------------------------
// probe-dump: DtDump (5 с) → ReadProcessMemory(DtSnapshot) → проверка → JSON в stdout.
// Только целые числа; хеши и цвета — hex-строки, вызывающий — basename модуля. Файлов
// не пишет, перерисовки нет. Текста, глифов, заголовков, пикселей, адресов в снимке нет.

wchar_t g_json[1025];
int g_json_len = 0;

void jflush() {
  if (g_json_len == 0) return;
  g_json[g_json_len] = 0;
  write_text(STD_OUTPUT_HANDLE, g_json);
  g_json_len = 0;
}

void jput(wchar_t c) {
  if (g_json_len >= 1024) jflush();
  g_json[g_json_len++] = c;
}

void jraw(const wchar_t* s) {
  for (; *s; ++s) jput(*s);
}

void jascii(const char* s) {
  for (; *s; ++s) jput(static_cast<wchar_t>(static_cast<unsigned char>(*s)));
}

// wsprintfW не умеет 64 бита — десятичное вручную.
void ju64(uint64_t v) {
  wchar_t d[21];
  int n = 0;
  do {
    d[n++] = static_cast<wchar_t>(L'0' + v % 10);
    v /= 10;
  } while (v != 0);
  while (n > 0) jput(d[--n]);
}

// ,"key":
void jkey(bool* first, const char* key) {
  if (!*first) jput(L',');
  *first = false;
  jput(L'"');
  jascii(key);
  jraw(L"\":");
}

void jkv(bool* first, const char* key, uint64_t v) {
  jkey(first, key);
  ju64(v);
}

void jstr(const char* s) {
  jput(L'"');
  jascii(s);
  jput(L'"');
}

void jhex(uint32_t v) {
  wchar_t b[16];
  wsprintfW(b, L"\"%08lx\"", static_cast<unsigned long>(v));
  jraw(b);
}

void jhex64(uint64_t v) {
  wchar_t b[24];
  wsprintfW(b, L"\"%08lx%08lx\"", static_cast<unsigned long>(v >> 32), static_cast<unsigned long>(v & 0xFFFFFFFFu));
  jraw(b);
}

void jcaller(const dt::snap::ProbeSnapshot& s, uint8_t c) {
  if (c < s.nnames) {
    jput(L'"');
    const uint16_t* n = s.names[c];
    for (uint32_t i = 0; i < dt::snap::kNameLen && n[i]; ++i) {
      wchar_t ch = static_cast<wchar_t>(n[i]);
      if (ch == L'"' || ch == L'\\') {
        jput(L'\\');
        jput(ch);
      } else if (ch < 0x20) {
        jput(L'_');
      } else {
        jput(ch);
      }
    }
    jput(L'"');
  } else if (c == dt::snap::kCallerOther) {
    jstr("other");
  } else if (c == dt::snap::kCallerUnloaded) {
    jstr("unloaded");
  } else {
    jstr("unknown");
  }
}

const char* patch_status_name(uint8_t v) {
  return v < dt::snap::kPatchStatusCount ? dt::snap::kPatchStatusNames[v] : "unknown";
}

bool snapshot_valid(dt::snap::ProbeSnapshot* s) {
  using namespace dt::snap;
  if (s->magic != kMagic || s->version != kVersion || s->size != sizeof(ProbeSnapshot) || s->machine != kMachine) {
    return false;
  }
  if (s->nsurfaces > kSurfaces || s->ncolors > kColors || s->nalpha > kAlpha || s->nnames > kNames ||
      s->nfills > kFills || s->next > kExt || s->nsizes > kSizes) {
    return false;
  }
  for (uint32_t i = 0; i < kNames; ++i) s->names[i][kNameLen - 1] = 0;
  return true;
}

void print_snapshot(const dt::snap::ProbeSnapshot& s) {
  using namespace dt::snap;
  bool top = true;
  jput(L'{');
  jkv(&top, "schema", s.version);
  jkey(&top, "arch");
  jput(L'"');
  jraw(kArch);
  jput(L'"');
  jkv(&top, "epoch", s.epoch);
  jkv(&top, "t_ms", s.t_ms);
  jkv(&top, "t_prev_ms", s.t_prev_ms);
  jkv(&top, "qpc_freq", s.qpc_freq);
  jraw(L"\n");

  jkey(&top, "hooks");
  bool f = true;
  jput(L'{');
  for (uint32_t k = 0; k < kHooks; ++k) {
    jkey(&f, kHookNames[k]);
    bool g = true;
    jput(L'{');
    jkey(&g, "state");
    jstr(s.hook_state[k] < 4 ? kHookStateNames[s.hook_state[k]] : "unknown");
    jkey(&g, "patch");
    jstr(patch_status_name(s.hook_patch[k]));
    jput(L'}');
  }
  jput(L'}');
  jkey(&top, "getters_missing");
  jput(L'[');
  f = true;
  for (uint32_t k = 0; k < kGetters; ++k) {
    if (!(s.getters_missing & (1u << k))) continue;
    if (!f) jput(L',');
    f = false;
    jstr(kGetterNames[k]);
  }
  jput(L']');
  jkey(&top, "features");
  f = true;
  jput(L'{');
  jkv(&f, "surf_hash", (s.features & kFeatSurfHash) ? 1 : 0);
  jkv(&f, "text_color", (s.features & kFeatTextColor) ? 1 : 0);
  jkv(&f, "dup", (s.features & kFeatDup) ? 1 : 0);
  jput(L'}');
  jkey(&top, "patch");
  f = true;
  jput(L'{');
  for (uint32_t k = 0; k < kPatchStats; ++k) jkv(&f, kPatchStatNames[k], s.patch[k]);
  jput(L'}');
  jraw(L"\n");

  jkey(&top, "calls");
  f = true;
  jput(L'{');
  for (uint32_t c = 0; c < kEpochCounters; ++c) jkv(&f, kCounterNames[c], s.counters[c]);
  jput(L'}');
  jkey(&top, "overflow");
  f = true;
  jput(L'{');
  for (uint32_t c = kEpochCounters; c < kOverflowEnd; ++c) jkv(&f, kCounterNames[c], s.counters[c]);
  jput(L'}');
  jraw(L"\n");

  jkey(&top, "surfaces");
  jput(L'[');
  for (uint32_t i = 0; i < s.nsurfaces; ++i) {
    const SnapSurface& o = s.surfaces[i];
    if (i != 0) jraw(L",\n");
    f = true;
    jput(L'{');
    jkey(&f, "hash");
    jhex64(o.hash);
    jkv(&f, "w", o.w);
    jkv(&f, "h", o.h);
    jkv(&f, "fmt", o.fmt);
    jkey(&f, "caller");
    jcaller(s, o.caller);
    jkv(&f, "first_ms", o.first_ms);
    jkv(&f, "hits", o.hits);
    jput(L'}');
  }
  jput(L']');
  jraw(L"\n");

  jkey(&top, "text_colors");
  jput(L'[');
  for (uint32_t i = 0; i < s.ncolors; ++i) {
    const SnapColor& o = s.colors[i];
    if (i != 0) jraw(L",\n");
    f = true;
    jput(L'{');
    jkey(&f, "rgba");
    jhex(o.rgba);
    jkey(&f, "caller");
    jcaller(s, o.caller);
    jkv(&f, "runs", o.runs);
    jkv(&f, "glyphs", o.glyphs);
    jkv(&f, "first_ms", o.first_ms);
    jput(L'}');
  }
  jput(L']');
  jkv(&top, "color_inexact", s.counters[kColorInexact]);
  jraw(L"\n");

  jkey(&top, "alpha_lt1");
  jput(L'[');
  for (uint32_t i = 0; i < s.nalpha; ++i) {
    const SnapAlpha& o = s.alpha[i];
    if (i != 0) jraw(L",\n");
    f = true;
    jput(L'{');
    jkey(&f, "rgba");
    jhex(o.rgba);
    jkey(&f, "caller");
    jcaller(s, o.caller);
    jkv(&f, "calls", o.calls);
    jput(L'}');
  }
  jput(L']');
  jraw(L"\n");

  jkey(&top, "fills");
  jput(L'[');
  for (uint32_t i = 0; i < s.nfills; ++i) {
    const SnapFill& o = s.fills[i];
    if (i != 0) jraw(L",\n");
    f = true;
    jput(L'{');
    jkey(&f, "kind");
    jstr(o.kind < kFillKinds ? kFillKindNames[o.kind] : "unknown");
    jkey(&f, "rgba");
    jhex(o.rgba);
    jkey(&f, "caller");
    jcaller(s, o.caller);
    jkv(&f, "calls", o.calls);
    jkv(&f, "first_ms", o.first_ms);
    jput(L'}');
  }
  jput(L']');
  jraw(L"\n");

  // v3: поверхности вне 8…48 — с хешем и только размер.
  jkey(&top, "ext_surfaces");
  jput(L'[');
  for (uint32_t i = 0; i < s.next; ++i) {
    const SnapExt& o = s.ext[i];
    if (i != 0) jraw(L",\n");
    f = true;
    jput(L'{');
    jkey(&f, "hash");
    jhex64(o.hash);
    jkv(&f, "w", o.w);
    jkv(&f, "h", o.h);
    jkv(&f, "fmt", o.fmt);
    jkey(&f, "caller");
    jcaller(s, o.caller);
    jkv(&f, "hits", o.hits);
    jkv(&f, "first_ms", o.first_ms);
    jput(L'}');
  }
  jput(L']');
  jraw(L"\n");

  jkey(&top, "sizes");
  jput(L'[');
  for (uint32_t i = 0; i < s.nsizes; ++i) {
    const SnapSize& o = s.sizes[i];
    if (i != 0) jraw(L",\n");
    f = true;
    jput(L'{');
    jkv(&f, "w", o.w);
    jkv(&f, "h", o.h);
    jkv(&f, "fmt", o.fmt);
    jkey(&f, "caller");
    jcaller(s, o.caller);
    jkv(&f, "hits", o.hits);
    jkv(&f, "first_ms", o.first_ms);
    jput(L'}');
  }
  jput(L']');
  jraw(L"\n");

  jkey(&top, "layout");
  f = true;
  jput(L'{');
  for (uint32_t c = kOverflowEnd; c < kCounters; ++c) jkv(&f, kCounterNames[c], s.counters[c]);
  jkey(&f, "self_check");
  jstr(s.self_check < 3 ? kSelfCheckNames[s.self_check] : "unknown");
  jkv(&f, "self_check_seen", s.self_check_seen);
  jkv(&f, "compiled_stride", s.compiled_stride);
  jput(L'}');
  jraw(L"\n");

  jkey(&top, "dup");
  f = true;
  jput(L'{');
  jkv(&f, "stride", s.self_check == kSelfPassed ? s.compiled_stride : 0);
  jkey(&f, "bins");
  jput(L'[');
  bool fb = true;
  for (uint32_t i = 0; i < kDupBins; ++i) {
    if (s.dup_bins[i] == 0) continue;
    uint32_t pos = i / 8, flags = i % 8;
    int dx = static_cast<int>(pos % 15) - 7;
    int dy = static_cast<int>(pos / 15) - 7;
    if (!fb) jraw(L",\n");
    fb = false;
    wchar_t b[160];
    wsprintfW(b, L"{\"dx\":%d,\"dy\":%d,\"same_thread\":%u,\"same_target\":%u,\"same_color\":%u,\"n\":%lu}", dx, dy,
              flags & 1u, (flags >> 1) & 1u, (flags >> 2) & 1u, static_cast<unsigned long>(s.dup_bins[i]));
    jraw(b);
  }
  jput(L']');
  jkv(&f, "far", s.counters[kDupFar]);
  jkv(&f, "pairs", s.counters[kDupPairs]);
  jkv(&f, "runs", s.counters[kDupRuns]);
  jkv(&f, "torn", s.counters[kDupTorn]);
  jkey(&f, "dt_log2");
  jput(L'[');
  for (uint32_t i = 0; i < kDtBins; ++i) {
    if (i != 0) jput(L',');
    ju64(s.dup_dt[i]);
  }
  jraw(L"]}");
  jraw(L"\n");

  jkey(&top, "frame");
  f = true;
  jput(L'{');
  jkv(&f, "gap_ms", kBurstGapMs);
  jkv(&f, "count", s.frame_count);
  jkv(&f, "sum_us", s.frame_sum_us);
  jkv(&f, "max_us", s.frame_max_us);
  jkv(&f, "bin_us", kFrameBinUs);
  jkey(&f, "hist");
  jput(L'[');
  for (uint32_t i = 0; i < kFrameBins; ++i) {
    if (i != 0) jput(L',');
    ju64(s.frame_hist[i]);
  }
  jput(L']');
  jkey(&f, "pause_log2");
  jput(L'[');
  for (uint32_t i = 0; i < kPauseBins; ++i) {
    if (i != 0) jput(L',');
    ju64(s.frame_pause[i]);
  }
  jput(L']');
  jkv(&f, "overhead_ticks", s.frame_overhead_ticks);
  jkv(&f, "orig_ticks", s.frame_orig_ticks);
  jkv(&f, "qpc_freq", s.qpc_freq);
  jput(L'}');
  jraw(L"\n");

  jkey(&top, "timeline");
  f = true;
  jput(L'{');
  jkv(&f, "bucket_ms", kBucketMs);
  jkv(&f, "ring", kBuckets);
  jkv(&f, "from", s.timeline_from);
  jkey(&f, "buckets");
  jput(L'[');
  // Кольцо: у каждого поля ячейки свой номер корзины. Корзины ≥ from по возрастанию;
  // значения накопительные с DtStart.
  uint32_t last = 0;
  bool any = false;
  for (uint32_t i = 0; i < kBuckets; ++i) {
    for (uint32_t k = 0; k < kTimelineFields; ++k) {
      uint32_t bk = 0, n = 0;
      if (tl_unpack(s.timeline[i][k], &bk, &n) && bk >= s.timeline_from && (!any || bk > last)) {
        last = bk;
        any = true;
      }
    }
  }
  bool fl = true;
  for (uint32_t bk = s.timeline_from; any && bk <= last; ++bk) {
    const uint64_t* c = s.timeline[bk & (kBuckets - 1)];
    uint32_t v[kTimelineFields];
    bool hit = false;
    for (uint32_t k = 0; k < kTimelineFields; ++k) {
      uint32_t cb = 0, n = 0;
      v[k] = 0;
      if (tl_unpack(c[k], &cb, &n) && cb == bk) {
        v[k] = n;
        hit = true;
      }
    }
    if (!hit) continue;
    if (!fl) jraw(L",\n");
    fl = false;
    wchar_t b[96];
    wsprintfW(b, L"[%lu,%lu,%lu,%lu,%lu]", static_cast<unsigned long>(bk), static_cast<unsigned long>(v[0]),
              static_cast<unsigned long>(v[1]), static_cast<unsigned long>(v[2]), static_cast<unsigned long>(v[3]));
    jraw(b);
  }
  jraw(L"]}}\n");
  jflush();
}

int dump_with_dll(const Target& t, const DllImage& dll) {
  DWORD err = 0;
  OurModules m;
  if (!scan_our_modules(t.pid, nullptr, dll.path, &m, &err)) {
    return fail(kWinApi, L"снимок модулей pid %lu: ошибка %lu", t.pid, err);
  }
  if (!m.any[kProbe]) return fail(kNotLoaded, L"probe не загружена в pid %lu", t.pid);
  if (!m.ours[kProbe]) {
    return fail(kForeign, L"в pid %lu модуль с именем %s из другого каталога — не трогаю", t.pid,
                kDllNames[kProbe][kArchIndex]);
  }
  // До открытия на запись: модуль в памяти — тот же файл (RVA DtDump и DtSnapshot из файла).
  HANDLE rd = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, t.pid);
  if (rd == nullptr) return fail(kWinApi, L"OpenProcess (чтение) pid %lu: ошибка %lu", t.pid, GetLastError());
  bool same = headers_match(rd, m.base[kProbe], dll);
  CloseHandle(rd);
  if (!same) {
    return fail(kForeign, L"модуль в pid %lu не совпадает с файлом %s (пересобран?) — не трогаю", t.pid,
                kDllNames[kProbe][kArchIndex]);
  }
  HANDLE proc = nullptr;
  int rc = open_for_write(t, &proc);
  if (rc != kOk) return rc;
  DWORD code = 0;
  CallResult r = remote_call(proc, m.base[kProbe] + dll.rva_dump, nullptr, kDumpTimeoutMs, &code, &err);
  if (r == kCallTimeout) {
    rc = fail(kDumpFailed, L"DtDump в pid %lu не завершился за %lu с; снимок не читаю", t.pid, kDumpTimeoutMs / 1000);
  } else if (r == kCallError) {
    rc = fail(kWinApi, L"поток DtDump в pid %lu: ошибка %lu", t.pid, err);
  } else if (code != 0) {
    rc = fail(kDumpFailed, L"DtDump в pid %lu вернул %lu (1 — probe не активна, 2 — ошибка)", t.pid, code);
  } else {
    dt::snap::ProbeSnapshot* s = static_cast<dt::snap::ProbeSnapshot*>(
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(dt::snap::ProbeSnapshot)));
    if (s == nullptr) {
      rc = fail(kWinApi, L"нет памяти под снимок");
    } else {
      SIZE_T got = 0;
      if (!ReadProcessMemory(proc, m.base[kProbe] + dll.rva_snapshot, s, sizeof(*s), &got) || got != sizeof(*s)) {
        rc = fail(kWinApi, L"ReadProcessMemory снимка в pid %lu: ошибка %lu", t.pid, GetLastError());
      } else if (!snapshot_valid(s)) {
        rc = fail(kDumpFailed, L"снимок pid %lu не прошёл проверку (magic, версия, размер, Machine, счётчики)", t.pid);
      } else {
        print_snapshot(*s);
        rc = kOk;
      }
      HeapFree(GetProcessHeap(), 0, s);
    }
  }
  CloseHandle(proc);
  return rc;
}

// Те же проверки цели, что у выгрузки, без 25-секундного наблюдения; блокировка
// операции держится всю команду.
int cmd_dump(DWORD want) {
  Target t;
  int rc = select_target(want, &t);
  if (rc != kOk) return rc;
  rc = check_bitness(t);
  HANDLE op = nullptr;
  if (rc == kOk) rc = acquire_op_lock(t.pid, &op);
  if (rc == kOk) {
    DllImage dll;
    DllStatus ds = open_dll(kProbe, &dll);
    if (ds != kDllOk) {
      rc = fail(kBadDll, L"%s: %s (нужен для RVA DtDump/DtSnapshot)", kDllNames[kProbe][kArchIndex],
                dll_status_text(ds));
    } else {
      rc = dump_with_dll(t, dll);
      close_dll(&dll);
    }
  }
  release_op_lock(&op);
  close_target(&t);
  return rc;
}

// ---------------------------------------------------------------------------
// probe-surface (v3): пиксели одной поверхности по хешу → PNG, только для справки.
// Проверки цели, битности, блокировка и сверка заголовка модуля — как у probe-dump, без 25 с.
// DtCaptureArm(hash) (5 с) → R1 all (без R4; --no-redraw — без неё) → опрос DtCapture раз в
// 100 мс до --wait → заголовок → ReadProcessMemory ровно w*h*4 → пересчёт хеша → DtCaptureArm(0)
// на любом исходе после успешного запроса → премультипликация снята → PNG → CREATE_NEW.
// Вне хука поверхность 1С не читается: копию в DtCapture делает сам хук.

const DWORD kArmTimeoutMs = 5000;
const DWORD kCapPollMs = 100;
const DWORD kCapWaitDefaultS = 10;
const DWORD kCapWaitMaxS = 120;
const SIZE_T kCapHeaderBytes = offsetof(dt::snap::Capture, pixels);

const wchar_t* out_path_text(dt::surf::OutPath e) {
  using namespace dt::surf;
  switch (e) {
    case kPathOk: return L"ok";
    case kPathEmpty: return L"пустой путь";
    case kPathTooLong: return L"путь не короче MAX_PATH";
    case kPathNotAbsolute: return L"нужен абсолютный локальный путь «X:\\…» (без \\\\?\\ и UNC)";
    case kPathBadChar: return L"недопустимый символ (управляющие, /, *, ?, \", <, >, |)";
    case kPathStream: return L"«:» после буквы диска (альтернативный поток) не допускается";
    case kPathComponent: return L"пустой компонент, «.», «..» или имя на точку/пробел";
    case kPathDevice: return L"имя устройства Windows";
    case kPathSuffix: return L"имя файла должно оканчиваться на .png";
    case kPathUnderLoader: return L"каталог загрузчика и его подкаталоги не допускаются";
  }
  return L"?";
}

// Каталог загрузчика после разрешения ссылок, «X:\…\» с завершающим «\».
bool loader_dir(wchar_t* out) {
  wchar_t exe[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return false;
  HANDLE eh = CreateFileW(exe, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (eh == INVALID_HANDLE_VALUE) return false;
  bool ok = final_path(eh, out);
  CloseHandle(eh);
  if (!ok) return false;
  *const_cast<wchar_t*>(base_name(out)) = 0;
  return true;
}

// Реальный путь (каталог с «\» в конце) лежит под dir; регистр не учитывается.
bool real_under(const wchar_t* real, const wchar_t* dir) {
  int rl = lstrlenW(real), dl = lstrlenW(dir);
  return dl > 0 && rl >= dl && CompareStringOrdinal(real, dl, dir, dl, TRUE) == CSTR_EQUAL;
}

// Реальный путь по описателю — каталог с «\» в конце (для файла — его каталог).
bool real_dir_of(HANDLE h, bool is_file, wchar_t* out) {
  if (!final_path(h, out)) return false;
  if (is_file) {
    *const_cast<wchar_t*>(base_name(out)) = 0;
    return true;
  }
  int n = lstrlenW(out);
  if (n > 0 && out[n - 1] != L'\\') {
    if (n + 1 >= MAX_PATH) return false;
    out[n] = L'\\';
    out[n + 1] = 0;
  }
  return true;
}

// --out до любых действий над процессом: синтаксис (чистая проверка), родительский каталог
// существует и по реальному пути не под каталогом загрузчика, файла ещё нет.
int check_out_file(const wchar_t* out) {
  wchar_t dir[MAX_PATH];
  if (!loader_dir(dir)) return fail(kWinApi, L"путь загрузчика не разобран (не локальный диск или длиннее MAX_PATH)");
  dt::surf::OutPath pc = dt::surf::check_out_path(out, dir);
  if (pc != dt::surf::kPathOk) return fail(kUsage, L"--out: %s", out_path_text(pc));
  wchar_t parent[MAX_PATH];
  if (!copy_str(parent, MAX_PATH, out)) return fail(kUsage, L"--out: %s", out_path_text(dt::surf::kPathTooLong));
  *const_cast<wchar_t*>(base_name(parent)) = 0;
  DWORD attr = GetFileAttributesW(parent);
  if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
    return fail(kUsage, L"--out: родительского каталога нет");
  }
  HANDLE dh = CreateFileW(parent, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                          OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (dh == INVALID_HANDLE_VALUE) return fail(kUsage, L"--out: каталог не открыт (ошибка %lu)", GetLastError());
  wchar_t real[MAX_PATH];
  bool ok = real_dir_of(dh, false, real);
  CloseHandle(dh);
  if (!ok) return fail(kUsage, L"--out: каталог не на локальном диске «X:\\» или путь длиннее MAX_PATH");
  if (real_under(real, dir)) return fail(kUsage, L"--out: %s", out_path_text(dt::surf::kPathUnderLoader));
  if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES) return fail(kUsage, L"--out: файл уже существует");
  DWORD e = GetLastError();
  if (e != ERROR_FILE_NOT_FOUND) return fail(kUsage, L"--out: файл не проверен (ошибка %lu)", e);
  return kOk;
}

// Новый файл (CREATE_NEW); реальный каталог перепроверяется по описателю. Ошибка — файл удалён.
int write_new_file(const wchar_t* out, const uint8_t* data, size_t len) {
  wchar_t dir[MAX_PATH];
  if (!loader_dir(dir)) return fail(kWinApi, L"путь загрузчика не разобран");
  HANDLE f = CreateFileW(out, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return fail(kWinApi, L"--out: файл не создан (ошибка %lu)", GetLastError());
  wchar_t real[MAX_PATH];
  if (!real_dir_of(f, true, real) || real_under(real, dir)) {
    CloseHandle(f);
    DeleteFileW(out);
    return fail(kUsage, L"--out: реальный путь файла недопустим (каталог загрузчика или не локальный диск)");
  }
  DWORD done = 0;
  BOOL ok = len <= 0x7FFFFFFFu && WriteFile(f, data, static_cast<DWORD>(len), &done, nullptr) && done == len;
  DWORD e = ok ? 0 : GetLastError();
  CloseHandle(f);
  if (!ok) {
    DeleteFileW(out);
    return fail(kWinApi, L"--out: запись не удалась (ошибка %lu), файл удалён", e);
  }
  return kOk;
}

const wchar_t* arm_code_text(DWORD code) {
  switch (code) {
    case dt::snap::kArmInactive: return L"probe не активна";
    case dt::snap::kArmBusy: return L"хук копирует, занято";
    case dt::snap::kArmUnsupported: return L"не поддерживается (x86)";
    default: return L"неизвестный код";
  }
}

// Снять запрос (DtCaptureArm(0)); «занято» — повтор через 100 мс, до 1 с. Неудача —
// предупреждение: запрос остаётся, хук только сравнивает хеш (копия — в свой .bss).
void capture_disarm(HANDLE proc, void* fn, DWORD pid) {
  for (int i = 0; i < 10; ++i) {
    DWORD code = 0, err = 0;
    CallResult r = remote_call(proc, fn, nullptr, kArmTimeoutMs, &code, &err);
    if (r != kCallOk) {
      warn(L"предупреждение: DtCaptureArm(0) в pid %lu не выполнен (ошибка %lu); запрос захвата не снят\n", pid,
           err);
      return;
    }
    if (code != dt::snap::kArmBusy) {
      if (code != dt::snap::kArmOk) {
        warn(L"предупреждение: DtCaptureArm(0) в pid %lu вернул %lu (%s)\n", pid, code, arm_code_text(code));
      }
      return;
    }
    Sleep(kCapPollMs);
  }
  warn(L"предупреждение: запрос захвата в pid %lu не снят (хук занят)\n", pid);
}

// Опрос DtCapture до state 3; *cap — заголовок. kOk — копия готова.
int capture_wait(HANDLE proc, BYTE* addr, DWORD pid, uint64_t want, DWORD wait_s, dt::snap::Capture* cap) {
  using namespace dt::snap;
  const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(wait_s) * 1000;
  for (;;) {
    SIZE_T got = 0;
    if (!ReadProcessMemory(proc, addr, cap, kCapHeaderBytes, &got) || got != kCapHeaderBytes) {
      return fail(kWinApi, L"ReadProcessMemory DtCapture в pid %lu: ошибка %lu", pid, GetLastError());
    }
    dt::surf::CapCheck hc = dt::surf::check_capture_header(*cap, want, kMachine);
    if (hc == dt::surf::kCapHeader) {
      return fail(kDumpFailed, L"заголовок DtCapture в pid %lu не прошёл проверку (magic, версия, размер, Machine)",
                  pid);
    }
    if (hc == dt::surf::kCapHash) return fail(kDumpFailed, L"в DtCapture pid %lu чужой хеш — запрос сменился", pid);
    const long st = cap->state;
    if (st == kCapReady) return kOk;
    if (st == kCapOversize) {
      return fail(kSurfaceMissing, L"поверхность найдена, но %lux%lu больше %lu px — пиксели не скопированы",
                  static_cast<unsigned long>(cap->w), static_cast<unsigned long>(cap->h),
                  static_cast<unsigned long>(kCapPixels));
    }
    if (st != kCapArmed && st != kCapCopying) {
      return fail(kDumpFailed, L"запрос захвата в pid %lu снят без копии (state %ld)", pid, st);
    }
    if (WaitForSingleObject(proc, 0) == WAIT_OBJECT_0) return fail(kNoTarget, L"pid %lu завершился", pid);
    if (GetTickCount64() >= deadline) {
      return fail(kSurfaceMissing, L"поверхность с этим хешем не встретилась за %lu с (перерисуйте её: наведите, "
                                   L"откройте диалог, увеличьте --wait)",
                  wait_s);
    }
    Sleep(kCapPollMs);
  }
}

// Копия готова: заголовок, пиксели, хеш — в cap->pixels. kOk — проверено.
int capture_read(HANDLE proc, BYTE* addr, DWORD pid, uint64_t want, dt::snap::Capture* cap) {
  using namespace dt::surf;
  CapCheck hc = check_capture_header(*cap, want, kMachine);
  if (hc != kCapOk) {
    return fail(kDumpFailed, L"заголовок копии в pid %lu не прошёл проверку (%s)", pid,
                hc == kCapSize ? L"размер" : L"заголовок или хеш");
  }
  const SIZE_T bytes = static_cast<SIZE_T>(cap->w) * cap->h * 4;
  SIZE_T got = 0;
  if (!ReadProcessMemory(proc, addr + kCapHeaderBytes, cap->pixels, bytes, &got) || got != bytes) {
    return fail(kWinApi, L"ReadProcessMemory пикселей DtCapture в pid %lu: ошибка %lu", pid, GetLastError());
  }
  if (check_capture_pixels(cap->pixels, cap->w, cap->h, want) != kCapOk) {
    return fail(kDumpFailed, L"хеш копии в pid %lu не совпал с запрошенным (рваная копия)", pid);
  }
  return kOk;
}

// Пиксели → PNG (прямая альфа) → новый файл → строка JSON в stdout.
int capture_save(const dt::snap::Capture& cap, uint64_t want, const wchar_t* out) {
  const size_t px = static_cast<size_t>(cap.w) * cap.h;
  const size_t bound = dt::png::encode_bound(cap.w, cap.h);
  uint8_t* rgba = static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(), 0, px * 4));
  uint8_t* file = bound != 0 ? static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(), 0, bound)) : nullptr;
  int rc = kOk;
  size_t len = 0;
  if (rgba == nullptr || file == nullptr) {
    rc = fail(kWinApi, L"нет памяти под PNG");
  } else {
    dt::png::argb32_premul_to_rgba(cap.pixels, cap.w, cap.h, rgba);
    dt::png::Error e = dt::png::encode_rgba_stored(rgba, cap.w, cap.h, file, bound, &len);
    if (e != dt::png::kOk) {
      rc = fail(kWinApi, L"PNG не собран: %hs", dt::png::error_name(e));
    } else {
      rc = write_new_file(out, file, len);
    }
  }
  if (rgba != nullptr) HeapFree(GetProcessHeap(), 0, rgba);
  if (file != nullptr) HeapFree(GetProcessHeap(), 0, file);
  if (rc != kOk) return rc;
  bool f = true;
  jput(L'{');
  jkey(&f, "hash");
  jhex64(want);
  jkv(&f, "w", cap.w);
  jkv(&f, "h", cap.h);
  jkv(&f, "bytes", len);
  jraw(L"}\n");
  jflush();
  return kOk;
}

struct SurfaceArgs {
  uint64_t hash;
  const wchar_t* out;
  DWORD wait_s;
  bool redraw;
};

int surface_with_dll(const Target& t, const DllImage& dll, const SurfaceArgs& a) {
  DWORD err = 0;
  OurModules m;
  if (!scan_our_modules(t.pid, nullptr, dll.path, &m, &err)) {
    return fail(kWinApi, L"снимок модулей pid %lu: ошибка %lu", t.pid, err);
  }
  if (!m.any[kProbe]) return fail(kNotLoaded, L"probe не загружена в pid %lu", t.pid);
  if (!m.ours[kProbe]) {
    return fail(kForeign, L"в pid %lu модуль с именем %s из другого каталога — не трогаю", t.pid,
                kDllNames[kProbe][kArchIndex]);
  }
  HANDLE rd = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, t.pid);
  if (rd == nullptr) return fail(kWinApi, L"OpenProcess (чтение) pid %lu: ошибка %lu", t.pid, GetLastError());
  bool same = headers_match(rd, m.base[kProbe], dll);
  CloseHandle(rd);
  if (!same) {
    return fail(kForeign, L"модуль в pid %lu не совпадает с файлом %s (пересобран?) — не трогаю", t.pid,
                kDllNames[kProbe][kArchIndex]);
  }
  dt::snap::Capture* cap =
      static_cast<dt::snap::Capture*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(dt::snap::Capture)));
  if (cap == nullptr) return fail(kWinApi, L"нет памяти под копию");
  HANDLE proc = nullptr;
  int rc = open_for_write(t, &proc);
  if (rc != kOk) {
    HeapFree(GetProcessHeap(), 0, cap);
    return rc;
  }
  void* arm = m.base[kProbe] + dll.rva_cap_arm;
  BYTE* addr = m.base[kProbe] + dll.rva_capture;
  DWORD code = 0;
  // На x86 аргумент потока 32-битный: DLL отвечает kArmUnsupported, хеш не используется.
  CallResult r =
      remote_call(proc, arm, reinterpret_cast<void*>(static_cast<uintptr_t>(a.hash)), kArmTimeoutMs, &code, &err);
  if (r == kCallTimeout) {
    rc = fail(kDumpFailed, L"DtCaptureArm в pid %lu не завершился за %lu с", t.pid, kArmTimeoutMs / 1000);
  } else if (r == kCallError) {
    rc = fail(kWinApi, L"поток DtCaptureArm в pid %lu: ошибка %lu", t.pid, err);
  } else if (code != dt::snap::kArmOk) {
    rc = fail(kDumpFailed, L"DtCaptureArm в pid %lu вернул %lu (%s)", t.pid, code, arm_code_text(code));
  } else {
    if (a.redraw) {
      RedrawReport rep;
      if (run_redraw(t, kMechR1, kScopeAll, false, &rep) != kOk) {
        warn(L"предупреждение: R1 не завершена (окон: %d), жду поверхность дальше\n", rep.done);
      }
    }
    rc = capture_wait(proc, addr, t.pid, a.hash, a.wait_s, cap);
    if (rc == kOk) rc = capture_read(proc, addr, t.pid, a.hash, cap);
    capture_disarm(proc, arm, t.pid);
    if (rc == kOk) rc = capture_save(*cap, a.hash, a.out);
  }
  CloseHandle(proc);
  HeapFree(GetProcessHeap(), 0, cap);
  return rc;
}

int cmd_surface(const SurfaceArgs& a, DWORD want) {
  int rc = check_out_file(a.out);
  if (rc != kOk) return rc;
  Target t;
  rc = select_target(want, &t);
  if (rc != kOk) return rc;
  rc = check_bitness(t);
  HANDLE op = nullptr;
  if (rc == kOk) rc = acquire_op_lock(t.pid, &op);
  if (rc == kOk) {
    DllImage dll;
    DllStatus ds = open_dll(kProbe, &dll);
    if (ds == kDllOk && (dll.rva_cap_arm == 0 || dll.rva_capture == 0)) {
      close_dll(&dll);
      ds = kDllNoCaptureExport;
    }
    if (ds != kDllOk) {
      rc = fail(kBadDll, L"%s: %s (нужен для RVA DtCaptureArm/DtCapture)", kDllNames[kProbe][kArchIndex],
                dll_status_text(ds));
    } else {
      rc = surface_with_dll(t, dll, a);
      close_dll(&dll);
    }
  }
  release_op_lock(&op);
  close_target(&t);
  return rc;
}

// ---------------------------------------------------------------------------
// Счётчики темы: ReadProcessMemory(DtThemeStats) по RVA из файла → проверка → вывод.
// Только числа и имена кодов; адресов, путей, текста и цветов 1С в структуре нет.

bool read_theme_stats(HANDLE proc, BYTE* base, const DllImage& dll, dt::tstat::ThemeStats* s) {
  using namespace dt::tstat;
  ZeroMemory(s, sizeof(*s));
  if (dll.rva_stats == 0) return false;
  SIZE_T got = 0;
  if (!ReadProcessMemory(proc, base + dll.rva_stats, s, sizeof(*s), &got) || got != sizeof(*s)) return false;
  if (s->magic != kMagic || s->version != kVersion || s->size != sizeof(ThemeStats) || s->machine != kMachine) {
    return false;
  }
  s->where[sizeof(s->where) - 1] = 0;
  return true;
}

const char* name_at(const char* const* names, uint32_t count, uint32_t v) { return v < count ? names[v] : "unknown"; }

const uint32_t kPatchJournalFull = 8;  // индекс journal_full в dt::snap::kPatchStatNames
const uint32_t kPatchJournal = 10;     // индекс journal
static_assert(dt::tstat::kPatchStats == dt::snap::kPatchStats, "tstat: patch stats out of sync");

// Значки (M7): этап не ok — строка-предупреждение в stderr (тема при этом работает).
void warn_theme_icons(const dt::tstat::ThemeStats& s) {
  using namespace dt::tstat;
  if (s.icon_stage == kIconOk) return;
  warn(L"предупреждение: значки не загружены, хук %hs выключен: этап %hs, статус %hs, json %lu @%lu, png %hs, "
       L"запись %ld, Win32 %lu",
       kHookNames[kHookPatternSurface], name_at(kIconStageNames, kIconStages, s.icon_stage),
       name_at(kIconStatusNames, kIconStatuses, s.icon_status), static_cast<unsigned long>(s.icon_json_error),
       static_cast<unsigned long>(s.icon_json_offset), name_at(kPngErrorNames, kPngErrors, s.icon_png_error),
       s.icon_index == 0xFF ? -1L : static_cast<long>(s.icon_index), static_cast<unsigned long>(s.icon_win32));
  bool none = true;
  for (uint32_t k = 0; k < kIconGetters; ++k) {
    if (!(s.icon_getters_missing & (1u << k))) continue;
    warn(L"%s %hs", none ? L"; нет функций:" : L"", kIconGetterNames[k]);
    none = false;
  }
  warn(L"\n");
}

// load при коде ≠ 0: одна строка в stderr. where — путь в palette.json из нашего разборщика;
// выводятся только печатные ASCII.
void print_theme_start_failed(const dt::tstat::ThemeStats& s) {
  using namespace dt::tstat;
  wchar_t where[sizeof(s.where)];
  uint32_t i = 0;
  for (; i + 1 < sizeof(s.where) && s.where[i]; ++i) {
    char c = s.where[i];
    where[i] = (c >= 0x20 && c < 0x7F) ? static_cast<wchar_t>(c) : L'_';
  }
  where[i] = 0;
  warn(L"диагностика темы: DtStart %lu; палитра: этап %hs, статус %hs, Win32 %lu, json %lu @%lu, место «%s», "
       L"%lu байт\n",
       static_cast<unsigned long>(s.start_code), name_at(kPaletteStageNames, kPalStages, s.palette_stage),
       name_at(kPaletteStatusNames, kPaletteStatuses, s.palette_status), static_cast<unsigned long>(s.palette_win32),
       static_cast<unsigned long>(s.json_error), static_cast<unsigned long>(s.json_offset), where,
       static_cast<unsigned long>(s.palette_bytes));
  warn(L"  хуки:");
  for (uint32_t k = 0; k < kHooks; ++k) {
    warn(L" %hs=%hs/%hs", kHookNames[k], name_at(kHookStateNames, 4, s.hook_state[k]),
         name_at(dt::snap::kPatchStatusNames, dt::snap::kPatchStatusCount, s.hook_patch[k]));
  }
  warn(L"\n  нет геттеров:");
  bool none = true;
  for (uint32_t k = 0; k < kGetters; ++k) {
    if (!(s.getters_missing & (1u << k))) continue;
    warn(L" %hs", kGetterNames[k]);
    none = false;
  }
  warn(L"%s; grphcs.dll: %s; журнал %lu, journal_full %lu\n", none ? L" —" : L"", s.grphcs ? L"есть" : L"нет",
       static_cast<unsigned long>(s.patch[kPatchJournal]), static_cast<unsigned long>(s.patch[kPatchJournalFull]));
  if (s.icon_stage != kIconNone) warn_theme_icons(s);
}

// load при успехе: одна строка в stdout.
void print_theme_started(const dt::tstat::ThemeStats& s) {
  using namespace dt::tstat;
  say(L"тема: хуки");
  for (uint32_t k = 0; k < kHooks; ++k) {
    say(L" %hs=%hs", kHookNames[k], name_at(kHookStateNames, 4, s.hook_state[k]));
  }
  say(L"; значки: %lu; журнал %lu, journal_full %lu; grphcs.dll: %s; DtStart %lu мс\n",
      static_cast<unsigned long>(s.icons_loaded), static_cast<unsigned long>(s.patch[kPatchJournal]),
      static_cast<unsigned long>(s.patch[kPatchJournalFull]), s.grphcs ? L"есть" : L"нет",
      static_cast<unsigned long>(s.start_ms));
  warn_theme_icons(s);
}

// theme-stats и unload: JSON в stdout, только числа и имена кодов.
void print_theme_stats(const dt::tstat::ThemeStats& s) {
  using namespace dt::tstat;
  bool top = true;
  jput(L'{');
  jkv(&top, "schema", s.version);
  jkey(&top, "arch");
  jput(L'"');
  jraw(kArch);
  jput(L'"');
  jkv(&top, "active", s.active);
  jkv(&top, "start_code", s.start_code);
  jkv(&top, "start_ms", s.start_ms);
  ULONGLONG now = GetTickCount64();
  jkv(&top, "uptime_ms", now >= s.start_tick ? now - s.start_tick : 0);
  jkv(&top, "qpc_freq", s.qpc_freq);
  jkv(&top, "grphcs", s.grphcs);
  jraw(L"\n");

  jkey(&top, "palette");
  bool f = true;
  jput(L'{');
  jkey(&f, "stage");
  jstr(name_at(kPaletteStageNames, kPalStages, s.palette_stage));
  jkey(&f, "status");
  jstr(name_at(kPaletteStatusNames, kPaletteStatuses, s.palette_status));
  jkv(&f, "win32", s.palette_win32);
  jkv(&f, "json_error", s.json_error);
  jkv(&f, "json_offset", s.json_offset);
  jkv(&f, "bytes", s.palette_bytes);
  jput(L'}');
  jraw(L"\n");

  jkey(&top, "icons");
  f = true;
  jput(L'{');
  jkey(&f, "stage");
  jstr(name_at(kIconStageNames, kIconStages, s.icon_stage));
  jkey(&f, "status");
  jstr(name_at(kIconStatusNames, kIconStatuses, s.icon_status));
  jkv(&f, "json_error", s.icon_json_error);
  jkv(&f, "json_offset", s.icon_json_offset);
  jkey(&f, "png_error");
  jstr(name_at(kPngErrorNames, kPngErrors, s.icon_png_error));
  jkey(&f, "index");
  if (s.icon_index == 0xFF) {
    jraw(L"null");
  } else {
    ju64(s.icon_index);
  }
  jkv(&f, "win32", s.icon_win32);
  jkv(&f, "loaded", s.icons_loaded);
  jkey(&f, "getters_missing");
  jput(L'[');
  bool gm = true;
  for (uint32_t k = 0; k < kIconGetters; ++k) {
    if (!(s.icon_getters_missing & (1u << k))) continue;
    if (!gm) jput(L',');
    gm = false;
    jstr(kIconGetterNames[k]);
  }
  jput(L']');
  // Только ненулевые подмены (записей до 64): [{"index":i,"count":n}], по возрастанию index.
  jkey(&f, "hits");
  jput(L'[');
  bool hf = true;
  for (uint32_t k = 0; k < kMaxIcons; ++k) {
    if (s.icon_hits[k] == 0) continue;
    if (!hf) jput(L',');
    hf = false;
    bool g = true;
    jput(L'{');
    jkv(&g, "index", k);
    jkv(&g, "count", s.icon_hits[k]);
    jput(L'}');
  }
  jput(L']');
  jput(L'}');
  jraw(L"\n");

  jkey(&top, "hooks");
  f = true;
  jput(L'{');
  for (uint32_t k = 0; k < kHooks; ++k) {
    const HookCounters& h = s.hooks[k];
    jkey(&f, kHookNames[k]);
    bool g = true;
    jput(L'{');
    jkey(&g, "state");
    jstr(name_at(kHookStateNames, 4, s.hook_state[k]));
    jkey(&g, "patch");
    jstr(name_at(dt::snap::kPatchStatusNames, dt::snap::kPatchStatusCount, s.hook_patch[k]));
    jkv(&g, "calls", h.calls);
    jkv(&g, "swapped", h.swapped);
    jkv(&g, "samples", h.samples);
    jkv(&g, "self_ticks", h.self_ticks);
    jkv(&g, "orig_ticks", h.orig_ticks);
    jput(L'}');
  }
  jput(L'}');
  jkey(&top, "getters_missing");
  jput(L'[');
  f = true;
  for (uint32_t k = 0; k < kGetters; ++k) {
    if (!(s.getters_missing & (1u << k))) continue;
    if (!f) jput(L',');
    f = false;
    jstr(kGetterNames[k]);
  }
  jput(L']');
  jraw(L"\n");

  jkey(&top, "patch");
  f = true;
  jput(L'{');
  for (uint32_t k = 0; k < kPatchStats; ++k) jkv(&f, dt::snap::kPatchStatNames[k], s.patch[k]);
  jput(L'}');
  jkey(&top, "counters");
  f = true;
  jput(L'{');
  for (uint32_t c = 0; c < kCounters; ++c) jkv(&f, kCounterNames[c], s.counters[c]);
  jput(L'}');
  jraw(L"\n");

  jkey(&top, "how_sampled");
  f = true;
  jput(L'{');
  for (uint32_t r = 0; r < kRoles; ++r) {
    jkey(&f, kRoleNames[r]);
    bool g = true;
    jput(L'{');
    for (uint32_t h = 0; h < kHows; ++h) jkv(&g, kHowNames[h], s.how_sampled[r][h]);
    jput(L'}');
  }
  jraw(L"}}\n");
  jflush();
}

int theme_stats_with_dll(const Target& t, const DllImage& dll) {
  DWORD err = 0;
  OurModules m;
  if (!scan_our_modules(t.pid, dll.path, nullptr, &m, &err)) {
    return fail(kWinApi, L"снимок модулей pid %lu: ошибка %lu", t.pid, err);
  }
  if (!m.any[kTheme]) return fail(kNotLoaded, L"тема не загружена в pid %lu", t.pid);
  if (!m.ours[kTheme]) {
    return fail(kForeign, L"в pid %lu модуль с именем %s из другого каталога — не трогаю", t.pid,
                kDllNames[kTheme][kArchIndex]);
  }
  HANDLE rd = nullptr;
  int rc = open_for_read(t, &rd);
  if (rc != kOk) return rc;
  // Модуль в памяти — тот же файл: RVA DtThemeStats берётся из файла.
  if (!headers_match(rd, m.base[kTheme], dll)) {
    CloseHandle(rd);
    return fail(kForeign, L"модуль в pid %lu не совпадает с файлом %s (пересобран?) — не трогаю", t.pid,
                kDllNames[kTheme][kArchIndex]);
  }
  dt::tstat::ThemeStats s;
  if (!read_theme_stats(rd, m.base[kTheme], dll, &s)) {
    rc = fail(kDumpFailed, L"счётчики темы в pid %lu не прошли проверку (magic, версия, размер, Machine)", t.pid);
  } else {
    print_theme_stats(s);
    rc = kOk;
  }
  CloseHandle(rd);
  return rc;
}

// Те же проверки цели и блокировка операции, что у probe-dump, без 25-секундного наблюдения;
// удалённого потока нет, процесс открывается только на чтение.
int cmd_theme_stats(DWORD want) {
  Target t;
  int rc = select_target(want, &t);
  if (rc != kOk) return rc;
  rc = check_bitness(t);
  HANDLE op = nullptr;
  if (rc == kOk) rc = acquire_op_lock(t.pid, &op);
  if (rc == kOk) {
    DllImage dll;
    DllStatus ds = open_dll(kTheme, &dll);
    if (ds != kDllOk) {
      rc = fail(kBadDll, L"%s: %s (нужен для RVA DtThemeStats)", kDllNames[kTheme][kArchIndex], dll_status_text(ds));
    } else {
      rc = theme_stats_with_dll(t, dll);
      close_dll(&dll);
    }
  }
  release_op_lock(&op);
  close_target(&t);
  return rc;
}

// ---------------------------------------------------------------------------
// Состояние: без заголовков окон

const wchar_t* module_text(const OurModules& m, Kind k) {
  if (!m.any[k]) return L"нет";
  if (m.ours[k] && m.foreign[k]) return L"загружена (наш файл и модуль с тем же именем из другого каталога)";
  if (m.ours[k]) return L"загружена (наш файл)";
  if (m.expect[k] == nullptr) return L"модуль есть (путь не сверен: нет своей DLL)";
  return L"модуль с нашим именем из другого каталога";
}

struct StatusTally {
  int targets;
  DWORD target_pid;
  const wchar_t* expect[2];
};

void status_one(DWORD pid, StatusTally* st) {
  Target t;
  DWORD err = 0;
  switch (inspect(pid, &t, &err)) {
    case kInspGone: say(L"pid %lu: процесса нет\n", pid); return;
    case kInspDenied: say(L"pid %lu: нет доступа к сведениям (ошибка %lu)\n", pid, err); return;
    case kInspError: say(L"pid %lu: ошибка сведений %lu\n", pid, err); return;
    case kInspNotImage: say(L"pid %lu: не %s\n", pid, kImageName); return;
    case kInspOk: break;
  }
  say(L"pid %lu: %s %s, возраст %lu с, видимых окон верхнего уровня: %d, «Конфигуратор»: %s\n", pid, kImageName,
      machine_name(t.machine), static_cast<DWORD>(process_age_ms(t.created) / 1000), t.win.visible,
      t.win.match != nullptr ? L"есть" : L"нет");
  Guard g = guard_state(pid, &err);
  // Память цели (снимок модулей) — только после проверок образа, окна и битности.
  if (t.win.match == nullptr) {
    say(L"  модули: не проверялись (не цель); объект активности: %s\n", guard_text(g));
  } else if (t.machine != kMachine) {
    const wchar_t* tm = machine_name(t.machine);
    if (t.machine == IMAGE_FILE_MACHINE_I386 || t.machine == IMAGE_FILE_MACHINE_AMD64) {
      say(L"  модули: не проверялись (битность цели %s, загрузчика %s — запустите cfgdark_%s); "
          L"объект активности: %s\n", tm, kArch, tm, guard_text(g));
    } else {
      say(L"  модули: не проверялись (битность цели %s, загрузчика %s); объект активности: %s\n", tm, kArch,
          guard_text(g));
    }
  } else {
    OurModules m;
    if (scan_our_modules(pid, st->expect[kTheme], st->expect[kProbe], &m, &err)) {
      say(L"  тема: %s; probe: %s; объект активности: %s\n", module_text(m, kTheme), module_text(m, kProbe),
          guard_text(g));
    } else {
      say(L"  модули: снимок не снят (ошибка %lu); объект активности: %s\n", err, guard_text(g));
    }
  }
  if (t.win.match != nullptr) {
    ++st->targets;
    st->target_pid = pid;
  }
  close_target(&t);
}

int cmd_status(DWORD want) {
  say(L"загрузчик: %s\n", kArch);
  DllImage dll[2];
  StatusTally st = {0, 0, {nullptr, nullptr}};
  for (int k = 0; k < 2; ++k) {
    DllStatus ds = open_dll(static_cast<Kind>(k), &dll[k]);
    say(L"%s: %s\n", kDllNames[k][kArchIndex], dll_status_text(ds));
    if (ds == kDllOk) {
      close_dll(&dll[k]);
      st.expect[k] = dll[k].path;
    }
  }
  if (want != 0) {
    status_one(want, &st);
  } else {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return fail(kWinApi, L"снимок процессов: ошибка %lu", GetLastError());
    int seen = 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
      if (!ieq(pe.szExeFile, kImageName)) continue;
      ++seen;
      status_one(pe.th32ProcessID, &st);
    }
    CloseHandle(snap);
    if (seen == 0) say(L"%s не запущен\n", kImageName);
  }
  if (st.targets == 0) {
    say(L"цель: нет\n");
    return kNoTarget;
  }
  if (st.targets > 1) {
    say(L"цель: неоднозначна (%d), нужен --pid\n", st.targets);
    return kAmbiguous;
  }
  say(L"цель: pid %lu\n", st.target_pid);
  return kOk;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc < 2) return usage();
  DWORD pid = 0;
  const wchar_t* pos = nullptr;    // механизм redraw
  const wchar_t* scope = nullptr;  // --scope redraw
  const wchar_t* out = nullptr;    // --out probe-surface
  const wchar_t* wait = nullptr;   // --wait probe-surface
  bool list = false, no_redraw = false;
  for (int i = 2; i < argc; ++i) {
    const wchar_t* a = argv[i];
    if (eq(a, L"--pid") && pid == 0 && i + 1 < argc && parse_pid(argv[i + 1], &pid)) {
      ++i;
      continue;
    }
    if (eq(a, L"--scope") && scope == nullptr && i + 1 < argc) {
      scope = argv[++i];
      continue;
    }
    if (eq(a, L"--out") && out == nullptr && i + 1 < argc) {
      out = argv[++i];
      continue;
    }
    if (eq(a, L"--wait") && wait == nullptr && i + 1 < argc) {
      wait = argv[++i];
      continue;
    }
    if (eq(a, L"--list") && !list) {
      list = true;
      continue;
    }
    if (eq(a, L"--no-redraw") && !no_redraw) {
      no_redraw = true;
      continue;
    }
    if (pos == nullptr && a[0] != L'-') {
      pos = a;
      continue;
    }
    warn(L"неверный аргумент: %s\n", a);
    return usage();
  }
  const wchar_t* cmd = argv[1];
  const bool is_redraw = eq(cmd, L"redraw");
  const bool is_surface = eq(cmd, L"probe-surface");
  if (!is_redraw && (scope != nullptr || list)) {
    warn(L"--scope и --list — только у redraw\n");
    return usage();
  }
  if (!is_redraw && !is_surface && pos != nullptr) {
    warn(L"позиционный аргумент — только у redraw (механизм) и probe-surface (хеш)\n");
    return usage();
  }
  if (!is_surface && (out != nullptr || wait != nullptr)) {
    warn(L"--out и --wait — только у probe-surface\n");
    return usage();
  }
  if (no_redraw && !eq(cmd, L"load") && !eq(cmd, L"unload") && !is_surface) {
    warn(L"--no-redraw — только у load, unload и probe-surface\n");
    return usage();
  }
  if (is_surface) {
    SurfaceArgs sa = {0, out, kCapWaitDefaultS, !no_redraw};
    char hex[17];
    int n = 0;
    for (; pos != nullptr && pos[n] != 0 && n < 17; ++n) {
      hex[n] = pos[n] < 0x80 ? static_cast<char>(pos[n]) : '?';
    }
    if (pos == nullptr || n != 16 || !dt::hash_from_hex(hex, 16, &sa.hash) || sa.hash == 0) {
      warn(L"probe-surface: нужен хеш — 16 hex-цифр, не ноль (поле hash из ext_surfaces)\n");
      return usage();
    }
    if (out == nullptr) {
      warn(L"probe-surface: нужен --out X:\\путь\\файл.png\n");
      return usage();
    }
    if (wait != nullptr) {
      DWORD w = 0;
      if (!parse_pid(wait, &w) || w > kCapWaitMaxS) {
        warn(L"probe-surface: --wait — целое 1…%lu\n", kCapWaitMaxS);
        return usage();
      }
      sa.wait_s = w;
    }
    return cmd_surface(sa, pid);
  }
  if (is_redraw) {
    int mech = -1;
    for (int m = 0; m < kMechCount && pos != nullptr; ++m) {
      if (ieq(pos, kMechNames[m])) mech = m;
    }
    if (mech < 0) {
      warn(L"redraw: нужен механизм list, R1, R2, R3, R3x, R4 или R5\n");
      return usage();
    }
    int sc = kMechScope[mech];
    if (scope != nullptr) {
      sc = -1;
      for (int s = 0; s < kScopeCount; ++s) {
        if (eq(scope, kScopeNames[s])) sc = s;
      }
      if (sc < 0) {
        warn(L"redraw: область all, top, child или webkit\n");
        return usage();
      }
    }
    if (mech == kMechR5 && sc == kScopeAll) {
      warn(L"redraw: R5 с областью all не допускается\n");
      return usage();
    }
    return cmd_redraw(mech, sc, list || mech == kMechList, pid);
  }
  if (eq(cmd, L"load")) return cmd_load(kTheme, pid, !no_redraw);
  if (eq(cmd, L"unload")) return cmd_unload(kTheme, pid, !no_redraw);
  if (eq(cmd, L"probe-load")) return cmd_load(kProbe, pid, true);
  if (eq(cmd, L"probe-unload")) return cmd_unload(kProbe, pid, true);
  if (eq(cmd, L"status")) return cmd_status(pid);
  if (eq(cmd, L"probe-dump")) return cmd_dump(pid);
  if (eq(cmd, L"theme-stats")) return cmd_theme_stats(pid);
  if (!eq(cmd, L"help") && !eq(cmd, L"--help") && !eq(cmd, L"-h") && !eq(cmd, L"/?")) {
    warn(L"неизвестная команда: %s\n", cmd);
  }
  return usage();
}
