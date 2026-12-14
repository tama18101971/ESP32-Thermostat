#ifndef TH_THERMOSTAT_FREEZE_GUARD_H
#define TH_THERMOSTAT_FREEZE_GUARD_H

#include <stdint.h>
#include "config.h"

namespace th {
namespace fz {

constexpr uint8_t sampleLimit = 32;
constexpr uint8_t minSamples = 8;
constexpr int32_t missing = INT32_MIN;
constexpr uint32_t pulseMs = TH_FREEZE_HEAT_PULSE_S * 1000UL;
constexpr uint32_t pauseMs = TH_FREEZE_PAUSE_S * 1000UL;

inline void countEvent(uint32_t& count) {
    if (count < UINT32_MAX) ++count;
}

class Offset {
public:
    void add(int16_t deltaCentiC) {
        buf_[idx_] = deltaCentiC;
        idx_ = (idx_ + 1) % sampleLimit;
        if (count_ < sampleLimit) ++count_;
    }

    uint8_t count() const { return count_; }
    bool valid() const { return count_ >= minSamples; }
    int32_t median() const {
        int16_t sorted[sampleLimit];
        sort(sorted);
        return count_ ? sorted[(count_ - 1) / 2] : 0;
    }

    void summarize(int32_t& median, int32_t& spread) const {
        if (!valid()) {
            median = spread = missing;
            return;
        }
        int16_t sorted[sampleLimit];
        sort(sorted);
        median = sorted[(count_ - 1) / 2];
        spread = sorted[count_ - 2] - sorted[1];
    }

    void reset() { count_ = idx_ = 0; }

private:
    void sort(int16_t* sorted) const {
        for (uint8_t i = 0; i < count_; ++i) {
            uint8_t j = i;
            while (j > 0 && sorted[j - 1] > buf_[i]) {
                sorted[j] = sorted[j - 1];
                --j;
            }
            sorted[j] = buf_[i];
        }
    }

    int16_t buf_[sampleLimit] = {};
    uint8_t count_ = 0;
    uint8_t idx_ = 0;
};

inline bool triggered(int32_t die, int32_t k, int32_t trigger) {
    return die - k < trigger;
}
inline bool released(int32_t die, int32_t k, int32_t trigger, int32_t margin) {
    return die - k >= trigger + margin;
}
inline bool validOffset(int32_t k) {
    return k >= 0 && k <= TH_FREEZE_K_MAX_CENTI_C;
}

enum class Source : uint8_t { None, Ds18b20, Ble };
inline Source referenceSource(uint8_t dsMask, bool bleLive) {
    if (dsMask) return Source::Ds18b20;
    return bleLive ? Source::Ble : Source::None;
}
// Для обучения проверяем согласие даже при остановленном детекторе DS в режиме BLE.
inline bool consistentReference(uint8_t mask, float a, float b, bool live, float ble) {
    const auto agree = [](float x, float y) {
        return x - y <= TH_SENSOR_MAX_DIVERGENCE_C && y - x <= TH_SENSOR_MAX_DIVERGENCE_C;
    };
    return (mask != 3 || agree(a, b)) &&
           (!live || ((!(mask & 1) || agree(a, ble)) && (!(mask & 2) || agree(b, ble))));
}

struct Reference {
    Source source = Source::None;
    uint8_t dsMask = 0;
    uint8_t address[16] = {};
    bool operator==(const Reference& other) const {
        if (source != other.source || dsMask != other.dsMask) return false;
        for (uint8_t i = 0; i < sizeof(address); ++i) {
            if (address[i] != other.address[i]) return false;
        }
        return true;
    }
};

struct Pair {
    uint32_t seq = 0;
    uint32_t uptimeSeconds = 0;
    int32_t chip = missing;
    int32_t reference = missing;
};

struct Calibration {
    Reference reference;
    Offset window;
    Pair lastPair;
    uint32_t windowId = 0;
    uint32_t accepted = 0;
    uint32_t rejected = 0;
    int32_t candidate = missing;
    int32_t spread = missing;
    int32_t active = missing;
    int32_t saved = missing;
    bool learned = false;
    enum class Save : uint8_t { Idle, Ok, Error };
    Save lastSave = Save::Idle;
    uint32_t saveErrors = 0;

    void load(int32_t k, bool quantized = false) {
        active = saved = validOffset(k) ? k : missing;
        learned = false;
        quantizedSaved_ = quantized && saved != missing;
    }

    void select(const Reference& ref) {
        if (reference == ref) return;
        reference = ref;
        window.reset();
        lastPair = {};
        candidate = spread = missing;
        countEvent(windowId);
    }

    void observe(uint32_t nowMs, uint32_t uptime, int32_t chip, int32_t room) {
        if (uptime < TH_FREEZE_WARMUP_S || reference.source == Source::None ||
            (lastPair.seq && nowMs - lastPairMs_ < TH_FREEZE_PAIR_INTERVAL_MS)) return;
        if (chip == missing || room == missing || !validOffset(chip - room)) {
            countEvent(rejected);
            return;
        }
        window.add(static_cast<int16_t>(chip - room));
        lastPairMs_ = nowMs;
        countEvent(accepted);
        lastPair = {accepted, uptime, chip, room};
        window.summarize(candidate, spread);
        if (candidate != missing && spread <= TH_FREEZE_K_SPREAD_CENTI_C) {
            active = candidate;
            learned = true;
        }
    }

