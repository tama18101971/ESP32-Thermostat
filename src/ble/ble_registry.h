/**
 * ble/ble_registry.h — реестр BLE-датчиков и правило свежести.
 *
 * ЧИСТЫЙ заголовок: время передаётся аргументом, Arduino/BLE не тянется.
 * Проверяется нативным тестом (test/test_ble_adv).
 *
 * Ключевые правила (план §5.2):
 *   * ключ — MAC, не больше TH_BLE_MAX_DEVICES;
 *   * счётчик измерения, а не пакеты: реклама повторяет последнее измерение;
 *   * новый счётчик -> новое измерение, период оценивается по интервалу между
 *     новыми измерениями (EMA 3:1);
 *   * тот же счётчик и те же значения -> дубликат, обновляется только lastSeen;
 *   * тот же счётчик, другие значения -> конфликт, запись не меняется;
 *   * полный реестр вытесняет запись с наименьшим lastSeenMs, кроме
 *     предпочтительной; если вытеснить некого — kOverflow.
 */
#ifndef TH_BLE_REGISTRY_H
#define TH_BLE_REGISTRY_H

#include <stdint.h>
#include <string.h>
#include "config.h"
#include "ble/ble_atc.h"

namespace th {
namespace ble {

enum class Ingest : uint8_t {
    kNewDevice = 0,
    kNewMeasurement,
    kDuplicate,
    kConflict,
    kOverflow
};

struct Entry {
    uint8_t  mac[6] = {0};
    bool     used = false;
    bool     hasValue = false;
    int16_t  tempCenti = 0;
    uint16_t humidityCenti = 0;
    uint16_t voltageMv = 0;
    uint8_t  battery = 0xFF;
    uint8_t  counter = 0;
    uint32_t lastSeenMs = 0;
    uint32_t lastNewMs = 0;
    uint32_t periodMs = 0;
    uint8_t  addrType = 0;
    int8_t   rssi = 0;
    uint8_t  format = 0;   ///< AtcFormat: 1 = Custom, 2 = ATC
};

class Registry {
public:
    void reset() {
        for (uint8_t i = 0; i < TH_BLE_MAX_DEVICES; i++) entries_[i] = Entry();
        count_ = 0;
    }

    uint8_t count() const { return count_; }
    const Entry* at(uint8_t i) const {
        return (i < TH_BLE_MAX_DEVICES && entries_[i].used) ? &entries_[i] : nullptr;
    }
    Entry* mutableAt(uint8_t i) {
        return (i < TH_BLE_MAX_DEVICES && entries_[i].used) ? &entries_[i] : nullptr;
    }

    const Entry* find(const uint8_t mac[6]) const {
        for (uint8_t i = 0; i < TH_BLE_MAX_DEVICES; i++) {
            if (entries_[i].used && macEqual(entries_[i].mac, mac)) return &entries_[i];
        }
        return nullptr;
    }

    Entry* find(const uint8_t mac[6]) {
        for (uint8_t i = 0; i < TH_BLE_MAX_DEVICES; i++) {
            if (entries_[i].used && macEqual(entries_[i].mac, mac)) return &entries_[i];
        }
        return nullptr;
    }

    /** Свежесть записи: три наблюдаемых периода измерения. */
    static uint32_t staleMs(const Entry& e) {
        const uint32_t period = e.periodMs ? e.periodMs : (uint32_t)TH_BLE_PERIOD_DEFAULT_MS;
        uint32_t v = (uint32_t)TH_BLE_STALE_PERIODS * period;
        if (v < TH_BLE_STALE_MIN_MS) v = TH_BLE_STALE_MIN_MS;
        if (v > TH_BLE_STALE_MAX_MS) v = TH_BLE_STALE_MAX_MS;
        return v;
    }

    static bool live(const Entry& e, uint32_t nowMs) {
        return e.hasValue && (uint32_t)(nowMs - e.lastNewMs) < staleMs(e);
    }

    /**
     * Принять разобранное измерение.
     *
     * @param r            измерение
     * @param nowMs        текущее время
     * @param preferredMac MAC предпочтительного датчика (может быть nullptr):
     *                     такая запись не вытесняется из полного реестра
     */
    Ingest ingest(const AtcReading& r, uint32_t nowMs,
                  const uint8_t* preferredMac = nullptr) {
        Entry* e = find(r.mac);
        if (!e) {
            e = allocSlot(preferredMac);
            if (!e) return Ingest::kOverflow;

            memset(e, 0, sizeof(*e));
            e->used = true;
            macCopy(e->mac, r.mac);
            e->addrType = r.addrType;
            e->rssi     = r.rssi;
            e->lastSeenMs = nowMs;
            e->lastNewMs  = nowMs;
            e->counter    = r.counter;
            applyValues(*e, r);
            e->hasValue = true;
            count_++;
            return Ingest::kNewDevice;
        }

        e->lastSeenMs = nowMs;
        e->rssi       = r.rssi;
        e->addrType   = r.addrType;

        if (r.counter != e->counter) {
            const uint32_t d = (uint32_t)(nowMs - e->lastNewMs);
            if (d >= 2000UL && d <= 3600000UL) {
                e->periodMs = (e->periodMs == 0)
                                  ? d
                                  : (uint32_t)(((uint64_t)e->periodMs * 3ULL + d) / 4ULL);
            }
            e->lastNewMs = nowMs;
            e->counter   = r.counter;
            applyValues(*e, r);
            e->hasValue  = true;
            return Ingest::kNewMeasurement;
        }

        if (sameValues(*e, r)) return Ingest::kDuplicate;
        return Ingest::kConflict;
    }

private:
    static void applyValues(Entry& e, const AtcReading& r) {
        e.tempCenti     = r.tempCenti;
        e.humidityCenti = r.humidityCenti;
        e.voltageMv     = r.voltageMv;
        e.battery       = r.battery;
        e.format        = (uint8_t)r.format;
    }

    static bool sameValues(const Entry& e, const AtcReading& r) {
        return e.tempCenti == r.tempCenti
            && e.humidityCenti == r.humidityCenti
            && e.voltageMv == r.voltageMv
            && e.battery == r.battery;
    }

    Entry* allocSlot(const uint8_t* preferredMac) {
        for (uint8_t i = 0; i < TH_BLE_MAX_DEVICES; i++) {
            if (!entries_[i].used) return &entries_[i];
        }
        // Полный реестр: вытесняем самую давнюю запись, кроме предпочтительной.
        int8_t victim = -1;
        for (uint8_t i = 0; i < TH_BLE_MAX_DEVICES; i++) {
            if (!entries_[i].used) continue;
            if (preferredMac && macEqual(entries_[i].mac, preferredMac)) continue;
            if (victim < 0 ||
                (int32_t)(entries_[i].lastSeenMs - entries_[victim].lastSeenMs) < 0) {
                victim = (int8_t)i;
            }
        }
        if (victim < 0) return nullptr;
        entries_[victim] = Entry();
        count_--;
        return &entries_[victim];
    }

    Entry    entries_[TH_BLE_MAX_DEVICES];
    uint8_t  count_ = 0;
};

} // namespace ble
} // namespace th

#endif // TH_BLE_REGISTRY_H
