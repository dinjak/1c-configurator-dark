// SPDX-License-Identifier: MIT
// Коды DtStart, общие для DLL (probe; тема — с M4) и загрузчика. Только константы.
//
// Флаг kStartKeepLoaded: DtStart не удался, а поток не вышел из хука за время
// ожидания — DLL держит ссылку на cairo.dll и защиту от повтора, и выгружать её
// FreeLibrary нельзя. Загрузчик отвечает кодом выхода 19 без FreeLibrary;
// восстановление — обычный unload / probe-unload (DtStop дождётся потока).
#pragma once
#include <stdint.h>

namespace dt {

const uint32_t kStartOk = 0;
const uint32_t kStartAlready = 1;  // в процессе уже активна тема или probe
const uint32_t kStartError = 2;
const uint32_t kStartKeepLoaded = 0x100;

inline bool start_keep_loaded(uint32_t code) { return (code & kStartKeepLoaded) != 0; }
inline uint32_t start_reason(uint32_t code) { return code & ~kStartKeepLoaded; }

}  // namespace dt
