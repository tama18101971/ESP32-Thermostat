#ifndef TH_FILTERS_CHIP_TEMPERATURE_FILTER_H
#define TH_FILTERS_CHIP_TEMPERATURE_FILTER_H

#include "filters.h"

namespace th {

// Median3 отсекает одиночные иглы, скользящее среднее по периоду тепловой
// волны (BLE-скан/Wi-Fi, 15–16 с) гасит периодическую рябь. Задержка на
// охлаждение ~7.5 с + 90 % реакции за ~13 с.
class ChipTemperatureFilter {
public:
    static_assert(TH_CHIP_TEMP_FILTER_SAMPLES >= 1 && TH_CHIP_TEMP_FILTER_SAMPLES <= 255,
                  "chip temperature filter window must fit the ring index");
    static_assert(TH_CHIP_TEMP_FILTER_WINDOW_S * 1000UL % TH_TICK_SENSOR_MS == 0,
                  "chip temperature filter window must be a multiple of the sensor tick");

    // The caller validates the sensor's measurement range.
    int32_t sample(float c) {
        if (!flt::isFiniteValue(c)) {
            reset();
            return INT32_MIN;
        }
        float value = c;
        if (!seeded_) {
            median_.seed(c);
            seeded_ = true;
        } else {
            value = median_.filtered(c);
        }
        return static_cast<int32_t>(lroundf(average(value) * 100.0f));
    }

private:
    static constexpr uint8_t kWindow = static_cast<uint8_t>(TH_CHIP_TEMP_FILTER_SAMPLES);

    float average(float value) {
        if (count_ < kWindow) {
            buffer_[index_] = value;
            sum_ += value;
            ++count_;
        } else {
            sum_ += value - buffer_[index_];
            buffer_[index_] = value;
        }
        if (++index_ >= kWindow) index_ = 0;
        return sum_ / static_cast<float>(count_);
    }

    void reset() {
        median_.reset();
        seeded_ = false;
        count_ = 0;
        index_ = 0;
        sum_ = 0.0f;
    }

    Median3<float> median_;
    float buffer_[kWindow] = {};
    float sum_ = 0.0f;
    uint8_t count_ = 0;
    uint8_t index_ = 0;
    bool seeded_ = false;
};

} // namespace th

#endif
