/**
 * ble/ble_service.cpp — скан, разбор, реестр, имена и снимок.
 */
#include "ble/ble_service.h"

#if TH_BLE_USE

#include <Arduino.h>
#include <string.h>

#include "port/ble.h"
#include "port/sys.h"
#include "storage/storage.h"
#include "safety/safety.h"
#include "web/web.h"
#include "log.h"

namespace th {
namespace ble {

Service& service() {
    static Service instance;
    return instance;
}

void Service::begin(uint32_t nowMs) {
    registry_.reset();
    names_.reset();
    cycle_ = ScanCycle();
    cycle_.state = ScanState::kIdle;
    cycle_.nextStartMs = nowMs;

    started_ = true;
    beginMs_ = nowMs;
    initAtMs_ = nowMs;
    initRetryMs_ = 0;
    initAttempted_ = false;
    available_ = false;
    dropped_ = 0;
    lastPumpMs_ = 0;
    advSeen_ = 0;
    atcSeen_ = 0;
    lastDiagMs_ = nowMs;

    preferredBle_ = false;
    prefVersion_ = 0;
    memset(preferredMac_, 0, sizeof(preferredMac_));
    newSample_ = false;
    hasValue_ = false;
    value_ = 0.0f;
    lastPreferredNewMs_ = 0;

    activeBle_ = false;
    restoring_ = false;
    memset(activeMac_, 0, sizeof(activeMac_));

    heapPaused_ = false;
    namesDirty_ = false;
    namesDirtyMs_ = 0;
    namesSaveFailed_ = false;
    namesRetryMs_ = 0;
    savedBle_ = false;
    memset(savedMac_, 0, sizeof(savedMac_));
    savedApplied_ = false;

    ::port::LockGuard g;
    snap_ = Snapshot();
    snapValid_ = false;
    snapMs_ = 0;
}

void Service::setActiveView(bool bleActive, bool restoring, const uint8_t* mac) {
    activeBle_ = bleActive;
    restoring_ = restoring;
    if (mac) memcpy(activeMac_, mac, 6);
    else     memset(activeMac_, 0, 6);
}

void Service::loadNames() {
    BleNamesPayload p;
    memset(&p, 0, sizeof(p));
    names_.reset();
    savedBle_ = false;
    memset(savedMac_, 0, sizeof(savedMac_));
    savedApplied_ = false;

    if (!storage().read(REC_BLE_NAMES, &p, sizeof(p))) {
        // v1: 191 байт, только имена (выбора источника ещё не было).
        BleNamesPayloadV1 v1;
        memset(&v1, 0, sizeof(v1));
        if (!storage().read(REC_BLE_NAMES, &v1, sizeof(v1))) {
            LOG_I("BLE", "no saved names");
            return;
        }
        if (v1.structureVersion != 1u) {
            LOG_W("BLE", "names v1 version %u - ignored",
                  (unsigned)v1.structureVersion);
            return;
        }
        p.structureVersion = 1u;
        p.count = v1.count;
        memcpy(p.entries, v1.entries, sizeof(p.entries));
        p.pref = 0;
        LOG_I("BLE", "names migrated from v1");
    } else if (p.structureVersion != BLE_NAMES_VERSION) {
        LOG_W("BLE", "names record version %u, expected %u - ignored",
              (unsigned)p.structureVersion, (unsigned)BLE_NAMES_VERSION);
        return;
    }

    uint8_t count = p.count;
    if (count > TH_BLE_MAX_NAMES) {
        LOG_W("BLE", "names record count %u > %u - truncated",
              (unsigned)count, (unsigned)TH_BLE_MAX_NAMES);
        count = TH_BLE_MAX_NAMES;
    }

    uint8_t loaded = 0;
    for (uint8_t i = 0; i < count; i++) {
        const BleNameRecord& r = p.entries[i];
        if (r.len == 0 || r.len > TH_BLE_MAX_NAME_BYTES ||
            !validUtf8(r.name, r.len)) {
            LOG_W("BLE", "names record %u invalid - dropped", (unsigned)i);
            continue;
        }
        bool bad = false;
        for (uint8_t b = 0; b < r.len; b++) {
            const uint8_t c = (uint8_t)r.name[b];
            if (c < 0x20 || c == 0x7F || c == '"' || c == '\\') { bad = true; break; }
        }
        if (bad) {
            LOG_W("BLE", "names record %u has control characters - dropped",
                  (unsigned)i);
            continue;
        }
        if (names_.set(r.mac, r.name, r.len)) loaded++;
    }

    // Выбор источника из v2. Применяется не здесь, а из Thermostat при BOOT,
    // если DS18B20 нет: наличие DS18B20 имеет приоритет.
    if ((p.pref & BLE_NAMES_PREF_BLE) != 0) {
        const uint8_t idx = p.pref & BLE_NAMES_PREF_IDX_MASK;
        if (idx < count) {
            savedBle_ = true;
            memcpy(savedMac_, p.entries[idx].mac, 6);
            char macStr[18];
            formatMac(macStr, sizeof(macStr), savedMac_);
            LOG_I("BLE", "saved preferred source: BLE %s", macStr);
        } else {
            LOG_W("BLE", "saved BLE index %u >= count %u - ignored",
                  (unsigned)idx, (unsigned)count);
        }
    }
    LOG_I("BLE", "names loaded: %u", (unsigned)loaded);
}

void Service::applySavedPreference() {
    if (savedApplied_ || !savedBle_) return;
    savedApplied_ = true;
    if (preferredBle_) return;   // пользователь уже выбрал BLE в этой загрузке

    activateBle(savedMac_);
    char macStr[18];
    formatMac(macStr, sizeof(macStr), savedMac_);
    LOG_I("BLE", "no DS18B20: restored BLE source %s", macStr);
}

void Service::tryInit(uint32_t nowMs) {
    if (!started_ || initAttempted_) return;
    if ((int32_t)(nowMs - initAtMs_) < 0) return;
    if (initRetryMs_ && (int32_t)(nowMs - initRetryMs_) < 0) return;

    const uint32_t heap = ::port::sysFreeHeap();
    if (heap < (uint32_t)TH_BLE_HEAP_PAUSE) {
        // Инициализация BLE — самая дорогая операция по куче за всю работу.
        // Ждём, пока память вернётся, и пробуем снова, а не отключаем BLE
        // навсегда из-за одного неудачного момента.
        initRetryMs_ = nowMs + 60000UL;
        LOG_W("BLE", "init postponed: heap %u B below %u",
              (unsigned)heap, (unsigned)TH_BLE_HEAP_PAUSE);
        return;
    }

    initAttempted_ = true;
    available_ = ::port::bleBegin();
    if (!available_) {
        LOG_E("BLE", "BLE unavailable - temperature source stays DS18B20");
        return;
    }
    cycle_.state = ScanState::kIdle;
    cycle_.nextStartMs = nowMs;
}

void Service::handleAdv(const AtcReading& r, uint32_t nowMs) {
    const uint8_t* pref = preferredBle_ ? preferredMac_ : nullptr;
    const Ingest ing = registry_.ingest(r, nowMs, pref);

    if (ing == Ingest::kConflict) {
        static uint32_t lastLogMs = 0;
        if ((uint32_t)(nowMs - lastLogMs) >= 60000UL) {
            lastLogMs = nowMs;
            char mac[18];
            formatMac(mac, sizeof(mac), r.mac);
            LOG_W("BLE", "%s: same counter %u but different values - ignored",
                  mac, (unsigned)r.counter);
        }
    }

    if (!preferredBle_ || !macEqual(r.mac, preferredMac_)) return;
    if (ing != Ingest::kNewMeasurement && ing != Ingest::kNewDevice &&
        ing != Ingest::kDuplicate) return;

    const Entry* e = registry_.find(r.mac);
    if (!e) return;

    const float v = (float)e->tempCenti * 0.01f;
    const bool gap = hasValue_ &&
                     (uint32_t)(nowMs - lastPreferredNewMs_) > Registry::staleMs(*e);

    if (ing == Ingest::kNewMeasurement || ing == Ingest::kNewDevice) {
        // BLE без фильтрации: сырое измерение уходит регулятору как есть.
        // Median3/Kalman не нужны: пакет уже проверен на диапазон и конфликт
        // счётчика в реестре, а лаг цепочки заставлял регулятор отставать от
        // показаний датчика в интерфейсе.
        value_ = v;
        hasValue_ = true;
        lastPreferredNewMs_ = nowMs;
        newSample_ = true;
    } else if (!hasValue_ || gap) {
        // Повтор с тем же счётчиком после паузы: значение актуально,
        // обновляем его, чтобы не отдавать устаревшее.
        value_ = v;
        hasValue_ = true;
        lastPreferredNewMs_ = e->lastNewMs;
    }
}

bool Service::preferredLive(uint32_t nowMs) const {
    if (!preferredBle_) return false;
    const Entry* e = registry_.find(preferredMac_);
    return e && Registry::live(*e, nowMs);
}

bool Service::hasMacLocked(const uint8_t mac[6]) const {
    return registry_.find(mac) != nullptr || names_.contains(mac);
}

bool Service::hasMac(const uint8_t mac[6]) {
    ::port::LockGuard g;
    return hasMacLocked(mac);
}

bool Service::canName(const uint8_t mac[6]) {
    ::port::LockGuard g;
    return names_.contains(mac) || names_.count() < TH_BLE_MAX_NAMES;
}

void Service::activateBle(const uint8_t mac[6]) {
    preferredBle_ = true;
    prefVersion_++;
    memcpy(preferredMac_, mac, 6);
    newSample_ = false;
    hasValue_ = false;
    lastPreferredNewMs_ = 0;

    const Entry* e = registry_.find(mac);
    if (e && e->hasValue) {
        // Выбор уже живого датчика действует немедленно: регулятор не должен
        // получить ноль, пока не придёт следующее измерение.
        const float v = (float)e->tempCenti * 0.01f;
        value_ = v;
        hasValue_ = true;
        lastPreferredNewMs_ = e->lastNewMs;
        newSample_ = true;
    }
}

void Service::markNamesDirty() {
    namesDirty_ = true;
    namesDirtyMs_ = millis();
    namesSaveFailed_ = false;
}

void Service::selectDs18b20() {
    preferredBle_ = false;
    prefVersion_++;
    newSample_ = false;
    hasValue_ = false;
    lastPreferredNewMs_ = 0;
    savedBle_ = false;
    memset(savedMac_, 0, sizeof(savedMac_));
    markNamesDirty();
    LOG_I("BLE", "preferred source: DS18B20");
}

bool Service::selectBle(const uint8_t mac[6]) {
    if (!hasMac(mac)) return false;

    // Выбор хранится индексом в таблице имён: для безымянного датчика создаём
    // запись с тем же именем по умолчанию, которое UI и так показывает. Иначе
    // после перезагрузки MAC негде взять и авто-восстановление не сработает.
    if (names_.indexOf(mac) < 0) {
        char def[TH_BLE_MAX_NAME_BYTES];
        NameTable::defaultName(mac, def, sizeof(def));
        const uint8_t n = (uint8_t)strlen(def);
        if (!names_.set(mac, def, n)) {
            // [AUD-020] Таблица имён полна — выбор НЕ сохранится: writeNames()
            // пишет MAC выбранного источника только если тот есть в таблице,
            // то есть после перезагрузки источник вернулся бы к DS18B20.
            // Раньше выбор принимался, а проблема оставалась только в журнале;
            // теперь отказ честный, и UI покажет ошибку.
            LOG_W("BLE", "names table is full: BLE source cannot be saved");
            return false;
        }
    }

    activateBle(mac);
    savedBle_ = true;
    memcpy(savedMac_, mac, 6);
    markNamesDirty();

    char macStr[18];
    formatMac(macStr, sizeof(macStr), mac);
    LOG_I("BLE", "preferred source: BLE %s", macStr);
    return true;
}

RenameResult Service::rename(const uint8_t mac[6], const char* name,
                                      uint8_t len) {
    ::port::LockGuard g;
    if (!hasMacLocked(mac)) return RenameResult::kNotFound;

    const NameEntry* cur = names_.find(mac);
    if (cur && cur->len == len && memcmp(cur->name, name, len) == 0) {
        return RenameResult::kOk;   // реального изменения нет — без записи Flash
    }
    if (!names_.set(mac, name, len)) return RenameResult::kFull;

    markNamesDirty();
    LOG_I("BLE", "name saved for %02X:%02X:%02X:%02X:%02X:%02X",
          mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return RenameResult::kOk;
}

bool Service::writeNames() {
    BleNamesPayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = BLE_NAMES_VERSION;
    p.count = names_.count();
    for (uint8_t i = 0; i < p.count; i++) {
        const NameEntry* e = names_.at(i);
        if (!e) continue;
        memcpy(p.entries[i].mac, e->mac, 6);
        p.entries[i].len = e->len;
        memcpy(p.entries[i].name, e->name, e->len);
    }
    // Выбор источника. Индекс всегда валиден: для безымянного датчика
    // selectBle() заранее создал запись с именем по умолчанию.
    if (preferredBle_) {
        const int8_t idx = names_.indexOf(preferredMac_);
        if (idx >= 0) p.pref = BLE_NAMES_PREF_BLE | (uint8_t)idx;
    }
    return storage().write(REC_BLE_NAMES, &p, sizeof(p));
}

void Service::saveNamesIfDue(uint32_t nowMs) {
    if (!namesDirty_) return;
    if (namesSaveFailed_) {
        if ((int32_t)(nowMs - namesRetryMs_) < 0) return;
    } else if ((uint32_t)(nowMs - namesDirtyMs_) < (uint32_t)TH_BLE_NAMES_SAVE_DELAY_MS) {
        return;
    }

    if (writeNames()) {
        namesDirty_ = false;
        namesSaveFailed_ = false;
        LOG_I("BLE", "names written to NVS");
    } else {
        namesSaveFailed_ = true;
        namesRetryMs_ = nowMs + (uint32_t)TH_BLE_NAMES_SAVE_RETRY_MS;
        LOG_W("BLE", "names write failed - retry in %u s",
              (unsigned)(TH_BLE_NAMES_SAVE_RETRY_MS / 1000UL));
    }
}

bool Service::paused(uint32_t nowMs) {
    if (web::wifiScanInProgress()) return true;
    if (safety::otaLocked()) return true;

    const uint32_t heap = ::port::sysFreeHeap();
    if (!heapPaused_ && heap < (uint32_t)TH_BLE_HEAP_PAUSE) {
        heapPaused_ = true;
        LOG_W("BLE", "scan paused: heap %u B below %u",
              (unsigned)heap, (unsigned)TH_BLE_HEAP_PAUSE);
    } else if (heapPaused_ &&
               heap >= (uint32_t)TH_BLE_HEAP_PAUSE + (uint32_t)TH_BLE_HEAP_RESUME_MARGIN) {
        heapPaused_ = false;
        LOG_I("BLE", "scan resumed: heap %u B", (unsigned)heap);
    }
    (void)nowMs;
    return heapPaused_;
}

void Service::pump(uint32_t nowMs) {
    if (!started_) return;

    tryInit(nowMs);
    if (!available_) return;

    ::port::LockGuard g;

    uint8_t drained = 0;
    ::port::BleAdv adv;
    while (drained < TH_BLE_DRAIN_PER_PASS && ::port::blePopAdv(adv)) {
        drained++;
        advSeen_++;
        AtcReading r;
        const ParseStatus st = parseAtc(adv.data, adv.len, adv.mac, r);
        if (st == ParseStatus::kOk) {
            atcSeen_++;
            r.rssi = adv.rssi;
            r.addrType = adv.addrType;
            handleAdv(r, nowMs);
        }
    }

    dropped_ = ::port::bleDropped();
    lastPumpMs_ = nowMs;
}

void Service::tick(uint32_t nowMs) {
    if (!started_) return;

    tryInit(nowMs);

    if (available_) {
        const bool isPaused = paused(nowMs);
        const ScanAction act = step(cycle_, nowMs, isPaused, ::port::bleSessionDone());
        if (act == ScanAction::kStart) {
            const bool ok = ::port::bleStartScan((uint32_t)TH_BLE_SCAN_SESSION_MS);
            notifyStartResult(cycle_, nowMs, ok);
            LOG_D("BLE", "scan session start %s", ok ? "ok" : "failed");
        } else if (act == ScanAction::kStop) {
            ::port::bleStopScan();
            LOG_D("BLE", "scan session stopped");
        }

        if ((uint32_t)(nowMs - lastDiagMs_) >= 60000UL) {
            lastDiagMs_ = nowMs;
            LOG_I("BLE", "adv=%u atc=%u devices=%u dropped=%u heap=%u",
                  (unsigned)advSeen_, (unsigned)atcSeen_,
                  (unsigned)registry_.count(), (unsigned)dropped_,
                  (unsigned)::port::sysFreeHeap());
        }
    }

    saveNamesIfDue(nowMs);
    publish(nowMs, false);
}

void Service::publish(uint32_t nowMs, bool force) {
    ::port::LockGuard g;
    if (!force && snapValid_ && (uint32_t)(nowMs - snapMs_) < 1000UL) return;

    Snapshot s;
    s.available = available_;
    s.dropped = dropped_;
    s.count = registry_.count();

    for (uint8_t i = 0; i < s.count && i < TH_BLE_MAX_DEVICES; i++) {
        const Entry* e = registry_.at(i);
        if (!e) continue;
        DeviceView& v = s.devices[i];
        memset(&v, 0, sizeof(v));
        memcpy(v.mac, e->mac, 6);
        v.format = e->format;
        v.rssi = e->rssi;
        bool custom = false;
        names_.nameOf(e->mac, v.name, sizeof(v.name), &custom);
        v.named = custom;
        v.hasValue = e->hasValue;
        v.tempCenti = e->tempCenti;
        v.humidityCenti = e->humidityCenti;
        v.voltageMv = e->voltageMv;
        v.battery = e->battery;
        v.pref = preferredBle_ && macEqual(e->mac, preferredMac_);
        v.act = activeBle_ && macEqual(e->mac, activeMac_);

        if (!e->hasValue) {
            v.state = DeviceState::kNew;
            v.ageS = (uint32_t)(nowMs - e->lastSeenMs) / 1000UL;
        } else {
            const bool live = Registry::live(*e, nowMs);
            if (v.pref && restoring_) v.state = DeviceState::kRestoring;
            else                     v.state = live ? DeviceState::kLive : DeviceState::kStale;
            v.ageS = (uint32_t)(nowMs - e->lastNewMs) / 1000UL;
        }
    }

    snap_ = s;
    snapValid_ = true;
    snapMs_ = nowMs;
}

uint8_t Service::deviceCount() const {
    ::port::LockGuard g;
    return snapValid_ ? snap_.count : 0;
}

void Service::preferredMacCopy(uint8_t out[6]) const {
    ::port::LockGuard g;
    if (out) memcpy(out, preferredMac_, 6);
}

void Service::snapshot(Snapshot& out) const {
    ::port::LockGuard g;
    if (snapValid_) {
        out = snap_;
        return;
    }
    // Снимок ещё не публиковался (первые секунды после загрузки): отдаём
    // пустой список, а не данные в обход блокировки.
    out = Snapshot();
    out.available = available_;
}

} // namespace ble
} // namespace th

#endif // TH_BLE_USE
