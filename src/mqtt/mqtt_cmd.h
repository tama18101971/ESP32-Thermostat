/**
 * mqtt/mqtt_cmd.h — ЧИСТЫЕ парсеры MQTT: реквизиты брокера и входящие команды.
 *
 * Заголовок не тянет Arduino (кроме config.h с размерами строк), поэтому
 * правила разбора проверяются нативным тестом — тем же приёмом, что
 * settings/clamp.h и schedule/schedule_logic.h. Это важно: команда из MQTT
 * попадает в ту же очередь, что и PUT из интерфейса, и ошибка разбора
 * применила бы к отоплению значение, которое владелец не задавал.
 *
 * Парсер входящих команд НИЧЕГО не применяет и никуда не пишет — только
 * разбирает и нормализует (зажим уставки в 10..30 как в HTTP). Применение —
 * через очередь команд из loop() (см. command_queue.h).
 */
#ifndef TH_MQTT_MQTT_CMD_H
#define TH_MQTT_MQTT_CMD_H

#include <stdint.h>
#include <string.h>

#include "config.h"
#include "web/json_scan.h"
#include "schedule/schedule_logic.h"
#include "settings/clamp.h"

namespace th {
namespace mqttcmd {

// ---------------------------------------------------------------------------
//  Реквизиты брокера (PUT /api/mqtt)
// ---------------------------------------------------------------------------
//
// Разбор — плоский объект, ключи на глубине 1. Каждый ключ отделён от значения
// признаком has*: пустая строка — законное значение (пустой user), и по одному
// значению его не отличить от «ключа не было». Строки, не помещающиеся в
// приёмник, ОТВЕРГАЮТСЯ (а не обрезаются молча).
struct ParsedMqtt {
    bool     hasHost    = false;
    char     host[TH_MQTT_HOST_LEN] = {0};
    bool     hasPort    = false;
    uint16_t port       = TH_MQTT_DEFAULT_PORT;
    bool     hasUser    = false;
    char     user[TH_MQTT_USER_LEN] = {0};
    // Присутствие ключа "password" означает «пароль задаём заново». Его
    // отсутствие — «оставить прежний»: UI не показывает сохранённый пароль.
    bool     hasPassword = false;
    char     password[TH_MQTT_PASS_LEN] = {0};
    bool     hasPrefix  = false;
    char     prefix[TH_MQTT_PREFIX_LEN] = {0};
    bool     hasEnabled = false;
    bool     enabled    = false;
};

/** Разбор тела PUT /api/mqtt. false + текст в err при ошибке. */
inline bool parseBrokerJson(const char* body, size_t len,
                            ParsedMqtt& out, char* err, size_t errLen) {
    if (err && errLen) err[0] = '\0';
    if (!body || len == 0) {
        if (err && errLen) strncpy(err, "empty body", errLen - 1);
        return false;
    }

    const char* v;
    size_t sl;

    v = web::jscan::findKey(body, len, "host");
    if (v) {
        sl = web::jscan::stringLiteralLen(v, len - (size_t)(v - body));
        if (sl == (size_t)-1) { if (err && errLen) strncpy(err, "bad host", errLen - 1); return false; }
        if (sl >= sizeof(out.host)) { if (err && errLen) strncpy(err, "host too long", errLen - 1); return false; }
        web::jscan::parseString(v, len - (size_t)(v - body), out.host, sizeof(out.host));
        out.hasHost = true;
    }

    v = web::jscan::findKey(body, len, "user");
    if (v) {
        sl = web::jscan::stringLiteralLen(v, len - (size_t)(v - body));
        if (sl == (size_t)-1) { if (err && errLen) strncpy(err, "bad user", errLen - 1); return false; }
        if (sl >= sizeof(out.user)) { if (err && errLen) strncpy(err, "user too long", errLen - 1); return false; }
        web::jscan::parseString(v, len - (size_t)(v - body), out.user, sizeof(out.user));
        out.hasUser = true;
    }

    v = web::jscan::findKey(body, len, "password");
    if (v) {
        sl = web::jscan::stringLiteralLen(v, len - (size_t)(v - body));
        if (sl == (size_t)-1) { if (err && errLen) strncpy(err, "bad password", errLen - 1); return false; }
        if (sl >= sizeof(out.password)) { if (err && errLen) strncpy(err, "password too long", errLen - 1); return false; }
        web::jscan::parseString(v, len - (size_t)(v - body), out.password, sizeof(out.password));
        out.hasPassword = true;
    }

    v = web::jscan::findKey(body, len, "prefix");
    if (v) {
        sl = web::jscan::stringLiteralLen(v, len - (size_t)(v - body));
        if (sl == (size_t)-1) { if (err && errLen) strncpy(err, "bad prefix", errLen - 1); return false; }
        if (sl >= sizeof(out.prefix)) { if (err && errLen) strncpy(err, "prefix too long", errLen - 1); return false; }
        web::jscan::parseString(v, len - (size_t)(v - body), out.prefix, sizeof(out.prefix));
        out.hasPrefix = true;
    }

    v = web::jscan::findKey(body, len, "port");
    if (v) {
        float pn = 0.0f;
        if (!sched::parseNumber(v, len - (size_t)(v - body), &pn)) {
            if (err && errLen) strncpy(err, "bad port", errLen - 1);
            return false;
        }
        if (pn < 1.0f || pn > 65535.0f) {
            if (err && errLen) strncpy(err, "port out of range", errLen - 1);
            return false;
        }
        out.port    = (uint16_t)pn;
        out.hasPort = true;
    }

    v = web::jscan::findKey(body, len, "enabled");
    if (v) {
        if (v[0] == 't' || v[0] == '1') { out.enabled = true;  out.hasEnabled = true; }
        else if (v[0] == 'f' || v[0] == '0') { out.enabled = false; out.hasEnabled = true; }
        else {
            if (err && errLen) strncpy(err, "bad enabled", errLen - 1);
            return false;
        }
    }

    if (!out.hasHost && !out.hasPort && !out.hasUser && !out.hasPassword &&
        !out.hasPrefix && !out.hasEnabled) {
        if (err && errLen) strncpy(err, "no known fields", errLen - 1);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
//  Входящие команды (топики .../set)
// ---------------------------------------------------------------------------
//
// Верхняя граница тела команды. Всё, что длиннее, — не наша команда: read-буфер
// библиотеки (TH_MQTT_READ_BUF) и dropOverflow() гасят переполнение, но парсер
// обязан отвергнуть явно завышенную длину сам, а не надеяться на буфер.
#define MQTT_CMD_MAX_PAYLOAD  64u

/** Разобрать команду уставки. Принимает и {"value":X}, и голое число X.
 *
 *  Значение ЗАЖИМАЕТСЯ в TH_SETPOINT_MIN..TH_SETPOINT_MAX тем же правилом, что
 *  HTTP (sclamp::setpoint): границы уставки живут в одном месте. NaN даёт
 *  ошибку (это «не число», подставлять границу нельзя), ±INF зажимается
 *  границей. */
inline bool parseSetpointPayload(const char* payload, int len,
                                 float& outSetpoint, char* err, size_t errLen) {
    if (err && errLen) err[0] = '\0';
    if (!payload || len <= 0) {
        if (err && errLen) strncpy(err, "empty payload", errLen - 1);
        return false;
    }
    if ((size_t)len > MQTT_CMD_MAX_PAYLOAD) {
        if (err && errLen) strncpy(err, "payload too long", errLen - 1);
        return false;
    }

    const char* v = payload;
    size_t vlen = (size_t)len;

    // Если это объект — берём ключ "value" на глубине 1. Иначе — всё тело число.
    const char* p = payload;
    while (vlen && (*p == ' ' || *p == '\t')) { p++; vlen--; }
    if (vlen && *p == '{') {
        const char* vv = web::jscan::findKey(payload, (size_t)len, "value");
        if (!vv) {
            if (err && errLen) strncpy(err, "no value", errLen - 1);
            return false;
        }
        v = vv;
        vlen = (size_t)len - (size_t)(vv - payload);
    }

    float raw = 0.0f;
    if (!sched::parseNumber(v, vlen, &raw)) {
        if (err && errLen) strncpy(err, "bad number", errLen - 1);
        return false;
    }
    if (raw != raw) {                       // NaN — подставлять границу нельзя
        if (err && errLen) strncpy(err, "not a number", errLen - 1);
        return false;
    }
    outSetpoint = sclamp::setpoint(raw);    // зажим 10..30, ±INF -> граница
    return true;
}

/** Разобрать ON/OFF-команду (auto_mode, schedule_enabled).
 *
 *  HA по умолчанию шлёт "ON"/"OFF"; "1"/"0" принимаются как синонимы — так
 *  удобнее в ручных экспериментах (mosquitto_pub). Всё остальное — ошибка, а
 *  не «ложь по умолчанию»: молчаливое выключение регулирования из-за опечатки
 *  в топике — ровно тот случай, который обязан быть виден. */
inline bool parseSwitchPayload(const char* payload, int len,
                               bool& outOn, char* err, size_t errLen) {
    if (err && errLen) err[0] = '\0';
    if (!payload || len <= 0) {
        if (err && errLen) strncpy(err, "empty payload", errLen - 1);
        return false;
    }
    if ((size_t)len > MQTT_CMD_MAX_PAYLOAD) {
        if (err && errLen) strncpy(err, "payload too long", errLen - 1);
        return false;
    }

    // Обрезаем хвостовые пробелы/переводы строк.
    int n = len;
    while (n > 0 && (payload[n - 1] == ' ' || payload[n - 1] == '\t' ||
                     payload[n - 1] == '\r' || payload[n - 1] == '\n')) n--;

    if (n == 2 && (payload[0] == 'O' || payload[0] == 'o') &&
                  (payload[1] == 'N' || payload[1] == 'n')) { outOn = true;  return true; }
    if (n == 3 && (payload[0] == 'O' || payload[0] == 'o') &&
                  (payload[1] == 'F' || payload[1] == 'f') &&
                  (payload[2] == 'F' || payload[2] == 'f')) { outOn = false; return true; }
    if (n == 1 && payload[0] == '1') { outOn = true;  return true; }
    if (n == 1 && payload[0] == '0') { outOn = false; return true; }

    if (err && errLen) strncpy(err, "expected ON/OFF", errLen - 1);
    return false;
}

} // namespace mqttcmd
} // namespace th

#endif // TH_MQTT_MQTT_CMD_H
