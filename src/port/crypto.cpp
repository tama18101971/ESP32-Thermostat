/**
 * crypto.cpp — выбор источника SHA-1 и обёртки port::.
 *
 * Сами алгоритмы лежат в crypto_portable.h: там нет ничего платформенного,
 * поэтому их можно собирать и проверять на хосте. Здесь решается только одно:
 * чем считать SHA-1 на конкретной платформе.
 */
#include "crypto.h"
#include "target.h"
#include "crypto_portable.h"

#if defined(TH_PLATFORM_ESP8266)
// Arduino.h обязан идти ПЕРЕД Hash.h: тот объявляет функции, возвращающие
// String, и без Arduino.h тип String не определён.
#  include <Arduino.h>
#  include <Hash.h>
#endif

namespace port {

#if defined(TH_PLATFORM_ESP8266)

void sha1(const void* data, size_t len, uint8_t digest[20]) {
    // Ядерная реализация ESP8266. Свой алгоритм на этой платформе не нужен:
    // зачем дублировать проверенное ядром ради единообразия, если результат
    // у обоих одинаков по определению? Равенство проверяет нативный тест.
    ::sha1(reinterpret_cast<const uint8_t*>(data), len, digest);
}

#else  // ESP32

void sha1(const void* data, size_t len, uint8_t digest[20]) {
    portable::sha1(data, len, digest);
}

#endif

size_t base64Encode(const uint8_t* src, size_t len, char* dst, size_t dstSize) {
    return portable::base64Encode(src, len, dst, dstSize);
}

} // namespace port
