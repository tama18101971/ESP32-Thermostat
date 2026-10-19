/**
 * ble/ble_service.h — склейка BLE-слоя: скан, реестр, имена, снимок.
 *
 * Живёт в loop() (LEVEL 1/2 boundary): pump() разбирает очередь реклам ПЕРЕД
 * thermostat().update(), tick() ведёт сессии и сохранение имён. HTTP-слой
 * читает только снимок, поэтому не трогает ни реестр, ни драйвер.
 */
#ifndef TH_BLE_SERVICE_H
#define TH_BLE_SERVICE_H

#include <stdint.h>
#include "config.h"

#if TH_BLE_USE

#include "ble/ble_atc.h"
#include "ble/ble_names.h"
#include "ble/ble_registry.h"
#include "ble/ble_scan_cycle.h"

namespace th {
namespace ble {

enum class DeviceState : uint8_t {
    kNew = 0,
    kLive,
    kStale,
    kRestoring
};

struct DeviceView {
    uint8_t  mac[6];
    uint8_t  format;   ///< AtcFormat: 1 = Custom, 2 = ATC
    int8_t   rssi;     ///< RSSI последней рекламы, dBm (последнее известное)
    char     name[TH_BLE_MAX_NAME_BYTES + 1];
    bool     named;
    bool     hasValue;
    int16_t  tempCenti;
    uint16_t humidityCenti;
    uint16_t voltageMv;
    uint8_t  battery;
    uint32_t ageS;
    DeviceState state;
    bool     pref;
    bool     act;
};

struct Snapshot {
    bool     available;
    uint32_t dropped;
    uint8_t  count;
    DeviceView devices[TH_BLE_MAX_DEVICES];
};

enum class RenameResult : uint8_t {
    kOk = 0,
    kNotFound,
    kFull
};

class Service {
public:
    /** Сброс состояния. BLE-стек инициализируется позже, из tick(). */
    void begin(uint32_t nowMs);

    /** Момент, после которого разрешена инициализация BLE (bootReadyMs + 1 с). */
    void setInitAt(uint32_t atMs) { initAtMs_ = atMs; }

    /** Активный источник для снимка: вызывается Thermostat после выбора. */
    void setActiveView(bool bleActive, bool restoring, const uint8_t* mac);

    /** Загрузить имена из REC_BLE_NAMES (после storage().begin()). */
    void loadNames();

    /**
     * Восстановить сохранённый BLE-выбор, если DS18B20 нет.
     * Вызывается Thermostat при BOOT: наличие DS18B20 имеет приоритет.
     * Повторные вызовы безопасны (срабатывает один раз).
     */
    void applySavedPreference();

    /** Разобрать очередь реклам; публикует снимок не чаще раза в секунду. */
    void pump(uint32_t nowMs);

    /** Автомат сессий, паузы и отложенная запись имён. */
    void tick(uint32_t nowMs);

    // --- состояние для Thermostat (только loop-поток) ---
    bool     preferredBle() const { return preferredBle_; }
    /** Растёт при каждом выборе: Thermostat по нему вызывает src::setPreferred. */
    uint8_t  preferenceVersion() const { return prefVersion_; }
    bool     preferredLive(uint32_t nowMs) const;
    /** Значение выбранного BLE-датчика: СЫРОЕ, без фильтрации. BLE-датчики
     *  идут без Median3/Kalman — они показывают готовую температуру, а лаг
     *  цепочки заставлял регулятор отставать от карточки датчика. */
    float    preferredValue() const { return value_; }
    bool     takeNewSample() { const bool v = newSample_; newSample_ = false; return v; }
    const uint8_t* preferredMac() const { return preferredMac_; }
    /** Копия MAC под блокировкой: HTTP-поток не должен читать указатель. */
    void preferredMacCopy(uint8_t out[6]) const;

    // --- команды (проверка уже выполнена HTTP-слоем) ---
    void selectDs18b20();
    bool selectBle(const uint8_t mac[6]);
    RenameResult rename(const uint8_t mac[6], const char* name, uint8_t len);

    /** Есть ли MAC в реестре или в таблице имён (для 404 в API). */
    bool hasMac(const uint8_t mac[6]);

    /** Можно ли записать имя: MAC уже известен либо таблица не полна (409). */
    bool canName(const uint8_t mac[6]);

    /** Снимок для HTTP/UI. Копируется под блокировкой. */
    void snapshot(Snapshot& out) const;

    bool     available() const { return available_; }
    uint32_t dropped() const { return dropped_; }
    /** Число устройств в последнем опубликованном снимке (для /api/status). */
    uint8_t  deviceCount() const;

private:
    void tryInit(uint32_t nowMs);
    void handleAdv(const AtcReading& r, uint32_t nowMs);
    bool hasMacLocked(const uint8_t mac[6]) const;
    void activateBle(const uint8_t mac[6]);
    void markNamesDirty();
    void publish(uint32_t nowMs, bool force);
    void saveNamesIfDue(uint32_t nowMs);
    bool writeNames();
    bool paused(uint32_t nowMs);

    Registry  registry_;
    NameTable names_;
    ScanCycle cycle_;

    bool     started_ = false;
    uint32_t beginMs_ = 0;
    uint32_t initAtMs_ = 0;
    uint32_t initRetryMs_ = 0;
    bool     initAttempted_ = false;
    bool     available_ = false;
    uint32_t dropped_ = 0;
    uint32_t lastPumpMs_ = 0;
    uint32_t advSeen_ = 0;
    uint32_t atcSeen_ = 0;
    uint32_t lastDiagMs_ = 0;

    bool     preferredBle_ = false;
    uint8_t  prefVersion_ = 0;
    uint8_t  preferredMac_[6] = {0};
    bool     newSample_ = false;
    bool     hasValue_ = false;
    float    value_ = 0.0f;
    uint32_t lastPreferredNewMs_ = 0;

    bool     activeBle_ = false;
    bool     restoring_ = false;
    uint8_t  activeMac_[6] = {0};

    bool     heapPaused_ = false;

    bool     namesDirty_ = false;
    uint32_t namesDirtyMs_ = 0;
    bool     namesSaveFailed_ = false;
    uint32_t namesRetryMs_ = 0;

    // Сохранённый в NVS выбор источника. Не активируется при загрузке сам:
    // Thermostat решает, можно ли применить BLE (нет DS18B20).
    bool     savedBle_ = false;
    uint8_t  savedMac_[6] = {0};
    bool     savedApplied_ = false;

    mutable bool     snapValid_ = false;
    mutable uint32_t snapMs_ = 0;
    mutable Snapshot snap_;
};

Service& service();

} // namespace ble
} // namespace th

#endif // TH_BLE_USE

#endif // TH_BLE_SERVICE_H
