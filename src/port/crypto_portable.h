/**
 * port/crypto_portable.h — SHA-1 и base64 без платформенных зависимостей.
 *
 * ЗАЧЕМ ОТДЕЛЬНЫЙ ФАЙЛ. Алгоритмы здесь не используют ничего, кроме <string.h>
 * и целочисленных типов, поэтому их можно собрать и проверить на хосте, без
 * платы и без Arduino. Это и есть причина, по которой вычисления вынесены из
 * crypto.cpp в заголовок: тест обязан проверять тот же код, что идёт в
 * прошивку, а не его копию.
 *
 * ЗАЧЕМ ЭТО НУЖНО ВООБЩЕ. Рукопожатие WebSocket по RFC 6455 требует
 *     Sec-WebSocket-Accept = base64(SHA1(key + GUID))
 * Ошибка в любом из двух шагов не даёт видимого отказа: соединение просто не
 * открывается, и в журнале не остаётся следов причины. Это ровно тот класс
 * дефекта, который ловится только эталонными тестами, поэтому он и проверяется
 * тестом.
 *
 * О SHA-1 НАПИСАННОМ ВРУЧНУЮ. На ESP8266 есть готовая ядерная реализация, и там
 * она и используется. Рукописная реализация нужна для ESP32, где взять
 * SHA-1 можно только через mbedTLS, то есть с контекстом и лишней
 * зависимостью, — ради одной функции, вызываемой один раз за соединение.
 * Плюс она не зависит от версии IDF, поэтому переход на другую плату ESP32
 * ничего не ломает.
 *
 * Алгоритм стандартный: FIPS 180-4.
 */
#ifndef TH_PORT_CRYPTO_PORTABLE_H
#define TH_PORT_CRYPTO_PORTABLE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace port {
namespace portable {

inline uint32_t rol32(uint32_t v, uint32_t bits) {
    return (uint32_t)((v << bits) | (v >> (32u - bits)));
}

/** Один 64-байтный блок SHA-1, стандартное расписание из FIPS 180-4. */
inline void sha1Block(uint32_t h[5], const uint8_t block[64]) {
    uint32_t w[80];

    for (uint32_t i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4]     << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] <<  8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (uint32_t i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

    for (uint32_t i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        const uint32_t tmp = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = tmp;
    }

    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

/** SHA-1, FIPS 180-4. Записывает ровно 20 байт в digest. */
inline void sha1(const void* data, size_t len, uint8_t digest[20]) {
    uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu,
                      0x10325476u, 0xC3D2E1F0u };

    const uint8_t* p = static_cast<const uint8_t*>(data);

    size_t n = len;
    while (n >= 64) {
        sha1Block(h, p);
        p += 64;
        n -= 64;
    }

    // Хвост: остаток, затем 0x80, нули до 56 байт с конца, затем длина
    // сообщения в битах как 64-битное big-endian число.
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    memcpy(tail, p, n);
    tail[n] = 0x80;

    const uint64_t bits = (uint64_t)len * 8u;
    const size_t tailLen = (n < 56) ? 64u : 128u;
    for (uint32_t i = 0; i < 8; i++) {
        tail[tailLen - 1 - i] = (uint8_t)((bits >> (8u * i)) & 0xFFu);
    }

    sha1Block(h, tail);
    if (tailLen == 128) sha1Block(h, tail + 64);

    for (uint32_t i = 0; i < 5; i++) {
        digest[i * 4]     = (uint8_t)((h[i] >> 24) & 0xFFu);
        digest[i * 4 + 1] = (uint8_t)((h[i] >> 16) & 0xFFu);
        digest[i * 4 + 2] = (uint8_t)((h[i] >>  8) & 0xFFu);
        digest[i * 4 + 3] = (uint8_t)( h[i]        & 0xFFu);
    }
}

static const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/** base64 (RFC 4648) БЕЗ переводов строк.
 *
 *  @return длина строки без '\0', либо 0 при нехватке места.
 */
inline size_t base64Encode(const uint8_t* src, size_t len, char* dst, size_t dstSize) {
    if (dst == nullptr || dstSize == 0) return 0;

    const size_t need = ((len + 2) / 3) * 4;   // без '\0'
    if (need + 1 > dstSize) return 0;

    size_t o = 0;
    size_t i = 0;
    while (i + 3 <= len) {
        const uint32_t v = ((uint32_t)src[i]     << 16) |
                           ((uint32_t)src[i + 1] <<  8) |
                           ((uint32_t)src[i + 2]);
        dst[o++] = kB64[(v >> 18) & 0x3Fu];
        dst[o++] = kB64[(v >> 12) & 0x3Fu];
        dst[o++] = kB64[(v >>  6) & 0x3Fu];
        dst[o++] = kB64[ v        & 0x3Fu];
        i += 3;
    }

    const size_t rem = len - i;
    if (rem == 1) {
        const uint32_t v = (uint32_t)src[i] << 16;
        dst[o++] = kB64[(v >> 18) & 0x3Fu];
        dst[o++] = kB64[(v >> 12) & 0x3Fu];
        dst[o++] = '=';
        dst[o++] = '=';
    } else if (rem == 2) {
        const uint32_t v = ((uint32_t)src[i]     << 16) |
                           ((uint32_t)src[i + 1] <<  8);
        dst[o++] = kB64[(v >> 18) & 0x3Fu];
        dst[o++] = kB64[(v >> 12) & 0x3Fu];
        dst[o++] = kB64[(v >>  6) & 0x3Fu];
        dst[o++] = '=';
    }

    dst[o] = '\0';
    return o;
}

} // namespace portable
} // namespace port

#endif // TH_PORT_CRYPTO_PORTABLE_H
