// SPDX-License-Identifier: MIT
#include "core/icons.h"

#include <string.h>

#include "core/hash.h"
#include "core/json.h"

namespace dt {
namespace icons {
namespace {

const char kHashName[] = "fnv1a64-argb32-v1";
const char kDir[] = "icons/";
const char kExt[] = ".png";

void set(Diag* d, Status s, uint8_t index) {
  if (d == nullptr) return;
  d->status = s;
  d->index = index;
}

bool str_is(const json::Value* v, const char* s) {
  size_t n = strlen(s);
  return v != nullptr && v->type == json::kString && v->count == n && memcmp(v->str, s, n) == 0;
}

bool as_side(const json::Value* v, uint32_t* out) {
  if (v == nullptr || v->type != json::kNumber) return false;
  double d = v->number;
  if (!(d >= kMinSide && d <= kMaxSide)) return false;  // NaN — ложь
  uint32_t i = static_cast<uint32_t>(d);
  if (static_cast<double>(i) != d) return false;
  *out = i;
  return true;
}

// Все ключи объекта из списка, все обязательные.
Status check_keys(const json::Value* obj, const char* const* keys, size_t n) {
  for (const json::Value* m = obj->child; m != nullptr; m = m->next) {
    bool known = false;
    for (size_t i = 0; i < n; ++i) {
      if (json::key_is(m, keys[i])) known = true;
    }
    if (!known) return kErrUnknownKey;
  }
  for (size_t i = 0; i < n; ++i) {
    if (json::find(obj, keys[i]) == nullptr) return kErrMissing;
  }
  return kOk;
}

char upper(char c) { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c; }

// Имя устройства Windows: часть имени до первой точки.
bool is_device(const char* s, size_t len) {
  size_t n = 0;
  while (n < len && s[n] != '.') ++n;
  char u[5] = {0, 0, 0, 0, 0};
  if (n < 3 || n > 4) return false;
  for (size_t i = 0; i < n; ++i) u[i] = upper(s[i]);
  if (n == 3) {
    return memcmp(u, "CON", 3) == 0 || memcmp(u, "PRN", 3) == 0 || memcmp(u, "AUX", 3) == 0 ||
           memcmp(u, "NUL", 3) == 0;
  }
  return (memcmp(u, "COM", 3) == 0 || memcmp(u, "LPT", 3) == 0) && u[3] >= '1' && u[3] <= '9';
}

}  // namespace

bool valid_png_path(const char* s, size_t len) {
  const size_t dir = sizeof(kDir) - 1, ext = sizeof(kExt) - 1;
  if (s == nullptr || len >= kMaxPath || len <= dir + ext) return false;
  if (memcmp(s, kDir, dir) != 0 || memcmp(s + len - ext, kExt, ext) != 0) return false;
  const char* name = s + dir;
  const size_t n = len - dir;
  for (size_t i = 0; i < n; ++i) {
    char c = name[i];
    bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
              c == '.' || c == '-';
    if (!ok) return false;
    if (c == '.' && i + 1 < n && name[i + 1] == '.') return false;
  }
  if (name[0] == '.') return false;  // ".png" — имени нет
  return !is_device(name, n);
}

bool parse(const char* text, size_t len, Table* out, Diag* d) {
  memset(out, 0, sizeof(*out));
  if (d != nullptr) {
    memset(d, 0, sizeof(*d));
    d->index = 0xFF;
  }
  if (len > kMaxFile) {
    if (d != nullptr) d->json_error = json::kErrTooLarge;
    set(d, kErrJson, 0xFF);
    return false;
  }
  json::Document doc;
  json::Error je = json::parse(text, len, &doc);
  if (je != json::kOk) {
    if (d != nullptr) {
      d->json_error = static_cast<uint8_t>(je);
      d->json_offset = doc.error_offset;
    }
    set(d, kErrJson, 0xFF);
    return false;
  }
  Status st = kOk;
  uint8_t at = 0xFF;
  const json::Value* root = doc.root;
  do {
    if (root->type != json::kObject) {
      st = kErrSchema;
      break;
    }
    static const char* const kRootKeys[] = {"schema", "hash", "icons"};
    st = check_keys(root, kRootKeys, 3);
    if (st != kOk) break;
    const json::Value* schema = json::find(root, "schema");
    if (schema->type != json::kNumber || schema->number != 1.0 || !str_is(json::find(root, "hash"), kHashName)) {
      st = kErrSchema;
      break;
    }
    const json::Value* arr = json::find(root, "icons");
    if (arr->type != json::kArray) {
      st = kErrType;
      break;
    }
    if (arr->count > kMaxIcons) {
      st = kErrTooMany;
      break;
    }
    static const char* const kKeys[] = {"hash", "w", "h", "png"};
    uint32_t i = 0;
    uint32_t total = 0;  // сумма w*h принятых записей
    for (const json::Value* e = arr->child; e != nullptr && st == kOk; e = e->next, ++i) {
      at = static_cast<uint8_t>(i);
      if (e->type != json::kObject) {
        st = kErrType;
        break;
      }
      st = check_keys(e, kKeys, 4);
      if (st != kOk) break;
      Entry& en = out->e[i];
      const json::Value* h = json::find(e, "hash");
      if (h->type != json::kString || !hash_from_hex(h->str, h->count, &en.hash)) {
        st = kErrHash;
        break;
      }
      if (!as_side(json::find(e, "w"), &en.w) || !as_side(json::find(e, "h"), &en.h)) {
        st = kErrSize;
        break;
      }
      const uint32_t area = en.w * en.h;  // ≤ 256*256: без переполнения
      if (area > kMaxArea) {
        st = kErrSize;
        break;
      }
      if (area > kMaxTotalArea - total) {
        st = kErrTooMany;
        break;
      }
      total += area;
      const json::Value* p = json::find(e, "png");
      if (p->type != json::kString || !valid_png_path(p->str, p->count)) {
        st = kErrPath;
        break;
      }
      memcpy(en.png, p->str, p->count);
      en.png[p->count] = 0;
      for (uint32_t j = 0; j < i; ++j) {
        if (out->e[j].hash == en.hash) st = kErrDuplicate;
      }
      if (st != kOk) break;
      out->count = i + 1;
    }
    if (st == kOk) at = 0xFF;
  } while (false);
  json::release(&doc);
  if (st != kOk) {
    memset(out, 0, sizeof(*out));
    set(d, st, at);
    return false;
  }
  return true;
}

const char* status_name(Status s) {
  switch (s) {
    case kOk: return "ok";
    case kErrJson: return "json";
    case kErrSchema: return "schema";
    case kErrType: return "type";
    case kErrMissing: return "missing";
    case kErrUnknownKey: return "unknown_key";
    case kErrHash: return "hash";
    case kErrSize: return "size";
    case kErrPath: return "path";
    case kErrTooMany: return "too_many";
    case kErrDuplicate: return "duplicate";
    case kStatuses: break;
  }
  return "unknown";
}

}  // namespace icons
}  // namespace dt
