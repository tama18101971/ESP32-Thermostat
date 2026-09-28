/**
 * settings.cpp — настройки термостата.
 */
#include "settings.h"
#include "log.h"
#include <string.h>

namespace th {

// ---------------------------------------------------------------------------
//  Валидация
// ---------------------------------------------------------------------------
bool SettingsStore::isFinite(float v) {
    return (v == v) && (v <= 3.0e38f) && (v >= -3.0e38f);
}

float SettingsStore::clampSetpoint(float v) {
    if (!isFinite(v)) return TH_DEFAULT_SETPOINT;
    if (v < TH_SETPOINT_MIN) return TH_SETPOINT_MIN;
    if (v > TH_SETPOINT_MAX) return TH_SETPOINT_MAX;
    return v;
}

float SettingsStore::clampHysteresis(float v) {
    if (!isFinite(v)) return TH_DEFAULT_HYSTERESIS;
    if (v < TH_HYSTERESIS_MIN) return TH_HYSTERESIS_MIN;
    if (v > TH_HYSTERESIS_MAX) return TH_HYSTERESIS_MAX;
    return v;
}

float SettingsStore::clampK(float v) {
    if (!isFinite(v)) return TH_DEFAULT_K;
    if (v < TH_K_MIN) return TH_K_MIN;
    if (v > TH_K_MAX) return TH_K_MAX;
    return v;
}

// ---------------------------------------------------------------------------
//  Загрузка
// ---------------------------------------------------------------------------
void SettingsStore::begin() {
    s_ = Settings();
    loaded_ = false;

    SettingsPayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = 1;

    if (storage().read(REC_SETTINGS, &p, sizeof(p))) {
        // Повреждённые данные в Flash не должны ломать термостат:
        // каждое поле нормализуется независимо.
        s_.setpoint   = clampSetpoint(p.setpoint);
        s_.hysteresis = clampHysteresis(p.hysteresis);
        s_.k          = clampK(p.k);
        s_.autoMode   = (p.flags & 0x1u) != 0;
        loaded_ = true;
        logInfo(F("Settings: loaded from NVS"));
    } else {
        s_ = Settings();
        logWarn(F("Settings: not found in NVS, using defaults"));
    }

    // Значения из прошивки (SSID/пароль по умолчанию) — только если в NVS пусто.
    memset(&net_, 0, sizeof(net_));
    if (!storage().read(REC_NETWORK, &net_, sizeof(net_))) {
        memset(&net_, 0, sizeof(net_));
        strncpy(net_.ssid, TH_WIFI_SSID, sizeof(net_.ssid) - 1);
        strncpy(net_.password, TH_WIFI_PASS, sizeof(net_.password) - 1);
        strncpy(net_.hostname, TH_MDNS_HOSTNAME, sizeof(net_.hostname) - 1);
        net_.staChannel = 1;
        if (net_.ssid[0] != '\0') {
            storage().write(REC_NETWORK, &net_, sizeof(net_));
        }
    }
    if (net_.hostname[0] == '\0') {
        strncpy(net_.hostname, TH_MDNS_HOSTNAME, sizeof(net_.hostname) - 1);
    }

    memset(&addrs_, 0, sizeof(addrs_));
    storage().read(REC_SENSOR_ADDRS, &addrs_, sizeof(addrs_));

    lastSaveMs_ = millis();
    // Если настроек не было — записать заводские один раз.
    if (!loaded_) persist();
    loaded_ = true;
}

// ---------------------------------------------------------------------------
//  Сеттеры: только ОЗУ
// ---------------------------------------------------------------------------
void SettingsStore::markDirty(uint32_t nowMs) {
    if (!dirty_) dirtySinceMs_ = nowMs;
    dirty_ = true;
    (void)nowMs;
}

void SettingsStore::setSetpoint(float v) {
    float nv = clampSetpoint(v);
    if (nv == s_.setpoint) return;
    s_.setpoint = nv;
    markDirty(millis());
}

void SettingsStore::setHysteresis(float v) {
    float nv = clampHysteresis(v);
    if (nv == s_.hysteresis) return;
    s_.hysteresis = nv;
    markDirty(millis());
}

void SettingsStore::setK(float v) {
    float nv = clampK(v);
    if (nv == s_.k) return;
    s_.k = nv;
    markDirty(millis());
}

void SettingsStore::setAutoMode(bool on) {
    if (on == s_.autoMode) return;
    s_.autoMode = on;
    markDirty(millis());
}

// ---------------------------------------------------------------------------
//  Отложенное сохранение
// ---------------------------------------------------------------------------
void SettingsStore::tick(uint32_t nowMs) {
    if (!dirty_) return;
    if ((uint32_t)(nowMs - dirtySinceMs_) < SETTINGS_SAVE_DELAY) return;
    persist();
}

bool SettingsStore::persist() {
    SettingsPayload p;
    memset(&p, 0, sizeof(p));
    p.setpoint         = s_.setpoint;
    p.hysteresis       = s_.hysteresis;
    p.k                = s_.k;
    p.flags            = s_.autoMode ? 0x1u : 0x0u;
    p.structureVersion = 1;

    if (!storage().write(REC_SETTINGS, &p, sizeof(p))) {
        logPrint(tlog::LVL_ERROR, "Settings: NVS write failed (err=%u)", (unsigned)storage().lastError());
        return false;
    }

    dirty_      = false;
    lastSaveMs_ = millis();
    saveCount_++;

    logPrint(tlog::LVL_INFO, "Settings saved: setpoint=%.2f hysteresis=%.2f k=%.2f auto=%d",
             (double)s_.setpoint, (double)s_.hysteresis, (double)s_.k, (int)s_.autoMode);
    return true;
}

bool SettingsStore::flush() {
    if (!dirty_) return true;
    return persist();
}

void SettingsStore::factoryReset() {
    s_ = Settings();
    persist();

    memset(&net_, 0, sizeof(net_));
    strncpy(net_.ssid, TH_WIFI_SSID, sizeof(net_.ssid) - 1);
    strncpy(net_.password, TH_WIFI_PASS, sizeof(net_.password) - 1);
    strncpy(net_.hostname, TH_MDNS_HOSTNAME, sizeof(net_.hostname) - 1);
    net_.staChannel = 1;
    storage().write(REC_NETWORK, &net_, sizeof(net_));

    logWarn(F("Settings: factory reset applied"));
}

// ---------------------------------------------------------------------------
//  Сеть
// ---------------------------------------------------------------------------
void SettingsStore::setNetwork(const char* ssid, const char* pass, const char* hostname,
                               uint8_t staChannel) {
    // pass == nullptr -> прежний пароль сохраняем. memset ниже обнуляет всю
    // структуру, поэтому прежнее значение нужно снять заранее. Так пустое
    // поле пароля в UI не затирает рабочий пароль, сохранённый в NVS.
    char keepPass[sizeof(net_.password)];
    const bool keepPassword = (pass == nullptr);
    if (keepPassword) memcpy(keepPass, net_.password, sizeof(keepPass));

    memset(&net_, 0, sizeof(net_));
    if (ssid)     strncpy(net_.ssid,     ssid,     sizeof(net_.ssid) - 1);
    if (keepPassword) memcpy(net_.password, keepPass, sizeof(net_.password));
    else if (pass) strncpy(net_.password, pass,     sizeof(net_.password) - 1);
    if (hostname) strncpy(net_.hostname, hostname, sizeof(net_.hostname) - 1);
    if (net_.hostname[0] == '\0') strncpy(net_.hostname, TH_MDNS_HOSTNAME, sizeof(net_.hostname) - 1);
    net_.staChannel = (staChannel >= 1 && staChannel <= 13) ? staChannel : 0;
    storage().write(REC_NETWORK, &net_, sizeof(net_));
    logPrint(tlog::LVL_INFO, "Settings: network updated, channel=%u, pass=%s",
             (unsigned)net_.staChannel, keepPassword ? "kept" : "set");
}

bool SettingsStore::getNetwork(char* ssid, size_t ssidLen, char* pass, size_t passLen,
                              char* host, size_t hostLen) const {
    if (ssid && ssidLen) { strncpy(ssid, net_.ssid, ssidLen - 1); ssid[ssidLen - 1] = '\0'; }
    if (pass && passLen) { strncpy(pass, net_.password, passLen - 1); pass[passLen - 1] = '\0'; }
    if (host && hostLen) { strncpy(host, net_.hostname, hostLen - 1); host[hostLen - 1] = '\0'; }
    return net_.ssid[0] != '\0';
}

// ---------------------------------------------------------------------------
//  Адреса датчиков
// ---------------------------------------------------------------------------
bool SettingsStore::getSensorAddrs(SensorAddrsPayload& out) const {
    out = addrs_;
    return addrs_.valid[0] || addrs_.valid[1];
}

bool SettingsStore::setSensorAddrs(const SensorAddrsPayload& in) {
    addrs_ = in;
    return storage().write(REC_SENSOR_ADDRS, &addrs_, sizeof(addrs_));
}

SettingsStore& settings() {
    static SettingsStore instance;
    return instance;
}

} // namespace th
