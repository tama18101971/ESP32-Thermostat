#ifndef TH_THERMOSTAT_FREEZE_DIAGNOSTICS_H
#define TH_THERMOSTAT_FREEZE_DIAGNOSTICS_H

#include "thermostat/freeze_guard.h"

namespace th {
namespace fz {

struct Snapshot {
    char bootId[17] = {};
    uint32_t uptimeSeconds = 0;
    const char* mode = "BOOT";
    bool relay = false;
    bool autoMode = false;
    bool safetyLocked = false;
    const char* phase = "inactive";
    const char* reason = "warmup";
    int32_t remainingSeconds = missing;
    uint8_t coldTicks = 0;
    int32_t chip = missing;
    int32_t reference = missing;
    int32_t estimatedRoom = missing;
    Source source = Source::None;
    uint8_t dsMask = 0;
    const char* calibrationState = "warmup";
    uint32_t windowId = 0;
    uint8_t sampleCount = 0;
    int32_t candidate = missing;
    int32_t spread = missing;
    int32_t active = missing;
    int32_t saved = missing;
    const char* origin = nullptr;
    const char* saveStatus = "idle";
    Pair lastPair;
    uint32_t acceptedPairs = 0;
    uint32_t rejectedPairs = 0;
    uint32_t chipReadErrors = 0;
    uint32_t nvsSaveErrors = 0;
    uint32_t freezeEntries = 0;
    uint32_t pulseStarts = 0;
    uint32_t pulseAborts = 0;
    uint32_t relayOnSeconds = 0;
};

} // namespace fz
} // namespace th

#endif
