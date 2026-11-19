/**
 * safety.cpp — защита от опасных состояний.
 */
#include "safety.h"
#include "log.h"
#include "port/board.h"
#include <Arduino.h>

namespace th {
namespace safety {

static uint32_t s_lastFeedMs   = 0;
static bool     s_armed        = false;
static bool     s_forcedOff    = false;   // блокировка по watchdog
static bool     s_otaLock      = false;   // блокировка на время прошивки [BUG-002]
// [A-H2] Момент, когда блокировка прошивки истекает сама. 0 = блокировки нет.
static uint32_t s_otaLockUntil = 0;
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
bool locked() { return s_forcedOff || s_otaLock || port::boardRelayWatchdogTripped(); }

bool begin() {
    // ---- ШАГ 0 БЕЗОПАСНОСТИ: реле выключено, ДО всего остального ----
    // Это единственное место, где пин пишется напрямую: Thermostat ещё
    // не существует. Сразу после этого его relay_ тоже выставляется в
    // false в Thermostat::begin(), так что состояния согласованы.
    //
    // boardInit() переводит выводы и выключает реле, а также проверяет
    // компиляцией, что пин реле не является бут-страпингом ЭТОЙ платформы.
    // Раньше здесь стоял static_assert(TH_RELAY_PIN == 16, "... ESP8266
    // boot strap ..."): он называл конкретные пины ESP8266 и срабатывал при
    // любой смене платы. Теперь проверка живёт в port/board.h и спрашивает
    // список страпингов платформы, поэтому та же гарантия выполняется и на
    // ESP32, и на ESP32-C3 — но по их собственным спискам.
    port::boardInit();

    s_lastFeedMs  = millis();
    s_armed       = true;
    s_forcedOff   = false;
    s_otaLock     = false;
    s_otaLockUntil = 0;
    s_forcedCount = 0;
#if defined(TH_RELAY2_PIN) && TH_RELAY2_PIN >= 0
LOG_I("SAFE", "relay forced OFF at boot (GPIO%d + mirror GPIO%d, %s)",
        (int)TH_RELAY_PIN, (int)TH_RELAY2_PIN, port::kPlatformName);
#else
LOG_I("SAFE", "relay forced OFF at boot (GPIO%d, %s)",
        (int)TH_RELAY_PIN, port::kPlatformName);
#endif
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
    LOG_E("SAFE", "relay lock set (watchdog)");
}

void rearm() {
    // Блокировку OTA rearm() НЕ снимает: её снимает только явное
    // подтверждение пользователя (otaLock(false)) [BUG-002].
    if (!s_forcedOff) return;
    s_forcedOff = false;
    LOG_W("SAFE", "relay re-armed (main loop alive)");
}

void otaLock(bool on) {
    // [A-H2] Ставим срок ДО проверки на неизменность: повторный вызов
    // otaLock(true) (например, второе открытие /update) должен продлить
    // блокировку, а не молча проигнорироваться.
    if (on) s_otaLockUntil = millis() + TH_OTA_LOCK_TIMEOUT_MS;
    if (s_otaLock == on) return;
    s_otaLock = on;
    if (!on) s_otaLockUntil = 0;
    LOG_W("SAFE", "OTA relay lock %s",
          on ? "ENGAGED" : "released");
}

void otaTouch() {
    // [A-H2] Идёт загрузка прошивки — блокировку продлеваем. Иначе долгая
    // передача (медленный канал) упёрлась бы в таймаут и вернула управление
    // реле ровно в тот момент, когда идёт запись во Flash.
    if (!s_otaLock) return;
    s_otaLockUntil = millis() + TH_OTA_LOCK_TIMEOUT_MS;
}

void feed() {
    s_lastFeedMs = millis();
    port::boardFeedRelayWatchdog();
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

    // [A-H2] Истечение срока OTA-блокировки. Проверка через знаковую разность
    // (int32_t), а не «now >= until»: millis() переполняется каждые 49,7
    // суток, и простое сравнение перестало бы работать после переполнения.
    // Событие не повторяется: срок обнуляется вместе с флагом.
    if (s_otaLock && (int32_t)(now - s_otaLockUntil) >= 0) {
        s_otaLock      = false;
        s_otaLockUntil = 0;
        LOG_W("SAFE", "OTA lock released (timeout)");
    }
}

} // namespace safety
} // namespace th
