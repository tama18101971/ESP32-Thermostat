#ifndef TH_WEB_FREEZE_JSON_H
#define TH_WEB_FREEZE_JSON_H

#include "thermostat/freeze_diagnostics.h"
#include "web/json.h"

namespace th {
namespace web {

inline bool encodeFreezeSnapshot(const fz::Snapshot& s, char* buffer, size_t capacity) {
    if (!capacity) return false;
    Json j;
    j.begin(buffer, capacity);
    auto number = [&](const char* name, int32_t value) {
        j.key(name);
        if (value == fz::missing) j.raw("null");
        else j.add("%ld", static_cast<long>(value));
    };
    auto label = [&](const char* name, const char* value) {
        j.key(name);
        if (value) j.str(value);
        else j.raw("null");
    };
    j.ch('{');
    j.kvU("schemaVersion", 1);
    j.kvS("bootId", s.bootId);
    j.kvU("uptimeSeconds", s.uptimeSeconds);
    j.kvS("mode", s.mode);
    j.kvB("relay", s.relay);
    j.kvB("autoMode", s.autoMode);
    j.kvB("safetyLocked", s.safetyLocked);
    j.kvS("phase", s.phase);
    label("reason", s.reason);
    number("remainingSeconds", s.remainingSeconds);
    j.kvU("coldTicks", s.coldTicks);
    number("chipCentiC", s.chip);
    number("referenceCentiC", s.reference);
    number("estimatedRoomCentiC", s.estimatedRoom);
    j.key("calibration"); j.ch('{');
    j.kvS("state", s.calibrationState);
    switch (s.source) {
        case fz::Source::Ds18b20: j.kvS("source", "ds18b20"); break;
        case fz::Source::Ble: j.kvS("source", "ble"); break;
        case fz::Source::None: label("source", nullptr); break;
    }
    j.kvU("dsMask", s.dsMask);
    j.kvU("windowId", s.windowId);
    j.kvU("sampleCount", s.sampleCount);
    j.kvU("requiredSamples", fz::minSamples);
    number("candidateKCentiC", s.candidate);
    number("spreadCentiC", s.spread);
    number("activeKCentiC", s.active);
    number("savedKCentiC", s.saved);
    label("origin", s.origin);
    j.kvS("saveStatus", s.saveStatus);
    j.key("lastPair");
    if (s.lastPair.seq) {
        j.ch('{');
        j.kvU("seq", s.lastPair.seq);
        j.kvU("uptimeSeconds", s.lastPair.uptimeSeconds);
        number("chipCentiC", s.lastPair.chip);
        number("referenceCentiC", s.lastPair.reference);
        number("deltaCentiC", s.lastPair.chip - s.lastPair.reference);
        j.ch('}');
    } else {
        j.raw("null");
    }
    j.ch('}');
    j.key("counters"); j.ch('{');
    j.kvU("acceptedPairs", s.acceptedPairs);
    j.kvU("rejectedPairs", s.rejectedPairs);
    j.kvU("chipReadErrors", s.chipReadErrors);
    j.kvU("nvsSaveErrors", s.nvsSaveErrors);
    j.kvU("freezeEntries", s.freezeEntries);
    j.kvU("pulseStarts", s.pulseStarts);
    j.kvU("pulseAborts", s.pulseAborts);
    j.kvU("relayOnSeconds", s.relayOnSeconds);
    j.ch('}'); j.ch('}');
    return !j.overflow();
}

} // namespace web
} // namespace th

#endif