    int32_t usableOffset(uint32_t uptime) const {
        return uptime >= TH_FREEZE_WARMUP_S ? active : missing;
    }
    int32_t estimate(int32_t chip, uint32_t uptime) const {
        const int32_t k = usableOffset(uptime);
        if (chip == missing || k == missing) return missing;
        // The old C3 driver could truncate up to 1 °C. Avoid delaying FREEZE
        // with that saved offset until a reference qualifies a new one.
        constexpr int32_t legacyMarginCentiC = 100;
        return chip - k - (quantizedSaved_ && !learned ? legacyMarginCentiC : 0);
    }
    bool pending() const {
        if (!learned) return false;
        return quantizedSaved_ || saved == missing || active - saved >= TH_FREEZE_SAVE_DELTA_CENTI_C ||
               saved - active >= TH_FREEZE_SAVE_DELTA_CENTI_C;
    }
    bool shouldSave(uint32_t uptime) const {
        return pending() &&
               (lastSave != Save::Error || uptime - lastAttemptS_ >= TH_FREEZE_SAVE_RETRY_S) &&
               (!written_ || uptime - lastWriteS_ >= TH_FREEZE_SAVE_INTERVAL_S);
    }
    void saveResult(uint32_t uptime, bool ok) {
        lastAttemptS_ = uptime;
        lastSave = ok ? Save::Ok : Save::Error;
        if (ok) {
            saved = active;
            quantizedSaved_ = false;
            written_ = true;
            lastWriteS_ = uptime;
        } else {
            countEvent(saveErrors);
        }
    }

private:
    uint32_t lastPairMs_ = 0;
    uint32_t lastAttemptS_ = 0;
    uint32_t lastWriteS_ = 0;
    bool written_ = false;
    bool quantizedSaved_ = false;
};

enum class Action : uint8_t { None, Enter, Heat, Warm, Invalid, Safe, Backup };

// Управление запросами FREEZE. Время импульса идёт от подтверждения ON.
class Control {
public:
    void resetCold() { coldTicks = 0; }

    void interlock(uint32_t now, bool blocked, bool active) {
        if (blocked) {
            resetCold();
            if (active || pauseRemaining(now)) held_ = true;
        } else if (held_) {
            held_ = false;
            pause(now);
        }
        if (paused_ && !pauseRemaining(now)) paused_ = false;
    }

    Action sample(uint32_t now, bool active, bool relay, bool blocked,
                  int32_t estimatedRoom) {
        if (active) {
            if (estimatedRoom == missing) return Action::Invalid;
            if (estimatedRoom >= TH_FREEZE_TRIGGER_CENTI_C + TH_FREEZE_EXIT_MARGIN_CENTI_C) {
                return Action::Warm;
            }
            return !blocked && !relay && !heating && !pauseRemaining(now) ?
                       Action::Heat : Action::None;
        }
        if (blocked || estimatedRoom == missing || estimatedRoom >= TH_FREEZE_TRIGGER_CENTI_C) {
            resetCold();
            return Action::None;
        }
        if (coldTicks < TH_FREEZE_ENTRY_TICKS) ++coldTicks;
        return coldTicks == TH_FREEZE_ENTRY_TICKS && !relay && !pauseRemaining(now) ?
                   Action::Enter : Action::None;
    }

    Action transition(uint32_t now, bool active, bool relay, bool blocked,
                      int32_t estimate, bool history) {
        const auto request = sample(now, active, relay, blocked, estimate);
        if (request != Action::Warm && request != Action::Invalid) return request;
        pause(now);
        resetCold();
        return history ? Action::Backup : Action::Safe;
    }

    void relayOn(uint32_t now) {
        heating = true;
        startMs_ = now;
        countEvent(starts);
    }
    void relayOff(uint32_t now, bool backup = false) {
        if (!heating) {
            if (backup) pause(now);
            return;
        }
        const uint32_t elapsed = now - startMs_;
        if (elapsed < pulseMs) countEvent(aborts);
        const uint64_t total = uint64_t{onSeconds} * 1000 + onFractionMs_ + elapsed;
        onSeconds = total / 1000 > UINT32_MAX ? UINT32_MAX : total / 1000;
        onFractionMs_ = total % 1000;
        heating = false;
        pause(now);
    }
    void pause(uint32_t now) {
        paused_ = true;
        offMs_ = now;
    }
    uint32_t pauseRemaining(uint32_t now) const {
        if (!paused_) return 0;
        // Метка начала прохода может предшествовать команде разблокировки.
        const uint32_t elapsed = now - offMs_;
        if (elapsed > INT32_MAX) return pauseMs;
        return elapsed < pauseMs ? pauseMs - elapsed : 0;
    }
    uint32_t heatRemaining(uint32_t now) const {
        return heating && now - startMs_ < pulseMs ? pulseMs - (now - startMs_) : 0;
    }
    uint32_t heatingSeconds(uint32_t now) const {
        const uint32_t pending = heating ? (now - startMs_ + onFractionMs_) / 1000 : 0;
        return pending <= UINT32_MAX - onSeconds ? onSeconds + pending : UINT32_MAX;
    }

    uint8_t coldTicks = 0;
    bool heating = false;
    uint32_t starts = 0;
    uint32_t aborts = 0;
    uint32_t onSeconds = 0;

private:
    bool held_ = false;
    bool paused_ = false;
    uint32_t startMs_ = 0;
    uint32_t offMs_ = 0;
    uint16_t onFractionMs_ = 0;
};

} // namespace fz
} // namespace th

#endif
