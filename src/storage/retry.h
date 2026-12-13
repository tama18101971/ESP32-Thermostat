#ifndef TH_STORAGE_RETRY_H
#define TH_STORAGE_RETRY_H

#include <stdint.h>

namespace th {

class FlashRetry {
public:
    uint32_t remaining(uint32_t now) const {
        const uint32_t elapsed = now - lastFailure_;
        return elapsed < delay_ ? delay_ - elapsed : 0;
    }

    uint32_t fail(uint32_t now) {
        static constexpr uint32_t delays[] = {10000, 30000, 60000, 300000, 900000};
        const auto previous = delay_;
        lastFailure_ = now;
        delay_ = delays[stage_];
        if (stage_ + 1u < sizeof(delays) / sizeof(delays[0])) ++stage_;
        return delay_ != previous ? delay_ : 0;
    }

    bool recover() {
        const bool failed = delay_ != 0;
        *this = FlashRetry{};
        return failed;
    }

    bool failed() const { return delay_ != 0; }

private:
    uint32_t lastFailure_ = 0;
    uint32_t delay_ = 0;
    uint8_t stage_ = 0;
};

} // namespace th

#endif
