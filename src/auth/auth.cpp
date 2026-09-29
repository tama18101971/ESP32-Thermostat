/**
 * auth.cpp — аутентификация и защита от CSRF для REST API.
 *
 * Секрет: 32 шестнадцатеричных символа, производные от ESP8266 chip ID
 * плюс MAC. Чип ID уникален для каждой микросхемы, поэтому секрет уникален
 * для каждого устройства и не может быть извлечён из прошивки — в отличие
 * от константы в исходном коде, которая была опубликована вместе с ним.
 *
 * Хеш-функция — FNV-1a 32 с разными солями. Это НЕ криптографический хеш
 * и не защита от офлайн-перебора: секрет не извлекаем из прошивки, а подбор
 * по сети упирается в 32 hex-символа. Здесь важно лишь получить стабильный
 * непустой секрет из chip ID и не держать его открытым текстом в репозитории.
 */
#include "auth.h"
#include "storage/storage.h"
#include "log.h"
#include <ESP8266WiFi.h>
#include <string.h>
#include <stdio.h>

namespace th {
namespace auth {

static char     s_token[TH_AUTH_TOKEN_LEN] = {0};
static bool     s_ready       = false;
static bool     s_regenerated = false;
static uint32_t s_rejected    = 0;

// ---------------------------------------------------------------------------
//  FNV-1a с солью
// ---------------------------------------------------------------------------
static uint32_t fnv1a(const uint8_t* data, size_t len, uint32_t seed) {
    uint32_t h = seed ? seed : 0x811C9DC5u;
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 0x01000193u;
    }
    return h;
}

static void generateToken(char* out, size_t outLen) {
    uint8_t chip[4];
    uint32_t id = ESP.getChipId();
    chip[0] = (uint8_t)(id & 0xFF);
    chip[1] = (uint8_t)((id >> 8) & 0xFF);
    chip[2] = (uint8_t)((id >> 16) & 0xFF);
    chip[3] = (uint8_t)((id >> 24) & 0xFF);

    uint8_t mac[6] = {0};
    WiFi.macAddress(mac);

    const uint32_t a = fnv1a(chip, sizeof(chip), 0x811C9DC5u);
    const uint32_t b = fnv1a(chip, sizeof(chip), 0x1B873593u)
                     ^ fnv1a(mac, sizeof(mac), 0x9E3779B9u);
    const uint32_t c = fnv1a(chip, sizeof(chip), 0x85EBCA6Bu)
                     + fnv1a(mac, sizeof(mac), 0xC2B2AE35u);
    const uint32_t d = fnv1a(chip, sizeof(chip), 0x27D4EB2Fu) ^ (a * 0x045D9F3Bu);

    snprintf(out, outLen, "%08x%08x%08x%08x", a, b, c, d);
}

static bool tokenLooksValid(const char* t) {
    if (!t) return false;
    size_t n = 0;
    while (n <= TH_AUTH_TOKEN_MAX_LEN) {
        const char c = t[n];
        if (c == '\0') break;
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!hex) return false;
        n++;
    }
    if (t[n] != '\0') return false;                       // не строка вовсе
    return n >= TH_AUTH_TOKEN_MIN_LEN && n <= TH_AUTH_TOKEN_MAX_LEN;
}

// ---------------------------------------------------------------------------
//  Публичный интерфейс
// ---------------------------------------------------------------------------
bool begin() {
    s_ready = false;
    s_regenerated = false;

    AuthTokenPayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = 1;

    // [BUG-018] Версия проверяется наравне с длиной. При несовпадении
    // секрет не принимается и генерируется заново — это безопасная
    // реакция: старый секрет всё равно неизвестен пользователю, если
    // формат менялся вместе с прошивкой.
    if (storage().read(REC_AUTH_TOKEN, &p, sizeof(p)) &&
        p.structureVersion == 1 && tokenLooksValid(p.token)) {
        memcpy(s_token, p.token, sizeof(s_token));
        s_token[sizeof(s_token) - 1] = '\0';
        s_ready = true;
        logInfo(F("Auth: API token loaded from NVS"));
    } else {
        generateToken(s_token, sizeof(s_token));
        s_regenerated = true;

        memset(&p, 0, sizeof(p));
        p.structureVersion = 1;
        strncpy(p.token, s_token, sizeof(p.token) - 1);
        if (!storage().write(REC_AUTH_TOKEN, &p, sizeof(p))) {
            // Секрет есть в ОЗУ, но не сохранён: до перезагрузки работаем,
            // после — будет сгенерирован новый. Сообщаем честно.
            logError(F("Auth: token generated but NVS write failed"));
        }
        logPrint(tlog::LVL_WARN, "Auth: new API token generated (chip %08X)",
                 (unsigned)ESP.getChipId());
    }

    s_ready = (s_token[0] != '\0');
    return s_ready;
}

