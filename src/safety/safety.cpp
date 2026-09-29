/**
 * safety.cpp — защита от опасных состояний.
 */
#include "safety.h"
#include "log.h"
#include <Arduino.h>

namespace th {
namespace safety {

static uint32_t s_lastFeedMs   = 0;
static bool     s_armed        = false;
static bool     s_forcedOff    = false;   // блокировка по watchdog
static bool     s_otaLock      = false;   // блокировка на время прошивки [BUG-002]
static uint32_t s_forcedCount  = 0;
static bool     s_nvsHealthy   = true;

bool relayForcedOff()   { return s_forcedOff; }
bool otaLocked()        { return s_otaLock; }
uint32_t forcedOffCount() { return s_forcedCount; }
bool nvsHealthy()       { return s_nvsHealthy; }

/**
 * Единая проверка блокировки. Её использует Thermostat::setRelay() перед
 * включением реле — это единственный барьер между аварийным состоянием и
 * нагревом.
 */
bool locked() { return s_forcedOff || s_otaLock; }

bool begin() {
    // ---- ШАГ 0 БЕЗОПАСНОСТИ: реле выключено, ДО всего остального ----
    // Это единственное место, где пин пишется напрямую: Thermostat ещё
    // не существует. Сразу после этого его relay_ тоже выставляется в
    // false в Thermostat::begin(), так что состояния согласованы.
    pinMode(TH_RELAY_PIN, OUTPUT);
    digitalWrite(TH_RELAY_PIN, LOW);

    // Компиляционная проверка выбора пина: GPIO0/2/15 участвуют
    // в процедуре загрузки ESP8266 и не должны управлять реле.
    static_assert(TH_RELAY_PIN == 16,
                  "RELAY_PIN must be GPIO16: the only pin unused by the ESP8266 "
                  "boot strap. GPIO0/2/15 must never drive a heating relay.");
#if TH_STATUS_LED_USE
    pinMode(TH_STATUS_LED_PIN, OUTPUT);
    digitalWrite(TH_STATUS_LED_PIN, LOW);
#endif

    s_lastFeedMs  = millis();
    s_armed       = true;
    s_forcedOff   = false;
    s_otaLock     = false;
    s_forcedCount = 0;
    logInfo(F("Safety: relay forced OFF at boot (GPIO16)"));
    return true;
}

void relayOff() {
    // Пин НЕ пишем — этим занимается Thermostat::applyLatch(), чтобы
    // запись в пин всегда шла в паре с обновлением Thermostat::relay_
    // [BUG-001]. Иначе возникает рассинхрон: прошивка считает реле
    // включённым, а пин LOW, и нагрев молча не работает.
    if (s_forcedOff) return;
    s_forcedOff   = true;
    s_forcedCount++;
    logError(F("Safety: relay lock set (watchdog)"));
}

void rearm() {
    // Блокировку OTA rearm() НЕ снимает: её снимает только явное
    // подтверждение пользователя (otaLock(false)) [BUG-002].
    if (!s_forcedOff) return;
    s_forcedOff = false;
    logWarn(F("Safety: relay re-armed (main loop alive)"));
}

void otaLock(bool on) {
    if (s_otaLock == on) return;
    s_otaLock = on;
    logPrint(tlog::LVL_WARN, "Safety: OTA relay lock %s",
             on ? "ENGAGED" : "released");
}

void feed() {
    s_lastFeedMs = millis();
}

void setNvsHealthy(bool v) { s_nvsHealthy = v; }

void tick() {
    if (!s_armed) return;

    const uint32_t now = millis();
    if ((uint32_t)(now - s_lastFeedMs) > TH_SAFETY_LOOP_TIMEOUT_MS) {
        // Главный цикл не идёт — считаем это аварией. Блокировку снимает
        // rearm(), который вызовет живой цикл с достоверной температурой.
        relayOff();
        s_lastFeedMs = now;   // чтобы не срабатывать каждый проход
    }
}

} // namespace safety
} // namespace th
