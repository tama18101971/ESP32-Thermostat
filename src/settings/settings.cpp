/**
 * settings.cpp — настройки термостата.
 */
#include "settings.h"
#include "clamp.h"
#include "log.h"
#include <string.h>
// [BUG-021] FLT_MAX — точная верхняя граница float, см. isFinite().
#include <float.h>

namespace th {

// ---------------------------------------------------------------------------
//  Валидация
// ---------------------------------------------------------------------------
//
// [A-L9] Правила приведения к границам вынесены в clamp.h: они нативно
// тестируются, а SettingsStore живёт в Arduino-коде. Расхождение между
// копией правил в тесте и реальным кодом — как раз тот случай, который
// нативный тест не способен поймать.
bool SettingsStore::isFinite(float v) {
    return sclamp::finite(v);
}

float SettingsStore::clampSetpoint(float v)    { return sclamp::setpoint(v); }
float SettingsStore::clampHysteresis(float v)  { return sclamp::hysteresis(v); }
float SettingsStore::clampK(float v)           { return sclamp::k(v); }
int32_t SettingsStore::clampUtcOffsetMin(int32_t v) { return sclamp::utcOffsetMin(v); }

// ---------------------------------------------------------------------------
//  Загрузка
// ---------------------------------------------------------------------------
void SettingsStore::begin() {
    s_ = Settings();
    loaded_ = false;

    SettingsPayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = 1;

    // [BUG-018] structureVersion записывалась в каждую полезную нагрузку, но
    // при чтении не проверялась нигде (кроме GraphPage). Storage::read()
    // сверяет только длину, поэтому изменение разметки структуры той же
    // длины прошло бы незаметно, и старые байты были бы истолкованы как
    // новая структура.
    if (storage().read(REC_SETTINGS, &p, sizeof(p)) && p.structureVersion == 1) {
        // Повреждённые данные в Flash не должны ломать термостат:
        // каждое поле нормализуется независимо.
        s_.setpoint   = clampSetpoint(p.setpoint);
        s_.hysteresis = clampHysteresis(p.hysteresis);
        s_.k          = clampK(p.k);
        s_.autoMode   = (p.flags & SETTINGS_FLAG_AUTO_MODE) != 0;
        // Смещение часов лежит в бывшем reserved и помечено битом 1 в flags.
        // Записи, сделанные прошивкой без часов, этого бита не содержат: для
        // них смещение не задано, и берётся значение по умолчанию из
        // config.h. Именно признак, а не само число: 0 это и «Гринвич», и
        // «не задано», и по одному числу их не различить — пришлось бы
        // запретить честное UTC+0.
        if (p.flags & SETTINGS_FLAG_UTC_OFFSET) {
            s_.utcOffsetMin = (int16_t)clampUtcOffsetMin((int32_t)(int16_t)(uint16_t)p.reserved);
        }
        loaded_ = true;
        LOG_I("CFG", "loaded from NVS");
    } else {
        // [BUG-003] Отличаем «записи не было» от «запись есть, но её формат
        // устарел». Второе — это потеря настроек пользователя, и молчать
        // об этом нельзя: снаружи это выглядит как «настройки сбросились
        // сами». Именно так выглядел переход на новую версию структуры:
        // в журнале было «no SSID configured» без единого объяснения.
        //
        // [AUD-027] Проверка наличия идёт ОТДЕЛЬНО от чтения: Storage::read()
        // отбраковывает запись по длине, поэтому проба тем же размером не могла
        // увидеть запись ДРУГОЙ длины (например, реестр датчиков версии 1 —
        // 24 байта против 49). Такой случай молча выглядел как «записи нет»,
        // и счётчик потерянных записей (nvsDropped) не рос. Теперь наличие
        // записи спрашивается у журнала напрямую.
        if (storage().exists(REC_SETTINGS)) {
            dropped_++;
            LOG_W("CFG",
                  "NVS record REJECTED (length or version differs) "
                  "- settings reset to factory");
        } else {
            LOG_W("CFG", "not found in NVS, using defaults");
        }
        s_ = Settings();
    }

    // Значения из прошивки (SSID/пароль по умолчанию) — только если в NVS пусто.
    memset(&net_, 0, sizeof(net_));
    // [BUG-018] Версия проверяется наравне с длиной, см. REC_SETTINGS выше.
    if (!storage().read(REC_NETWORK, &net_, sizeof(net_)) ||
        net_.structureVersion != 1) {
        // [BUG-003] Как и для настроек: потерянные настройки сети должны
        // быть сказаны прямо. Раньше этот случай не оставлял в журнале
        // ничего, и владелец видел только пустую форму сети.
        //
        // [AUD-027] Наличие записи проверяется отдельно от чтения: запись
        // другой длины (или другой версии) не читается вовсе, и без этой
        // проверки потеря сети выглядела бы как «сети никогда не было».
        if (storage().exists(REC_NETWORK)) {
            dropped_++;
            LOG_W("CFG",
                  "network NVS record REJECTED (length or version differs) "
                  "- WiFi reset to firmware defaults");
        }
        memset(&net_, 0, sizeof(net_));
        strncpy(net_.ssid, TH_WIFI_SSID, sizeof(net_.ssid) - 1);
        strncpy(net_.password, TH_WIFI_PASS, sizeof(net_.password) - 1);
        strncpy(net_.hostname, TH_MDNS_HOSTNAME, sizeof(net_.hostname) - 1);
        net_.staChannel = 1;
        net_.structureVersion = 1;      // [BUG-018]
        if (net_.ssid[0] != '\0') {
            storage().write(REC_NETWORK, &net_, sizeof(net_));
        }
    }
    if (net_.hostname[0] == '\0') {
        strncpy(net_.hostname, TH_MDNS_HOSTNAME, sizeof(net_.hostname) - 1);
    }

    // [PLAN_SENSOR_HOTSWAP] Реестр датчиков. Запись версии 1 (24 байта) здесь
    // просто не читается: Storage::read() сверяет длину и отдаёт false. Отказ
    // МОЛЧАТЬ не должен — владелец увидел бы пустые датчики и решил, что они
    // сгорели, поэтому говорим прямо, что реестр будет собран заново. Теряться
    // при этом ничего, кроме привязок: настройки лежат в другой записи.
    memset(&addrs_, 0, sizeof(addrs_));
    if (!storage().read(REC_SENSOR_ADDRS, &addrs_, sizeof(addrs_))) {
        // [AUD-027] Наличие записи проверяется отдельно: запись версии 1
        // (24 байта) не читается из-за длины, и без этой проверки отказ
        // оставался бы вовсе без записи в журнале — владелец увидел бы пустые
        // датчики и решил бы, что они сгорели.
        if (storage().exists(REC_SENSOR_ADDRS)) {
            dropped_++;
            LOG_W("CFG",
                  "sensor registry NVS record REJECTED (length or version differs)"
                  " - registry rebuilt, bindings lost");
        }
        memset(&addrs_, 0, sizeof(addrs_));
    }
    addrs_.structureVersion = SENSOR_ADDRS_VERSION;

    // Настройки MQTT (тип REC_MQTT). Прошивка без этой записи = MQTT выключен,
    // миграция не нужна. Отсутствие записи — норма, а не потеря настроек,
    // поэтому в журнал ничего не пишем (в отличие от сети/реестра датчиков).
    mqtt_ = MqttSettings();
    MqttSettingsPayload mp;
    memset(&mp, 0, sizeof(mp));
    if (storage().read(REC_MQTT, &mp, sizeof(mp)) &&
        mp.structureVersion == MQTT_SETTINGS_VERSION) {
        memcpy(mqtt_.host,   mp.host,   sizeof(mqtt_.host));
        memcpy(mqtt_.user,   mp.user,   sizeof(mqtt_.user));
        memcpy(mqtt_.password, mp.password, sizeof(mqtt_.password));
        memcpy(mqtt_.prefix, mp.prefix, sizeof(mqtt_.prefix));
        mqtt_.port    = mp.port;
        mqtt_.enabled = (mp.flags & MQTT_FLAG_ENABLED) != 0;
        normalizeMqtt(mqtt_);
    } else {
        mqtt_ = MqttSettings();
    }

    lastSaveMs_ = millis();
    // Если настроек не было — записать заводские один раз.
    if (!loaded_) persist();
    loaded_ = true;
}

// ---------------------------------------------------------------------------
//  Сеттеры: только ОЗУ
// ---------------------------------------------------------------------------
void SettingsStore::markDirty(uint32_t nowMs) {
    // [BUG-013] Новое изменение сбрасывает и отложенную попытку, и интервал
    // повтора: после отказа пользователь ждёт минуту, но если он осознанно
    // меняет настройку снова, ждать незачем — пробуем с обычной задержкой.
    if (!dirty_) dirtySinceMs_ = nowMs;
    dirty_ = true;
    saveRetryMs_ = SETTINGS_SAVE_DELAY;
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

void SettingsStore::setUtcOffsetMin(int32_t minutes) {
    const int32_t nv = clampUtcOffsetMin(minutes);
    if (nv == (int32_t)s_.utcOffsetMin) return;
    s_.utcOffsetMin = (int16_t)nv;
    markDirty(millis());
}

// ---------------------------------------------------------------------------
//  Отложенное сохранение
// ---------------------------------------------------------------------------
void SettingsStore::tick(uint32_t nowMs) {
    // [PLAN_SENSOR_HOTSWAP, R5] Реестр и настройки отложены независимо.
    tickAddrs(nowMs);
    // MQTT: своя отложенная запись, независимая от настроек и реестра.
    tickMqtt(nowMs);
    if (!dirty_) return;
    if ((uint32_t)(nowMs - dirtySinceMs_) < saveRetryMs_) return;
    persist();
}

bool SettingsStore::persist() {
    SettingsPayload p;
    memset(&p, 0, sizeof(p));
    p.setpoint         = s_.setpoint;
    p.hysteresis       = s_.hysteresis;
    p.k                = s_.k;
    p.flags            = (s_.autoMode ? SETTINGS_FLAG_AUTO_MODE : 0u)
                       | SETTINGS_FLAG_UTC_OFFSET;
    p.reserved         = (uint32_t)(uint16_t)(int16_t)s_.utcOffsetMin;
    p.structureVersion = 1;

    if (!storage().write(REC_SETTINGS, &p, sizeof(p))) {
        // [BUG-013] Раньше при отказе dirty_ оставалось поднятым, а
        // dirtySinceMs_ не обновлялось — значит tick() вызывал persist()
        // НА КАЖДОМ проходе петли, то есть до тысячи попыток записи в
        // секунду, плюс строка ERROR в журнал на каждой попытке. При
        // гарантированно неработающем хранилище это износ Flash и забитый
        // порт без всякой пользы.
        //
        // Теперь после отказа ждём saveRetryMs_ и повторяем, а журналируем
        // не чаще раза в минуту.
        const uint32_t now = millis();
        saveRetryMs_ = SETTINGS_SAVE_RETRY_MS;
        dirtySinceMs_ = now;
        if ((uint32_t)(now - lastFailLogMs_) >= 60000UL) {
            lastFailLogMs_ = now;
            LOG_E("CFG",
                  "NVS write failed (err=%u), retry in %u s",
                  (unsigned)storage().lastError(),
                  (unsigned)(SETTINGS_SAVE_RETRY_MS / 1000));
        }
        return false;
    }

    dirty_      = false;
    dirtySinceMs_ = 0;
    lastSaveMs_ = millis();
    saveCount_++;
    saveRetryMs_ = SETTINGS_SAVE_DELAY;

    LOG_I("CFG",
         "saved: setpoint=%.2f hysteresis=%.2f k=%.2f auto=%d"
         " utcOffset=%+d min",
         (double)s_.setpoint, (double)s_.hysteresis, (double)s_.k,
         (int)s_.autoMode, (int)s_.utcOffsetMin);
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
    net_.structureVersion = 1;          // [BUG-018]
    storage().write(REC_NETWORK, &net_, sizeof(net_));

    // MQTT к заводским: выключен. Отдельная запись, как у сети; dirty-флаги
    // снимаются, чтобы отложенный tick не переписал только что сохранённое.
    mqtt_ = MqttSettings();
    mqttDirty_ = false;
    {
        MqttSettingsPayload mp;
        memset(&mp, 0, sizeof(mp));
        memcpy(mp.prefix, mqtt_.prefix, sizeof(mp.prefix));
        mp.port = mqtt_.port;
        mp.flags = 0;
        mp.structureVersion = MQTT_SETTINGS_VERSION;
        storage().write(REC_MQTT, &mp, sizeof(mp));
    }

    LOG_W("CFG", "factory reset applied");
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
    net_.structureVersion = 1;          // [BUG-018]
    storage().write(REC_NETWORK, &net_, sizeof(net_));
    LOG_I("CFG", "network updated, channel=%u, pass=%s",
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
//  Реестр датчиков
// ---------------------------------------------------------------------------
bool SettingsStore::getSensorAddrs(SensorAddrsPayload& out) const {
    out = addrs_;
    for (uint8_t k = 0; k < 4; k++) {
        if (addrs_.known[k]) return true;
    }
    return false;
}

// [PLAN_SENSOR_HOTSWAP] Немедленная запись остаётся для ПЕРВОГО назначения:
// реестр пуст, и его надо записать сейчас, иначе после сброса питания тот же
// датчик снова будет опознаваться как новый. Дальше изменения набора идут через
// markSensorAddrsDirty() — см. R5 про износ Flash.
bool SettingsStore::setSensorAddrs(const SensorAddrsPayload& in) {
    addrs_ = in;
    addrs_.structureVersion = SENSOR_ADDRS_VERSION;
    return storage().write(REC_SENSOR_ADDRS, &addrs_, sizeof(addrs_));
}

// [PLAN_SENSOR_HOTSWAP, R5] Отложенная запись. Вызывается из rescan(), который
// идёт каждые TH_SENSOR_RESCAN_MS: без отсрочки «мигающий» датчик писал бы в
// NVS каждые 10 с, а это сотни записей в сутки на пустом месте.
void SettingsStore::markSensorAddrsDirty(uint32_t nowMs) {
    // Запись состояла, а теперь состоит — отложенная попытка бессмысленна.
    if (!addrsDirty_) addrsDirtySinceMs_ = nowMs;
    addrsDirty_ = true;
    // [AUD-021] addrsRetryMs_ — АБСОЛЮТНЫЙ момент, с которого запись можно
    // повторить (0 — ограничения нет). Сюда раньше клалось относительное
    // SENSOR_ADDRS_SAVE_DELAY, а сравнение идёт как (nowMs - addrsRetryMs_):
    // значение вычиталось из «сейчас», проверка теряла смысл, и 60-секундный
    // откат после неудачной записи затирался следующим же markSensorAddrsDirty().
    // Теперь откат переживает пометку «грязно» и снимается только успехом.
}

void SettingsStore::tickAddrs(uint32_t nowMs) {
    if (!addrsDirty_) return;
    if ((int32_t)(nowMs - addrsDirtySinceMs_) < (int32_t)SENSOR_ADDRS_SAVE_DELAY) return;
    if (addrsRetryMs_ != 0 && (int32_t)(nowMs - addrsRetryMs_) < 0) return;

    addrs_.structureVersion = SENSOR_ADDRS_VERSION;
    if (storage().write(REC_SENSOR_ADDRS, &addrs_, sizeof(addrs_))) {
        // [AUD-006, ревью] Флаг «грязно» снимается ТОЛЬКО после успешной
        // записи. Раньше он снимался ДО неё, и откат (60 с) был обещан, но
        // повтора не происходило: tick() выходил по «!addrsDirty_» — и потеря
        // реестра датчиков молчала до перезагрузки.
        addrsDirty_    = false;
        addrsRetryMs_  = 0;   // отката больше нет
        uint8_t known = 0;
        for (uint8_t k = 0; k < 4; k++) { if (addrs_.known[k]) known++; }
        LOG_I("CFG", "sensor registry saved: %u known address(es)", (unsigned)known);
    } else {
        // Отказ не должен превращаться в тысячи попыток: тот же приём, что в
        // persist() для настроек (BUG-013).
        addrsRetryMs_ = nowMs + SETTINGS_SAVE_RETRY_MS;
        LOG_W("CFG",
              "sensor registry: NVS write failed (code %u), retry in %u s",
              (unsigned)storage().lastError(),
              (unsigned)(SETTINGS_SAVE_RETRY_MS / 1000));
    }
}

// ---------------------------------------------------------------------------
//  MQTT / Home Assistant
// ---------------------------------------------------------------------------
void SettingsStore::normalizeMqtt(MqttSettings& m) {
    // Длины: строки приходят из ограниченных буферов, но нормализация здесь —
    // единственное место, где правило «строка помещается» применяется до
    // записи в Flash, поэтому завершающий '\0' выставляется явно.
    m.host[sizeof(m.host) - 1]         = '\0';
    m.user[sizeof(m.user) - 1]         = '\0';
    m.password[sizeof(m.password) - 1] = '\0';
    m.prefix[sizeof(m.prefix) - 1]     = '\0';

    if (m.prefix[0] == '\0') {
        strncpy(m.prefix, TH_MQTT_DEFAULT_PREFIX, sizeof(m.prefix) - 1);
        m.prefix[sizeof(m.prefix) - 1] = '\0';
    }
    // Порт: 0 — «не задан» (берём умолчание). Диапазон 1..65535, значение —
    // uint16, поэтому верхняя граница уже гарантирована типом.
    if (m.port == 0) m.port = TH_MQTT_DEFAULT_PORT;

    // enabled без хоста смысла не имеет: подключаться некуда. Это и есть
    // состояние «MQTT выключен» по умолчанию — попыток соединения нет.
    if (m.host[0] == '\0') m.enabled = false;
}

void SettingsStore::setMqtt(const MqttSettings& in) {
    MqttSettings next = in;
    normalizeMqtt(next);

    if (memcmp(&next, &mqtt_, sizeof(next)) == 0) return;
    mqtt_ = next;

    if (!mqttDirty_) mqttDirtySinceMs_ = millis();
    mqttDirty_ = true;
    // [AUD-006, ревью] Откат (mqttRetryMs_) намеренно НЕ сбрасывается: он
    // означает «хранилище недавно отказало», и новая правка не должна его
    // стирать — иначе отказ приводит к повторной записи каждые 5 с.
}

void SettingsStore::tickMqtt(uint32_t nowMs) {
    if (!mqttDirty_) return;
    if ((int32_t)(nowMs - mqttDirtySinceMs_) < (int32_t)MQTT_SAVE_DELAY) return;
    // [AUD-006, ревью] Контракт тот же, что у реестра датчиков: mqttRetryMs_
    // — абсолютный момент повтора, 0 — ограничения нет.
    if (mqttRetryMs_ != 0 && (int32_t)(nowMs - mqttRetryMs_) < 0) return;

    MqttSettingsPayload mp;
    memset(&mp, 0, sizeof(mp));
    memcpy(mp.host, mqtt_.host, sizeof(mp.host));
    memcpy(mp.user, mqtt_.user, sizeof(mp.user));
    memcpy(mp.password, mqtt_.password, sizeof(mp.password));
    memcpy(mp.prefix, mqtt_.prefix, sizeof(mp.prefix));
    mp.port = mqtt_.port;
    mp.flags = mqtt_.enabled ? MQTT_FLAG_ENABLED : 0u;
    mp.structureVersion = MQTT_SETTINGS_VERSION;

    if (storage().write(REC_MQTT, &mp, sizeof(mp))) {
        // Флаг снимается ТОЛЬКО после УСПЕШНОЙ записи — как в persist().
        // Снять его до записи значило бы: при отказе настройки остались бы
        // лишь в ОЗУ и молча пропали после перезагрузки, а строка «retry»
        // обещала бы повтор, которого не будет (top-guard `!mqttDirty_`).
        mqttDirty_   = false;
        mqttRetryMs_ = 0;   // отката больше нет
        LOG_I("MQTT", "settings saved: host=%s port=%u enabled=%d pass=%s",
              mqtt_.host, (unsigned)mqtt_.port, (int)mqtt_.enabled,
              mqtt_.password[0] ? "set" : "none");
    } else {
        // Отказ не превращается в тысячи попыток — тот же приём, что в persist():
        // ждём SETTINGS_SAVE_RETRY_MS и повторяем, флаг dirty остаётся поднятым.
        mqttRetryMs_ = nowMs + SETTINGS_SAVE_RETRY_MS;
        LOG_W("MQTT",
              "settings: NVS write failed (code %u), retry in %u s",
              (unsigned)storage().lastError(),
              (unsigned)(SETTINGS_SAVE_RETRY_MS / 1000));
    }
}

SettingsStore& settings() {
    static SettingsStore instance;
    return instance;
}

} // namespace th
