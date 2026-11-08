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
// Аппаратный ГСЧ ESP8266 объявлен в SDK: os_random() — обёртка над TRNG
// радиотракта. Отдельного esp_random() в ядре Arduino-ESP8266 нет.
#  include <osapi.h>
#else
#  include <esp_system.h>
#  include <esp_random.h>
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

/**
 * Случайные байты из АППАРАТУРНОГО генератора микросхемы.
 *
 * Зачем в порту: на ESP8266 это SDK-функции os_get_random()/os_random()
 * (TRNG радиотракта), на ESP32 и ESP32-C3 — esp_fill_random()/esp_random().
 * Имена и заголовки разные, а вызывать их вне src/port/ запрещает
 * platform_guard.
 *
 * [AUD-001] Этим генерируется секрет API: он больше не выводится из публичных
 * данных (chip ID и MAC-адрес отдаются в /api/status без токена).
 *
 * [AUD-001, ревью] На ESP8266 TRNG обновляется НЕ каждый такт: подряд идущие
 * вызовы os_random() могут вернуть одно и то же 32-битное слово. Прежняя
 * реализация брала по одному МЛАДШЕМУ байту из восьми таких чтений — при
 * вырожденном генераторе все 8 байт совпадали, и секрет сохранял ~8 бит
 * энтропии (перебор из 256 вариантов). Теперь используется os_get_random() —
 * поддерживаемый SDK-способ получить N байт с учётом частоты обновления
 * регистра. На ESP32/C3 esp_fill_random() берёт целые 32-битные слова.
 */
void randomBytes(uint8_t* out, size_t len) {
    if (!out || len == 0) return;
#if defined(TH_PLATFORM_ESP8266)
    if (os_get_random(out, len) == (int)len) return;
    // SDK не смог — нули в буфере были бы предсказуемы, поэтому запасной
    // путь на os_random(): вырожденность поймает auth::generateToken().
    for (size_t i = 0; i < len; i++) out[i] = (uint8_t)(os_random() & 0xFF);
#else
    esp_fill_random(out, len);
#endif
}

} // namespace port
