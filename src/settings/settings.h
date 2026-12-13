/**
 * settings.h — настройки термостата и отложенное сохранение.
 *
 * Хранятся в NVS-журнале (тип REC_SETTINGS) как единая запись:
 *     setpoint, hysteresis, k, флаг автоматического режима.
 *
 * ЗАЩИТА FLASH [SPEC §16].
 * Каждое изменение из Web UI только обновляет ОЗУ и ставит флаг dirty.
 * Через SETTINGS_SAVE_DELAY (5 с) без новых изменений выполняется ОДНА
 * запись. Движение слайдера 25.00 -> 25.01 -> ... -> 25.10 даёт
 * одну запись, а не десять.
 */
#ifndef TH_SETTINGS_H
#define TH_SETTINGS_H

#include <Arduino.h>
#include "config.h"
#include "storage/storage.h"

namespace th {

struct Settings {
    float    setpoint   = TH_DEFAULT_SETPOINT;   // [ORIGINAL] 25.00
    float    hysteresis = TH_DEFAULT_HYSTERESIS; // [ORIGINAL] 0.50
    float    k          = TH_DEFAULT_K;          // [ORIGINAL] 0.5
    bool     autoMode   = true;                  // автоматическое регулирование
    // Смещение часов относительно UTC, минуты. Хранится здесь, а не в
    // прошивке, потому что устройство ездит между владельцами и странами, а
    // пересобирать прошивку ради часового пояса нельзя.
    //
    // В NVS лежит в поле reserved записи настроек (см. SettingsPayload),
    // поэтому размер записи и её версия не изменились и уже сохранённые
    // уставки не теряются при переходе на прошивку с часами.
    int16_t  utcOffsetMin = TH_DEFAULT_UTC_OFFSET_MIN;
};

// Настройки MQTT / Home Assistant. ОЗУ-копия записи REC_MQTT: живёт рядом с
// net_/addrs_ и сохраняется в Flash отложенно (MQTT_SAVE_DELAY). enabled без
// host смысла не имеет и нормализуется в false — так «MQTT выключен» остаётся
// единственным состоянием по умолчанию.
struct MqttSettings {
    char     host[TH_MQTT_HOST_LEN] = {0};
    char     user[TH_MQTT_USER_LEN] = {0};
    char     password[TH_MQTT_PASS_LEN] = {0};
    char     prefix[TH_MQTT_PREFIX_LEN] = TH_MQTT_DEFAULT_PREFIX;
    uint16_t port    = TH_MQTT_DEFAULT_PORT;
    bool     enabled = false;
};

class SettingsStore {
public:
    /** Загружает настройки из NVS. При отсутствии/повреждении — значения
     *  по умолчанию (и метка needsSave, чтобы записать их один раз). */
    void begin();

    // --- геттеры (копии, потокобезопасно: Web читает, ядро пишет) ---
    float setpoint()   const { return s_.setpoint; }
    float hysteresis() const { return s_.hysteresis; }
    float k()          const { return s_.k; }
    bool  autoMode()   const { return s_.autoMode; }
    /** Смещение часов относительно UTC, минуты (уже нормализованное). */
    int16_t utcOffsetMin() const { return s_.utcOffsetMin; }

    Settings get() const { return s_; }

    // --- сеттеры: только ОЗУ + отложенная запись ---
    void setSetpoint(float v);
    void setHysteresis(float v);
    void setK(float v);
    void setAutoMode(bool on);
    void setUtcOffsetMin(int32_t minutes);

    /** Отложенная запись. Вызывается из основного цикла. */
    void tick(uint32_t nowMs);

    /** Немедленная запись (например, перед перезагрузкой/сбросом). */
    bool flush();

    /** Сброс к заводским значениям. */
    void factoryReset();

    bool dirty() const { return dirty_; }
    bool loaded() const { return loaded_; }
    /** Сколько записей NVS отвергнуто как устаревшие (формат не тот). */
    uint8_t dropped() const { return dropped_; }
    uint32_t saveCount() const { return saveCount_; }
    uint32_t lastSaveMs() const { return lastSaveMs_; }

    // --- сеть (тоже в NVS, тип REC_NETWORK) ---
    // pass == nullptr означает «пароль НЕ менять». Это важно: UI никогда
    // не показывает сохранённый пароль, поэтому пустое поле ввода не должно
    // затирать рабочий пароль в NVS. Явную открытую сеть задают, передав
    // пустую строку "".
    bool setNetwork(const char* ssid, const char* pass, const char* hostname,
                    uint8_t staChannel = 0);
    bool getNetwork(char* ssid, size_t ssidLen, char* pass, size_t passLen,
                    char* host, size_t hostLen) const;
    /** Канал сохранённой сети (1..13) или 0, если неизвестен. */
    uint8_t networkChannel() const { return net_.staChannel; }
    /** Сохранён ли пароль: нужно UI, чтобы не требовать ввод повторно. */
    bool networkHasPassword() const { return net_.password[0] != '\0'; }

