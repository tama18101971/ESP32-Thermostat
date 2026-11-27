/**
 * safety.cpp — защита от опасных состояний.
 */
#include "safety.h"
#include "log.h"
#include "port/board.h"
#include <Arduino.h>
#include <atomic>

namespace th {
namespace safety {

static uint32_t s_lastFeedMs   = 0;
static bool     s_armed        = false;
static bool     s_forcedOff    = false;   // блокировка по watchdog
static std::atomic<bool> s_otaLock{false}; // блокировка на время прошивки [BUG-002]
static uint32_t s_forcedCount  = 0;
// До результата storage().begin() реле остаётся заблокированным: настройки
// по умолчанию нельзя принимать за сохранённую политику отопления.
static std::atomic<bool> s_nvsHealthy{false};

bool relayForcedOff()   { return s_forcedOff; }
bool otaLocked()        { return s_otaLock.load(); }
uint32_t forcedOffCount() { return s_forcedCount; }
bool nvsHealthy()       { return s_nvsHealthy.load(); }

/**
 * Единая проверка блокировки. Её использует Thermostat::setRelay() перед
 * включением реле — это единственный барьер между аварийным состоянием и
 * нагревом.
 */
bool locked() {
    return s_forcedOff || s_otaLock.load() || !s_nvsHealthy.load() ||
           port::boardRelayWatchdogTripped();
}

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
    port::boardSetRelayInhibited(false);

    s_lastFeedMs  = millis();
    s_armed       = true;
    s_forcedOff   = false;
    s_otaLock     = false;
    s_nvsHealthy.store(false);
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
    // Блокировку OTA rearm() НЕ снимает: её снимает только OTA-cleanup после
    // abort/remount или явное подтверждение пользователя.
    if (!s_forcedOff) return;
    s_forcedOff = false;
    LOG_W("SAFE", "relay re-armed (main loop alive)");
}

void otaLock(bool on) {
    if (s_otaLock.load() == on) return;
    // GPIO-защёлка сериализует физический выход с уже выполняющимся
    // boardSetRelay(true) на ESP32. Сначала запрещаем GPIO, затем публикуем
    // lock в логике; при снятии порядок обратный по смыслу — основной флаг
    // остаётся поднятым, пока аппаратный запрет уже снят.
    port::boardSetRelayInhibited(on);
    s_otaLock.store(on);
    LOG_W("SAFE", "OTA relay lock %s",
          on ? "ENGAGED" : "released");
}

void feed() {
    s_lastFeedMs = millis();
    port::boardFeedRelayWatchdog();
}

void setNvsHealthy(bool v) { s_nvsHealthy.store(v); }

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