void token(char* out, size_t outLen) {
    if (!out || outLen == 0) return;
    strncpy(out, s_token, outLen - 1);
    out[outLen - 1] = '\0';
}

bool regenerated()   { return s_regenerated; }
uint32_t rejectedCount() { return s_rejected; }

/**
 * Сравнение постоянного времени.
 *
 * Проходим всегда ровно strlen(s_token) итераций независимо от результата:
 * ранний выход по первому различию позволил бы подбирать секрет побайтово
 * по времени ответа. Длина сравнивается тоже (в diff), но заранее, а не
 * выходом из цикла, и за границы a не читаем.
 */
static bool constantTimeEquals(const char* a) {
    const size_t n = strlen(s_token);
    const size_t m = a ? strlen(a) : 0;

    uint8_t diff = (uint8_t)((n ^ m) & 0xFF);
    for (size_t i = 0; i < n; i++) {
        const char ch = (i < m) ? a[i] : '\0';
        diff |= (uint8_t)(ch ^ s_token[i]);
    }
    return diff == 0;
}

bool authorized(const char* headerValue, const char* uri) {
#if !TH_AUTH_REQUIRED
    (void)headerValue; (void)uri;
    return true;                       // режим стенда, см. config.h
#else
    if (!s_ready) {
        // Секрет не инициализирован: НИЧЕГО не разрешаем. Молчаливый
        // fail-open означал бы полностью открытое управление отоплением,
        // если NVS окажется повреждён.
        s_rejected++;
        logError(F("Auth: token not ready, request rejected"));
        return false;
    }
    if (!headerValue || !headerValue[0]) {
        s_rejected++;
        return false;
    }
    if (!constantTimeEquals(headerValue)) {
        s_rejected++;
        logPrint(tlog::LVL_WARN, "Auth: rejected %s (bad or missing token)",
                 uri ? uri : "?");
        return false;
    }
    return true;
#endif
}

bool csrfOk(const char* origin, const char* host) {
#if !TH_CSRF_GUARD
    (void)origin; (void)host;
    return true;
#else
    if (!origin || !origin[0]) return true;   // не браузер — нужен секрет
    if (!host || !host[0])       return false;  // Origin есть, Host нет — подозрительно

    // Сравниваем хост из Origin с нашим Host, отбрасывая схему и порт.
    const char* o = strstr(origin, "://");
    o = o ? (o + 3) : origin;

    const char* oEnd = o;
    while (*oEnd && *oEnd != ':' && *oEnd != '/') oEnd++;

    const char* hEnd = host;
    while (*hEnd && *hEnd != ':') hEnd++;

    const size_t oLen = (size_t)(oEnd - o);
    const size_t hLen = (size_t)(hEnd - host);
    if (oLen != hLen) return false;

    uint8_t diff = 0;
    for (size_t i = 0; i < oLen; i++) {
        char oc = o[i];
        if (oc >= 'A' && oc <= 'Z') oc = (char)(oc - 'A' + 'a');   // регистр
        diff |= (uint8_t)(oc ^ host[i]);
    }
    return diff == 0;
#endif
}

void apPassword(char* out, size_t outLen) {
    if (!out || outLen < 9) return;
    const uint32_t id = ESP.getChipId();
    // 8 символов: 'th' + 6 hex из chip ID. Ровно минимум WPA2.
    snprintf(out, outLen, "th%06x", (unsigned)(id & 0xFFFFFFu));
}

} // namespace auth
} // namespace th
