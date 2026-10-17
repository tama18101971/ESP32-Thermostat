/**
 * temperature/temp_source.h — выбор активного источника температуры.
 *
 * ЧИСТЫЙ заголовок: вход/выход — числа и флаги, время передаётся аргументом.
 * Проверяется нативным тестом (test/test_temp_source).
 *
 * Термины (план §4):
 *   * предпочтительный источник — выбор пользователя (DS18B20 или MAC BLE);
 *   * активный — тот, чьё значение сейчас идёт регулятору;
 *   * NONE — ни один источник не даёт значения (работает SENSOR_BACKUP/SAFE).
 *
 * Возврат на BLE после потери — не по одному пакету: TH_BLE_RESTORE_SAMPLES
 * новых измерений и не меньше TH_BLE_RESTORE_MIN_MS. Пока восстановление не
 * завершено, регулятор ведёт DS18B20 (или NONE, если его нет).
 */
#ifndef TH_TEMP_SOURCE_H
#define TH_TEMP_SOURCE_H

#include <stdint.h>
#include "config.h"

namespace th {
namespace src {

enum class Kind : uint8_t {
    kNone    = 0,
    kDs18b20 = 1,
    kBle     = 2
};

enum class Reason : uint8_t {
    kNone             = 0,   ///< источник ещё не выбран
    kDs18Preferred    = 1,
    kBleLive          = 2,
    kBleFallback      = 3,
    kBleRestoring     = 4,
    kNoSource         = 5
};

inline const char* reasonName(Reason r) {
    switch (r) {
        case Reason::kDs18Preferred: return "ds18b20_preferred";
        case Reason::kBleLive:       return "ble_live";
        case Reason::kBleFallback:   return "ble_fallback";
        case Reason::kBleRestoring:  return "ble_restoring";
        case Reason::kNoSource:      return "no_source";
        default:                     return "none";
    }
}

inline const char* kindName(Kind k) {
    switch (k) {
        case Kind::kDs18b20: return "ds18b20";
        case Kind::kBle:     return "ble";
        default:             return "none";
    }
}

struct Input {
    bool     ds18Valid = false;
    bool     bleLive = false;
    bool     bleNewSample = false;
    uint32_t nowMs = 0;
};

struct State {
    bool     blePreferred = false;
    Kind     active = Kind::kNone;
    Reason   reason = Reason::kNone;
    bool     restoring = false;
    uint8_t  restoreSamples = 0;
    uint32_t restoreFirstMs = 0;
    bool     bleWasLive = false;
    bool     prefChanged = false;   ///< выбор изменён с прошлого шага
    bool     prefChangedLive = false; ///< датчик был жив в момент выбора
};

struct Output {
    Kind     active = Kind::kNone;
    Reason   reason = Reason::kNone;
    bool     switched = false;
    bool     restoring = false;
    uint8_t  restoreSamples = 0;
};

/**
 * Сменить предпочтение.
 *
 * @param bleLiveNow жив ли выбранный BLE в момент выбора. Только тогда выбор
 *        действует немедленно (сценарий 6); если датчик появится позже, он
 *        обязан пройти восстановление.
 */
inline void setPreferred(State& st, bool ble, bool bleLiveNow = false) {
    if (st.blePreferred != ble) {
        st.blePreferred = ble;
        st.prefChanged = true;
        st.prefChangedLive = bleLiveNow;
        // Восстановление относится к конкретному выбору: смена выбора его
        // отменяет, иначе возврат на BLE ждал бы сэмплов, начатых до неё.
        st.restoring = false;
        st.restoreSamples = 0;
    }
}

inline Output step(State& st, const Input& in) {
    const Kind before = st.active;
    Output out;

    if (!st.blePreferred) {
        st.restoring = false;
        st.restoreSamples = 0;
        st.active = in.ds18Valid ? Kind::kDs18b20 : Kind::kNone;
        st.reason = in.ds18Valid ? Reason::kDs18Preferred : Reason::kNoSource;
        st.bleWasLive = in.bleLive;
        st.prefChanged = false;
        st.prefChangedLive = false;
        out.active = st.active;
        out.reason = st.reason;
        out.switched = (before != st.active);
        return out;
    }

    // Предпочтителен BLE.
    if (!in.bleLive) {
        // Потеря BLE: восстановление сброшено. Работаем на DS18B20, пока он
        // есть; если нет — NONE и штатный debounce уведёт в BACKUP/SAFE.
        st.restoring = false;
        st.restoreSamples = 0;
        st.bleWasLive = false;
        st.active = in.ds18Valid ? Kind::kDs18b20 : Kind::kNone;
        st.reason = in.ds18Valid ? Reason::kBleFallback : Reason::kNoSource;
        st.prefChanged = false;
        st.prefChangedLive = false;
        out.active = st.active;
        out.reason = st.reason;
        out.switched = (before != st.active);
        return out;
    }

    // BLE жив.
    if (st.prefChanged) {
        const bool immediate = st.prefChangedLive && st.active != Kind::kBle;
        st.prefChanged = false;
        st.prefChangedLive = false;
        if (immediate) {
            // Сценарий 6: выбор датчика, который уже живой, действует немедленно.
            st.active = Kind::kBle;
            st.reason = Reason::kBleLive;
            st.restoring = false;
            st.restoreSamples = 0;
            st.bleWasLive = true;
            out.active = st.active;
            out.reason = st.reason;
            out.switched = true;
            return out;
        }
    }

    if (st.active == Kind::kBle) {
        // Уже ведём по BLE (в том числе когда DS18B20 пропал, а BLE непрерывен).
        st.restoring = false;
        st.reason = Reason::kBleLive;
        st.bleWasLive = true;
        out.active = st.active;
        out.reason = st.reason;
        out.switched = false;
        return out;
    }

    // Активен не BLE: либо только что вернулся, либо идёт восстановление.
    if (!st.restoring) {
        st.restoring = true;
        st.restoreSamples = 0;
        st.restoreFirstMs = in.nowMs;
    }

    if (in.bleNewSample && st.restoreSamples < 0xFF) st.restoreSamples++;

    const bool enoughSamples = st.restoreSamples >= (uint8_t)TH_BLE_RESTORE_SAMPLES;
    const bool enoughTime = (uint32_t)(in.nowMs - st.restoreFirstMs) >=
                            (uint32_t)TH_BLE_RESTORE_MIN_MS;

    if (enoughSamples && enoughTime) {
        st.active = Kind::kBle;
        st.reason = Reason::kBleLive;
        st.restoring = false;
        st.restoreSamples = 0;
        st.bleWasLive = true;
        out.active = st.active;
        out.reason = st.reason;
        out.switched = true;
        return out;
    }

    st.active = in.ds18Valid ? Kind::kDs18b20 : Kind::kNone;
    st.reason = Reason::kBleRestoring;
    st.bleWasLive = true;
    out.active = st.active;
    out.reason = st.reason;
    out.restoring = true;
    out.restoreSamples = st.restoreSamples;
    out.switched = (before != st.active);
    return out;
}

} // namespace src
} // namespace th

#endif // TH_TEMP_SOURCE_H
