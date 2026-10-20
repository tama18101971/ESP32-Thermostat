/**
 * port/crypto.h — SHA-1 и base64 для рукопожатия WebSocket.
 *
 * ЗАЧЕМ. Рукопожатие WebSocket по RFC 6455 требует
 *     Sec-WebSocket-Accept = base64(SHA1(key + GUID))
 *
 * На ESP8266 это sha1() и base64::encode() из ядра — заголовки <Hash.h> и
 * <base64.h>. На ESP32 таких заголовков в ядре нет: SHA-1 доступен только
 * через mbedTLS, а base64 пришлось бы писать. Прямой вызов ядерной функции в
 * протокольной логике означал бы #ifdef внутри неё.
 *
 * ГДЕ ЭТО НУЖНО. Только рукопожатие WebSocket по RFC 6455, и только на
 * ESP8266: там WebSocket — собственный RFC 6455 (src/port/ws.cpp). На ESP32
 * рукопожатие делает AsyncWebSocket, то есть вычисляет Accept библиотека.
 * Функции остаются в порту, а не в ws.cpp, потому что нативные тесты
 * проверяют их без платформы — см. test_websocket_accept_rfc6455.
 *
 * Здесь обе функции объявлены одинаково, а реализация выбирает источник.
 * Ничего общего с криптографической стойкостью эта пара не имеет: SHA-1
 * применяется ровно один раз за соединение, чтобы доказать клиенту, что
 * сервер понял его ключ, и никаких секретов через неё не передаётся.
 */
#ifndef TH_PORT_CRYPTO_H
#define TH_PORT_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

namespace port {

/** SHA-1 (FIPS 180-4). Записывает ровно 20 байт в digest.
 *
 *  @param data данные для хеширования.
 *  @param len  длина в байтах.
 */
void sha1(const void* data, size_t len, uint8_t digest[20]);

/** Кодирование в base64 БЕЗ переводов строк.
 *
 *  Рукопожатие требует одну строку без переводов, поэтому вариант с
 *  переводами из ядра ESP8266 непригоден.
 *
 *  @param src     данные.
 *  @param len     длина в байтах.
 *  @param dst     буфер не менее 4*((len+2)/3)+1 байт, включая '\0'.
 *  @param dstSize размер dst.
 *  @return длина записанной строки без '\0', либо 0 при нехватке места.
 */
size_t base64Encode(const uint8_t* src, size_t len,
                    char* dst, size_t dstSize);

/** Случайные байты из аппаратного ГСЧ микросхемы.
 *
 *  На ESP8266 — os_random() (TRNG радиотракта), на ESP32/ESP32-C3 —
 *  esp_random(). Функция живёт в порту, потому что имена и заголовки у
 *  платформ разные, а вне src/port/ платформенные вызовы запрещены
 *  (scripts/platform_guard.py).
 *
 *  [AUD-001] Этим генерируется секрет API: он не выводится из публичных
 *  данных, поэтому перебор по chip ID и MAC невозможен.
 *
 *  @param out  буфер, не меньше len байт.
 *  @param len  сколько байт получить.
 */
void randomBytes(uint8_t* out, size_t len);

} // namespace port

#endif // TH_PORT_CRYPTO_H