    // --- реестр датчиков (тип REC_SENSOR_ADDRS) ---
    bool getSensorAddrs(SensorAddrsPayload& out) const;
    bool setSensorAddrs(const SensorAddrsPayload& in);
    /** [PLAN_SENSOR_HOTSWAP, R5] Обновить ОЗУ-копию реестра БЕЗ записи в
     *  Flash. Отложенный путь: память должна быть актуальна сразу (её читает
     *  слой датчиков), а Flash переносится на SENSOR_ADDRS_SAVE_DELAY. */
    void setSensorAddrsMem(const SensorAddrsPayload& in) { addrs_ = in; }

    // [PLAN_SENSOR_HOTSWAP, R5] Отложенная запись реестра. Раньше
    // setSensorAddrs() писал в NVS НЕМЕДЛЕННО и звался из rescan(), а перескан
    // идёт каждые 10 с: «мигающий» датчик давал запись в Flash каждые 10 с.
    // Теперь запись откладывается и делается при ИЗМЕНЕНИИ набора адресов, по
    // образцу markDirty()/tick() для настроек.
    void markSensorAddrsDirty(uint32_t nowMs);
    void tickAddrs(uint32_t nowMs, bool force = false);
    void tickMqtt(uint32_t nowMs, bool force = false);

    // --- MQTT / Home Assistant (тип REC_MQTT) ---
    // Реквизиты брокера в ОЗУ. Пароль НИКОГДА не отдаётся наружу целиком:
    // наружу идёт только mqttHasPassword().
    const MqttSettings& mqtt() const { return mqtt_; }
    /** MQTT реально работает: включён И задан хост. */
    bool mqttEnabled() const { return mqtt_.enabled && mqtt_.host[0] != '\0'; }
    /** Сохранён ли пароль брокера (для UI, чтобы не требовать ввод повторно). */
    bool mqttHasPassword() const { return mqtt_.password[0] != '\0'; }
    /** Установить реквизиты (уже слитые с текущими обработчиком — частичный
     *  PUT сохраняет неприсланные поля, включая пароль). Запись в Flash —
     *  отложенная (MQTT_SAVE_DELAY). */
    void setMqtt(const MqttSettings& in);
    /** Нормализация: длины, порт, prefix, enabled при пустом host. Чистая,
     *  нативно тестируется вместе с парсером. */
    static void normalizeMqtt(MqttSettings& m);

    /** Валидация/нормализация значений. Защищает от NaN, inf и выхода
     *  за границы, заданные оригиналом. */
    static float clampSetpoint(float v);
    static float clampHysteresis(float v);
    static float clampK(float v);
    static int32_t clampUtcOffsetMin(int32_t v);
    static bool  isFinite(float v);

private:
    void markDirty(uint32_t nowMs);
    bool persist();

    Settings s_;
    bool     dirty_       = false;
    bool     loaded_      = false;
    uint8_t  dropped_     = 0;
    uint32_t dirtySinceMs_ = 0;
    uint32_t lastSaveMs_  = 0;
    uint32_t saveCount_   = 0;

    // [BUG-013] Интервал до следующей попытки записи и время последней
    // сообщения об отказе. Нужны, чтобы неисправное хранилище не портило
    // Flash тысячами попыток в секунду и не забивало порт строками ERROR.
    uint32_t saveRetryMs_ = SETTINGS_SAVE_DELAY;
    uint32_t lastFailLogMs_ = 0;

    NetworkPayload     net_{};
    SensorAddrsPayload addrs_{};
    MqttSettings       mqtt_{};

    // [PLAN_SENSOR_HOTSWAP, R5] Отложенная запись реестра: свои флаги и свои
    // таймеры, чтобы износ Flash от ресканов не смешивался с износом от
    // правки настроек и не блокировал её.
    bool     addrsDirty_       = false;
    uint32_t addrsDirtySinceMs_ = 0;
    // [AUD-006, ревью] Контракт одинаков у всех путей отложенной записи:
    // это АБСОЛЮТНЫЙ момент, с которого повтор разрешён (0 — ограничения
    // нет). Раньше здесь лежала относительная величина SENSOR_ADDRS_SAVE_DELAY,
    // а её читали как абсолютную: первая запись реестра блокировалась до 15 с
    // uptime, а 60-секундный откат после неудачной записи затирался.
    uint32_t addrsRetryMs_     = 0;
    bool     addrsSaveFailed_  = false;

    // Отложенная запись настроек MQTT: свой флаг и свои таймеры по той же
    // причине, что у реестра датчиков.
    bool     mqttDirty_       = false;
    uint32_t mqttDirtySinceMs_ = 0;
    // Тот же контракт, что у addrsRetryMs_: абсолютный момент повтора,
    // 0 — ограничения нет. Раньше здесь была относительная MQTT_SAVE_DELAY,
    // которую читали как абсолютную (то же смешение двух конвенций).
    uint32_t mqttRetryMs_     = 0;
    bool     mqttSaveFailed_  = false;
};

SettingsStore& settings();

} // namespace th

#endif // TH_SETTINGS_H
