#pragma once

#include <stdint.h>

namespace th::ota {

enum class BootState { Normal, Pending, Unreadable };
enum class Readiness { Waiting, Ready, Critical, LowHeap };
enum class Action { None, Confirm, Rollback };
enum class Phase { Normal, Pending, Confirmed, Diagnostic };

inline uint32_t loopDuration(uint32_t now, uint32_t passStart, uint32_t previousGap) {
    const uint32_t elapsed = now - passStart;
    return elapsed > previousGap ? elapsed : previousGap;
}

struct TrialHealth {
    bool coreReady;
    bool httpReady;
    bool writeFailed;
    uint32_t largestBlock;
    uint32_t loopMs;

    Readiness readiness(uint32_t heap, uint32_t warning) const {
        if (!coreReady || !httpReady || writeFailed || largestBlock < 8192 ||
            heap < 8192 || loopMs > 2000) return Readiness::Waiting;
        return heap < warning ? Readiness::LowHeap : Readiness::Ready;
    }
};

class Trial {
public:
    void begin(BootState boot, uint32_t started) {
        phase_ = boot == BootState::Pending ? Phase::Pending :
                 boot == BootState::Normal ? Phase::Normal : Phase::Diagnostic;
        started_ = started;
        stable_ = false;
        paused_ = false;
    }

    Action update(uint32_t now, Readiness readiness) {
        if (phase_ != Phase::Pending) return Action::None;
        if (readiness == Readiness::Critical || now - started_ >= 180000u) {
            return Action::Rollback;
        }
        // A cold UI load can briefly consume the warning reserve. Never count
        // this time as healthy or let a pause extend the absolute deadline.
        if (paused_) {
            const uint32_t elapsed = now - pausedSince_;
            if (elapsed >= 2000u) stable_ = false;
            else if (readiness == Readiness::LowHeap) return Action::None;
            else stableSince_ += elapsed;
            paused_ = false;
        }
        if (stable_ && readiness == Readiness::LowHeap) {
            pausedSince_ = now;
            paused_ = true;
            return Action::None;
        }
        if (readiness != Readiness::Ready) {
            stable_ = false;
            return Action::None;
        }
        if (!stable_) {
            stable_ = true;
            stableSince_ = now;
        }
        return now - stableSince_ >= 60000u ? Action::Confirm : Action::None;
    }

    bool canUpdate() const { return phase_ == Phase::Normal || phase_ == Phase::Confirmed; }
    void confirmed() { phase_ = Phase::Confirmed; }
    void diagnostic() { phase_ = Phase::Diagnostic; }
    Phase phase() const { return phase_; }

private:
    Phase phase_ = Phase::Normal;
    uint32_t started_ = 0;
    uint32_t stableSince_ = 0;
    uint32_t pausedSince_ = 0;
    bool paused_ = false;
    bool stable_ = false;
};

} // namespace th::ota
