#ifndef TH_FILTERS_CHIP_TEMPERATURE_FILTER_H
#define TH_FILTERS_CHIP_TEMPERATURE_FILTER_H

#include "filters.h"

namespace th {

class ChipTemperatureFilter {
public:
    // The caller validates the sensor's measurement range.
    int32_t sample(float c) {
        if (!flt::isFiniteValue(c)) {
            seeded_ = false;
            return INT32_MIN;
        }
        if (!seeded_) {
            median_.seed(c);
            estimate_ = c;
            seeded_ = true;
        } else {
            // A fixed gain keeps the response to cooling bounded after a steady reading.
            estimate_ += 0.5f * (median_.filtered(c) - estimate_);
        }
        return static_cast<int32_t>(lroundf(estimate_ * 100.0f));
    }

private:
    Median3<float> median_;
    float estimate_ = 0.0f;
    bool seeded_ = false;
};

} // namespace th

#endif
