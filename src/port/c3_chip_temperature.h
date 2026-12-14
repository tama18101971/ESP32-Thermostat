#ifndef TH_PORT_C3_CHIP_TEMPERATURE_H
#define TH_PORT_C3_CHIP_TEMPERATURE_H

#include <stdint.h>

namespace th {
namespace c3tsens {

// ESP32-C3 TRM §34.3.3. The factory correction is in tenths of a degree.
inline float celsius(uint32_t raw, int dacOffset, float efuseTenths) {
    return 0.4386f * raw - 27.88f * dacOffset - 20.52f - efuseTenths / 10.0f;
}

} // namespace c3tsens
} // namespace th

#endif
