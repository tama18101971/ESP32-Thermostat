/**
 * ble/ble_scan_cycle.h — автомат сессий пассивного BLE-скана.
 *
 * ЧИСТЫЙ заголовок: время и результаты старта передаются аргументами, поэтому
 * поведение «не блокировать петлю, уходить в backoff, останавливаться на паузе»
 * проверяется нативным тестом, а драйвер только исполняет действия.
 *
 * Состояния: IDLE -> RUNNING -> IDLE; неудачный старт и зависшая сессия ->
 * BACKOFF; пауза (Wi-Fi-скан, OTA, куча) -> PAUSED. Старт только из IDLE.
 */
#ifndef TH_BLE_SCAN_CYCLE_H
#define TH_BLE_SCAN_CYCLE_H

#include <stdint.h>
#include "config.h"

namespace th {
namespace ble {

enum class ScanState : uint8_t {
    kIdle = 0,
    kRunning,
    kBackoff,
    kPaused
};

enum class ScanAction : uint8_t {
    kNone = 0,
    kStart,
    kStop
};

struct ScanCycle {
    ScanState state = ScanState::kIdle;
    uint32_t  nextStartMs = 0;
    uint32_t  sessionStartMs = 0;
    bool      awaitingStart = false;
};

/**
 * Шаг автомата.
 *
 * @param st           состояние (обновляется)
 * @param nowMs        текущее время
 * @param paused       пауза по внешним причинам (Wi-Fi-скан, OTA, куча)
 * @param sessionDone  драйвер сообщил о штатном завершении сессии
 * @return действие для драйвера
 */
inline ScanAction step(ScanCycle& st, uint32_t nowMs, bool paused, bool sessionDone) {
    if (paused) {
        if (st.state == ScanState::kPaused) return ScanAction::kNone;
        const bool wasRunning = (st.state == ScanState::kRunning);
        st.state = ScanState::kPaused;
        st.awaitingStart = false;
        return wasRunning ? ScanAction::kStop : ScanAction::kNone;
    }

    switch (st.state) {
        case ScanState::kPaused:
            st.state = ScanState::kIdle;
            st.nextStartMs = nowMs;
            return ScanAction::kNone;

        case ScanState::kBackoff:
            if ((int32_t)(nowMs - st.nextStartMs) >= 0) {
                st.state = ScanState::kIdle;
                st.nextStartMs = nowMs;
            }
            return ScanAction::kNone;

        case ScanState::kIdle:
            if ((int32_t)(nowMs - st.nextStartMs) >= 0) {
                st.state = ScanState::kRunning;
                st.sessionStartMs = nowMs;
                st.awaitingStart = true;
                return ScanAction::kStart;
            }
            return ScanAction::kNone;

        case ScanState::kRunning:
            if (sessionDone) {
                st.state = ScanState::kIdle;
                // Следующая сессия отсчитывается от начала текущей: период
                // задаёт скважность, а не длительность сессии.
                st.nextStartMs = st.sessionStartMs + (uint32_t)TH_BLE_SCAN_PERIOD_MS;
                st.awaitingStart = false;
                return ScanAction::kNone;
            }
            if ((uint32_t)(nowMs - st.sessionStartMs) >
                (uint32_t)TH_BLE_SCAN_SESSION_MS + (uint32_t)TH_BLE_SCAN_WATCHDOG_MS) {
                st.state = ScanState::kBackoff;
                st.nextStartMs = nowMs + (uint32_t)TH_BLE_START_BACKOFF_MS;
                st.awaitingStart = false;
                return ScanAction::kStop;
            }
            return ScanAction::kNone;
    }
    return ScanAction::kNone;
}

/** Результат попытки старта: false -> backoff, true -> сессия идёт. */
inline void notifyStartResult(ScanCycle& st, uint32_t nowMs, bool ok) {
    if (!st.awaitingStart) return;
    st.awaitingStart = false;
    if (ok) return;
    st.state = ScanState::kBackoff;
    st.nextStartMs = nowMs + (uint32_t)TH_BLE_START_BACKOFF_MS;
}

} // namespace ble
} // namespace th

#endif // TH_BLE_SCAN_CYCLE_H
