// SPDX-License-Identifier: MIT
// Таблица значков (M7) без WinAPI: разбор icons.json и проверка пути PNG.
// Формат: {"schema":1,"hash":"fnv1a64-argb32-v1","icons":[{"hash":"<16 hex>","w":16,"h":16,
// "png":"icons/<имя>.png"}]}. Хеш — core/hash.h (hash_argb32, тот же путь, что у probe).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace dt {
namespace icons {

// Шаг 2 «Кнопок диалогов»: шкуры кнопок, вкладок, флажков (стороны 1…256 — предел core/png).
// Пик памяти DtStart ≈ сумма площадей × 4 плюс один декодируемый PNG.
const uint32_t kMaxIcons = 64;
const uint32_t kMinSide = 1;
const uint32_t kMaxSide = 256;
const uint32_t kMaxArea = 65536;        // w*h одной записи
const uint32_t kMaxTotalArea = 262144;  // сумма w*h всех записей (≈ 1 МБ поверхностей cairo)
const size_t kMaxFile = 64 * 1024;      // icons.json
const size_t kMaxPngFile = 256 * 1024;  // каждый PNG
const size_t kMaxPath = 64;         // "icons/<имя>.png" с нулём

enum Status : uint8_t {
  kOk = 0,
  kErrJson,        // json::parse — код в Diag::json_error
  kErrSchema,      // корень не объект, schema ≠ 1, hash ≠ "fnv1a64-argb32-v1"
  kErrType,        // неверный тип узла
  kErrMissing,     // нет обязательного ключа
  kErrUnknownKey,  // лишний ключ
  kErrHash,        // хеш не 16 шестнадцатеричных цифр
  kErrSize,        // w/h вне 1…256, не целое или w*h > kMaxArea; PNG не совпал по размеру (DtStart)
  kErrPath,        // путь PNG не icons/<[A-Za-z0-9_.-]>.png
  kErrTooMany,     // записей больше kMaxIcons (запись 0xFF) или сумма w*h > kMaxTotalArea (запись — где превышено)
  kErrDuplicate,   // повтор хеша
  kStatuses
};

struct Entry {
  uint64_t hash;  // хеш исходного значка 1С (fnv1a64-argb32-v1)
  uint32_t w;
  uint32_t h;
  char png[kMaxPath];  // проверенный относительный путь с '/', ASCII с нулём
};

struct Table {
  uint32_t count;
  Entry e[kMaxIcons];
};

struct Diag {
  Status status;
  uint8_t json_error;    // dt::json::Error
  uint8_t index;         // номер записи с ошибкой, 0xFF — не запись
  uint32_t json_offset;
};

// Ложь — *out пуст (count 0), причина в *d (d может быть nullptr).
bool parse(const char* text, size_t len, Table* out, Diag* d);

// Путь PNG: ровно "icons/" + имя из [A-Za-z0-9_.-] + ".png"; без "..", без имён устройств
// Windows (CON, PRN, AUX, NUL, COM1–9, LPT1–9 до первой точки), длина < kMaxPath.
bool valid_png_path(const char* s, size_t len);

const char* status_name(Status s);

}  // namespace icons
}  // namespace dt
