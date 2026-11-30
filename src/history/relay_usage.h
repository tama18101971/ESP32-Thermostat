#ifndef TH_RELAY_USAGE_H
#define TH_RELAY_USAGE_H

#include <stdint.h>

namespace th {

struct RelayUsageMinutes {
    uint16_t on;
    uint16_t off;
};

// Tracks the relay command from initialization, on the monotonic clock.
// The open minute contributes before the first full day. Afterwards the
// last 1440 closed minutes give an exact day ending at a minute boundary.
class RelayUsage {
public:
    void begin(uint32_t nowMs) {
        lastMs_ = nowMs;
        head_ = count_ = closedOnSec_ = minuteMs_ = minuteOnMs_ = carryOnMs_ = 0;
        on_ = false;
    }

    void setRelay(bool on, uint32_t nowMs) {
        advance(nowMs);
        on_ = on;
    }

    void advance(uint32_t nowMs) {
        uint32_t elapsed = nowMs - lastMs_;
        lastMs_ = nowMs;
        // Whole minutes at the beginning of a constant-state interval can
        // be skipped when a full day still remains to overwrite the ring.
        if (elapsed > kDayMs) {
            elapsed -= (elapsed - kDayMs) / kMinuteMs * kMinuteMs;
        }
        while (elapsed > 0) {
            const uint32_t room = kMinuteMs - minuteMs_;
            const uint32_t step = elapsed < room ? elapsed : room;
            minuteMs_ += step;
            if (on_) minuteOnMs_ += step;
            elapsed -= step;
            if (minuteMs_ == kMinuteMs) closeMinute();
        }
    }

    RelayUsageMinutes minutes() const {
        const bool full = count_ == kDayMinutes;
        const uint32_t coveredMs = count_ * kMinuteMs + (full ? 0 : minuteMs_);
        const uint32_t onMs = closedOnSec_ * 1000u +
            (full ? 0 : minuteOnMs_ + carryOnMs_);
        const uint32_t offMs = coveredMs - onMs;
        // Round each duration independently. Opposite half-minute ties
        // keep the sum at exactly 1440 minutes for a full day.
        const uint16_t on = (onMs + kMinuteMs / 2 - 1) / kMinuteMs;
        const uint16_t off = (offMs + kMinuteMs / 2) / kMinuteMs;
        return {on, off};
    }

private:
    static constexpr uint32_t kMinuteMs = 60000;
    static constexpr uint16_t kDayMinutes = 24 * 60;
    static constexpr uint32_t kDayMs = kDayMinutes * kMinuteMs;

    void closeMinute() {
        if (count_ == kDayMinutes) closedOnSec_ -= minutes_[head_];
        else ++count_;
        // Carry fractional seconds so rounding cannot drift over many minutes.
        const uint32_t onMs = minuteOnMs_ + carryOnMs_;
        minutes_[head_] = static_cast<uint8_t>(onMs / 1000);
        carryOnMs_ = onMs % 1000;
        closedOnSec_ += minutes_[head_];
        if (++head_ == kDayMinutes) head_ = 0;
        minuteMs_ = minuteOnMs_ = 0;
    }

    uint8_t minutes_[kDayMinutes];
    uint32_t lastMs_ = 0;
    uint32_t closedOnSec_ = 0;
    uint16_t head_ = 0;
    uint16_t count_ = 0;
    uint16_t minuteMs_ = 0;
    uint16_t minuteOnMs_ = 0;
    uint16_t carryOnMs_ = 0;
    bool on_ = false;
};

} // namespace th

#endif
