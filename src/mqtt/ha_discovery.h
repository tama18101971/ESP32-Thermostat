/**
 * mqtt/ha_discovery.h — ЧИСТЫЙ конструктор discovery-конфигов Home Assistant.
 *
 * Заголовок не тянет Arduino и не публикует ничего: он только ФОРМИРУЕТ топики и
 * payload. Поэтому его правила проверяются нативным тестом — а именно они и
 * решают, появится ли сущность в HA и с какими полями. Ошибка здесь видна
 * только на живом HA, то есть её цена — «интеграция не работает», без единого
 * следа в журнале устройства.
 *
 * Сущности НЕ `climate`: прошивка не различает нагрев/охлаждение как режимы
 * пользователя (один выход реле, фазы SENSOR_BACKUP — внутренняя механика), а
 * расписание перебивает ручную уставку. По правилу «не имитируй неподдерживаемые
 * режимы» набор — number + switch + sensor + binary_sensor + event.
 *
 * Ключи payload — сокращённые (uniq_id/stat_t/...), как в документации HA:
 * payload уходит в эфир при каждом reconnect и раздувать его нечем.
 */
#ifndef TH_MQTT_HA_DISCOVERY_H
#define TH_MQTT_HA_DISCOVERY_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include "config.h"

namespace th {
namespace ha {

/** Описание устройства (одна device-секция на все сущности). */
struct DeviceInfo {
    const char* id;            // "th_<8 hex boardChipId>"
    const char* name;          // человекочитаемое имя
    const char* model;         // TH_DEVICE_MODEL
    const char* swVersion;     // TH_FIRMWARE_VERSION
    const char* manufacturer;  // "Thermostat"
};

/** Одна сущность HA. */
struct EntitySpec {
    const char* key;           // сегмент топика и суффикс unique_id
    const char* component;     // sensor | number | switch | binary_sensor | event
    const char* name;          // отображаемое имя
    const char* unit;          // nullptr если нет
    const char* deviceClass;   // nullptr если нет
    const char* stateClass;    // nullptr если нет
    const char* icon;          // nullptr если нет
    bool diagnostic;           // entity_category: diagnostic
    bool hasCommand;           // есть /set (number, switch)
    bool isNumber;             // min/max/step для number
    bool isEvent;              // event-сущность (val_tpl гонит type→event_type)
    bool gateManual;           // доп. availability: сущность недоступна, пока расписание включено
};

// ---------------------------------------------------------------------------
//  Словарь событий — ЕДИНЫЙ ИСТОЧНИК ИСТИНЫ
// ---------------------------------------------------------------------------
//
// Список event_types в discovery-конфиге и строки, которые шлёт emitEvent(),
// берутся ОТСЮДА. Иначе добавление/переименование события в mqtt.cpp без правки
// списка в discovery заставило бы HA молча отбрасывать событие.
enum class Ev : uint8_t {
    kBoot = 0,
    kModeSafe,
    kModeBackup,
    kModeRecovered,
    kSensorLost,
    kSensorRestored,
    kSensorStuck,
    kClockLost,
    kClockRestored,
    kWifiRestored,
    kMqttRestored,
    kCount
};

struct EventSpec {
    const char* type;   // тип события; в payload — поле type, HA его event_type
    const char* sev;    // "info" | "warn" | "alarm"
};

inline const EventSpec* eventTable(uint8_t& count) {
    static const EventSpec kEvents[] = {
        {"boot",            "info"},
        {"mode_safe",       "alarm"},
        {"mode_backup",     "warn"},
        {"mode_recovered",  "info"},
        {"sensor_lost",     "warn"},
        {"sensor_restored", "info"},
        {"sensor_stuck",    "alarm"},
        {"clock_lost",      "warn"},
        {"clock_restored",  "info"},
        {"wifi_restored",   "info"},
        {"mqtt_restored",   "info"},
    };
    count = (uint8_t)(sizeof(kEvents) / sizeof(kEvents[0]));
    return kEvents;
}

inline const EventSpec& eventSpec(Ev e) {
    uint8_t n = 0;
    const EventSpec* t = eventTable(n);
    const uint8_t i = (uint8_t)e;
    return t[(i < n) ? i : 0];
}

/** Таблица сущностей. Порядок стабилен: по нему публикуется discovery.
 *  Поля инициализируются ЯВНО все до последнего (-Wmissing-field-initializers):
 *  молчаливо добавленный в структуру флаг иначе обнуляется в 18 строках разом
 *  и меняет поведение HA-конфигов без единой правки в этом файле. */
inline const EntitySpec* entities(uint8_t& count) {
    static const EntitySpec kTable[] = {
        // --- измерения ---
        {"temp",            "sensor",        "Temperature",        "\xC2\xB0""C", "temperature",     "measurement", nullptr, false, false, false, false, false},
        {"sensor0",         "sensor",        "Sensor 0",           "\xC2\xB0""C", "temperature",     "measurement", nullptr, false, false, false, false, false},
        {"sensor1",         "sensor",        "Sensor 1",           "\xC2\xB0""C", "temperature",     "measurement", nullptr, false, false, false, false, false},
        {"active_setpoint", "sensor",        "Active setpoint",    "\xC2\xB0""C", "temperature",     "measurement", nullptr, false, false, false, false, false},
        // --- управление ---
        {"setpoint",        "number",        "Setpoint",           "\xC2\xB0""C", "temperature",     nullptr,       nullptr, false, true,  true,  false, true},
        {"auto_mode",       "switch",        "Regulation",         nullptr,       nullptr,           nullptr,       nullptr, false, true,  false, false, false},
        {"schedule_enabled","switch",        "Schedule",           nullptr,       nullptr,           nullptr,       nullptr, false, true,  false, false, false},
        // --- состояния ---
        {"relay",           "binary_sensor", "Relay",              nullptr,       "power",           nullptr,       nullptr, false, false, false, false, false},
        {"mode",            "sensor",        "Mode",               nullptr,       nullptr,           nullptr,       nullptr, false, false, false, false, false},
        {"schedule_state",  "sensor",        "Schedule state",     nullptr,       nullptr,           nullptr,       nullptr, false, false, false, false, false},
        {"sensor_backup",   "binary_sensor", "Sensor backup",      nullptr,       "problem",         nullptr,       nullptr, false, false, false, false, false},
        // --- диагностика ---
        {"sensor0_ok",      "binary_sensor", "Sensor 0 online",    nullptr,       "connectivity",    nullptr,       nullptr, true,  false, false, false, false},
        {"sensor1_ok",      "binary_sensor", "Sensor 1 online",    nullptr,       "connectivity",    nullptr,       nullptr, true,  false, false, false, false},
        {"latch_no_data",   "binary_sensor", "Latch no data",      nullptr,       "problem",         nullptr,       nullptr, true,  false, false, false, false},
        {"clock_valid",     "binary_sensor", "Clock valid",        nullptr,       "connectivity",    nullptr,       nullptr, true,  false, false, false, false},
        {"uptime",          "sensor",        "Uptime",             "s",           "duration",        "total_increasing", "mdi:timer-outline", true, false, false, false, false},
        {"free_heap",       "sensor",        "Free heap",          "B",           nullptr,           "measurement", "mdi:memory", true, false, false, false, false},
        {"rssi",            "sensor",        "WiFi RSSI",          "dBm",         "signal_strength","measurement", "mdi:wifi",   true, false, false, false, false},
        // --- события ---
        {"event",           "event",         "Event",              nullptr,       nullptr,           nullptr,       nullptr, false, false, false, true, false},
    };
    count = (uint8_t)(sizeof(kTable) / sizeof(kTable[0]));
    return kTable;
}

// --- низкоуровневая сборка строк с проверкой переполнения ---------------
namespace detail {

struct Buf {
    char*  p;
    size_t cap;
    size_t len;
    bool   ok;
};

inline void app(Buf& b, const char* fmt, ...) {
    if (!b.ok) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b.p + b.len, b.cap - b.len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= b.cap - b.len) { b.ok = false; return; }
    b.len += (size_t)n;
}

} // namespace detail

/** Топик состояния сущности: <root>/<key>/state. root = "th/<device_id>".
 *
 *  ЭТИ функции — единственное место, где собираются топики состояния/команды:
 *  discovery-конфиг (stat_t/cmd_t) и публикация/подписка в mqtt.cpp зовут их же,
 *  поэтому формат топика не может разъехаться между тем, что обещано HA, и тем,
 *  куда устройство пишет. */
inline size_t buildStateTopicKey(char* buf, size_t cap, const char* root, const char* key) {
    int n = snprintf(buf, cap, "%s/%s/state", root, key);
    return (n < 0 || (size_t)n >= cap) ? 0 : (size_t)n;
}

inline size_t buildStateTopic(char* buf, size_t cap, const char* root, const EntitySpec& e) {
    return buildStateTopicKey(buf, cap, root, e.key);
}

/** Топик команды: <root>/<key>/set. */
inline size_t buildCommandTopicKey(char* buf, size_t cap, const char* root, const char* key) {
    int n = snprintf(buf, cap, "%s/%s/set", root, key);
    return (n < 0 || (size_t)n >= cap) ? 0 : (size_t)n;
}

inline size_t buildCommandTopic(char* buf, size_t cap, const char* root, const EntitySpec& e) {
    return buildCommandTopicKey(buf, cap, root, e.key);
}

/** Топик-«ворота» сущности: <root>/<key>/available, payload online/offline.
 *  Для number.setpoint: пока расписание включено, ручная уставка ни на что не
 *  влияет, поэтому HA переводит сущность в unavailable — иначе поле выглядело бы
 *  рабочим, а задание молча не действовало. Retained: HA видит состояние сразу. */
inline size_t buildGateTopic(char* buf, size_t cap, const char* root, const char* key) {
    int n = snprintf(buf, cap, "%s/%s/available", root, key);
    return (n < 0 || (size_t)n >= cap) ? 0 : (size_t)n;
}

/** Топик событий: <root>/event. Отличается от <root>/<key>/state намеренно —
 *  событие одно на устройство, а не сущность состояния, и HA-сущность event
 *  подписывается ровно сюда. */
inline size_t buildEventTopic(char* buf, size_t cap, const char* root) {
    int n = snprintf(buf, cap, "%s/event", root);
    return (n < 0 || (size_t)n >= cap) ? 0 : (size_t)n;
}

/** Discovery-топик: <prefix>/<component>/<device_id>_<key>/config. */
inline size_t buildConfigTopic(char* buf, size_t cap, const char* prefix,
                               const DeviceInfo& dev, const EntitySpec& e) {
    int n = snprintf(buf, cap, "%s/%s/%s_%s/config",
                     prefix, e.component, dev.id, e.key);
    return (n < 0 || (size_t)n >= cap) ? 0 : (size_t)n;
}

/** Discovery-payload сущности. Возвращает длину либо 0 при переполнении
 *  буфера — тогда публиковать НЕЛЬЗЯ (обрезанный config HA отбросит молча).
 *  `prefix` здесь не нужен: он участвует только в топике (buildConfigTopic). */
inline size_t buildConfig(char* buf, size_t cap,
                          const DeviceInfo& dev, const char* root,
                          const char* availabilityTopic, const EntitySpec& e) {
    detail::Buf b{buf, cap, 0, true};

    char stateTopic[128];
    char cmdTopic[128];
    if (buildStateTopic(stateTopic, sizeof(stateTopic), root, e) == 0) return 0;

    detail::app(b, "{\"name\":\"%s\"", e.name);
    detail::app(b, ",\"uniq_id\":\"%s_%s\"", dev.id, e.key);

    if (e.isEvent) {
        // event: HA платформа event требует JSON с полем event_type; наш
        // payload несёт type/sev/..., поэтому val_tpl перегоняет его в
        // {"event_type": ..., "sev": ...}. Голая строка (раньше так было)
        // HA молча отбрасывает — событие не срабатывало никогда.
        // stat_t — ОТДЕЛЬНЫЙ топик <root>/event (buildEventTopic), а не
        // <root>/event/state: устройство публикует события именно туда, и
        // раньше здесь стоял buildStateTopic — сущность подписывалась на топик,
        // в который никто не пишет, и не срабатывала НИКОГДА.
        char evTopic[128];
        if (buildEventTopic(evTopic, sizeof(evTopic), root) == 0) return 0;
        detail::app(b, ",\"stat_t\":\"%s\"", evTopic);
        detail::app(b, ",\"val_tpl\":"
                       "\"{{ {'event_type': value_json.type, "
                       "'sev': value_json.sev} | tojson }}\"");
        // Список типов — из единого словаря (ha::eventTable), а не литералом:
        // иначе он разъедется с тем, что реально шлёт emitEvent().
        uint8_t en = 0;
        const EventSpec* et = eventTable(en);
        detail::app(b, ",\"event_types\":[");
        for (uint8_t i = 0; i < en; i++) {
            if (i) detail::app(b, ",");
            detail::app(b, "\"%s\"", et[i].type);
        }
        detail::app(b, "]");
    } else {
        detail::app(b, ",\"stat_t\":\"%s\"", stateTopic);
        if (e.hasCommand) {
            if (buildCommandTopic(cmdTopic, sizeof(cmdTopic), root, e) == 0) return 0;
            detail::app(b, ",\"cmd_t\":\"%s\"", cmdTopic);
        }
    }

    if (e.gateManual && availabilityTopic && availabilityTopic[0]) {
        // ДВЕ темы доступности: устройство (LWT) И «ворота» ручной уставки. Режим
        // all — сущность доступна, только если обе online. Длинные имена ключей
        // внутри списка: сокращения HA применяет к верхнему уровню, а не к
        // элементам availability[].
        char gateTopic[128];
        if (buildGateTopic(gateTopic, sizeof(gateTopic), root, e.key) == 0) return 0;
        detail::app(b, ",\"availability\":[{\"topic\":\"%s\"},{\"topic\":\"%s\"}],"
                       "\"availability_mode\":\"all\","
                       "\"payload_available\":\"online\","
                       "\"payload_not_available\":\"offline\"",
                    availabilityTopic, gateTopic);
    } else if (availabilityTopic && availabilityTopic[0]) {
        detail::app(b, ",\"avty_t\":\"%s\"", availabilityTopic);
        detail::app(b, ",\"pl_avail\":\"online\",\"pl_not_avail\":\"offline\"");
    }

    if (e.unit)        detail::app(b, ",\"unit_of_meas\":\"%s\"", e.unit);
    if (e.deviceClass) detail::app(b, ",\"dev_cla\":\"%s\"", e.deviceClass);
    if (e.stateClass)  detail::app(b, ",\"stat_cla\":\"%s\"", e.stateClass);
    if (e.icon)        detail::app(b, ",\"ic\":\"%s\"", e.icon);
    if (e.diagnostic)  detail::app(b, ",\"ent_cat\":\"diagnostic\"");

    if (e.isNumber) {
        // Границы уставки — те же, что в HTTP (TH_SETPOINT_MIN/MAX), и шаг
        // совпадает с шагом UI (±0.5). Числа печатаются как есть, без хвоста.
        detail::app(b, ",\"min\":%.1f,\"max\":%.1f,\"step\":%.1f",
                    (double)TH_SETPOINT_MIN, (double)TH_SETPOINT_MAX,
                    (double)TH_MQTT_SETPOINT_STEP_C);
    }
    if (e.component && strcmp(e.component, "switch") == 0) {
        // Явные payload'ы: HA шлёт ON/OFF, но фиксируем и принимаемые.
        detail::app(b, ",\"pl_on\":\"ON\",\"pl_off\":\"OFF\","
                       "\"stat_on\":\"ON\",\"stat_off\":\"OFF\"");
    }
    if (e.component && strcmp(e.component, "binary_sensor") == 0) {
        detail::app(b, ",\"pl_on\":\"ON\",\"pl_off\":\"OFF\"");
    }

    // Одна device-секция на все сущности: identifiers — device_id, чтобы HA
    // сгруппировал всё в одно устройство, а не создал по сущности на каждую.
    detail::app(b, ",\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\",\"mdl\":\"%s\","
                   "\"sw\":\"%s\",\"mf\":\"%s\"}}",
                dev.id, dev.name, dev.model, dev.swVersion, dev.manufacturer);

    if (!b.ok) return 0;
    return b.len;
}

} // namespace ha
} // namespace th

#endif // TH_MQTT_HA_DISCOVERY_H
