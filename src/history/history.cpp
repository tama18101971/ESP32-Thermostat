/**
 * history.cpp — история циклов и буфер графика.
 */
#include "history.h"
#include "log.h"

namespace th {

// ===========================================================================
//  CycleHistory
// ===========================================================================
CycleHistory& cycleHistory() {
    static CycleHistory instance;
    return instance;
}

void CycleHistory::begin() {
    memset(heating_, 0, sizeof(heating_));
    memset(cooling_,  0, sizeof(cooling_));
    heatingCount_ = 0;
    coolingCount_  = 0;
    dirty_         = false;
    rejected_      = 0;
    lastAcceptedMs_ = 0;

    CycleHistoryPayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = 1;

    if (storage().read(REC_CYCLE_HISTORY, &p, sizeof(p))) {
        // [SPEC §18] историю циклов НЕ сбрасываем при перезагрузке.
        heatingCount_ = p.heatingCount;
        coolingCount_  = p.coolingCount;
        if (heatingCount_ > CYCLE_HISTORY_SIZE) heatingCount_ = CYCLE_HISTORY_SIZE;
        if (coolingCount_  > CYCLE_HISTORY_SIZE) coolingCount_  = CYCLE_HISTORY_SIZE;
        for (uint8_t i = 0; i < heatingCount_; i++) heating_[i] = p.heating[i];
        for (uint8_t i = 0; i < coolingCount_;  i++) cooling_[i]  = p.cooling[i];
        logPrint(tlog::LVL_INFO, "Cycle history: heating=%u cooling=%u",
                 (unsigned)heatingCount_, (unsigned)coolingCount_);
    } else {
        logWarn(F("Cycle history: not found in NVS"));
    }

    lastSaveMs_ = millis();
}

bool CycleHistory::isPlausible(uint32_t seconds) {
    return seconds >= TH_MIN_CYCLE_SECONDS && seconds <= TH_MAX_CYCLE_SECONDS;
}

void CycleHistory::pushCycle(uint32_t* arr, uint8_t& count, uint32_t seconds) {
    if (count < CYCLE_HISTORY_SIZE) {
        arr[count] = seconds;
        count++;
    } else {
        // Сдвигаем: индекс 0 — самый старый.
        for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE - 1; i++) arr[i] = arr[i + 1];
        arr[CYCLE_HISTORY_SIZE - 1] = seconds;
    }
}

bool CycleHistory::addHeating(uint32_t seconds, uint32_t nowMs) {
    // Защита от дребезга реле: не чаще, чем раз в TH_CYCLE_SAVE_MIN_GAP_MS.
    if (lastAcceptedMs_ != 0 && (uint32_t)(nowMs - lastAcceptedMs_) < TH_CYCLE_SAVE_MIN_GAP_MS) {
        rejected_++;
        return false;
    }
    if (!isPlausible(seconds)) {
        rejected_++;
        logPrint(tlog::LVL_WARN, "Cycle history: reject heating cycle of %u s", (unsigned)seconds);
        return false;
    }
    pushCycle(heating_, heatingCount_, seconds);
    dirty_ = true;
    lastAcceptedMs_ = nowMs;
    logPrint(tlog::LVL_INFO, "Heating cycle: %u min %u s", (unsigned)(seconds / 60), (unsigned)(seconds % 60));
    return true;
}

bool CycleHistory::addCooling(uint32_t seconds, uint32_t nowMs) {
    if (lastAcceptedMs_ != 0 && (uint32_t)(nowMs - lastAcceptedMs_) < TH_CYCLE_SAVE_MIN_GAP_MS) {
        rejected_++;
        return false;
    }
    if (!isPlausible(seconds)) {
        rejected_++;
        logPrint(tlog::LVL_WARN, "Cycle history: reject cooling cycle of %u s", (unsigned)seconds);
        return false;
    }
    pushCycle(cooling_, coolingCount_, seconds);
    dirty_ = true;
    lastAcceptedMs_ = nowMs;
    logPrint(tlog::LVL_INFO, "Cooling cycle: %u min %u s", (unsigned)(seconds / 60), (unsigned)(seconds % 60));
    return true;
}

uint32_t CycleHistory::estimate(const uint32_t* arr, uint8_t count) {
    if (count == 0) return 0;
    const uint8_t n = (count > CYCLE_HISTORY_SIZE) ? CYCLE_HISTORY_SIZE : count;

    double   sum  = 0.0;
    uint32_t wsum = 0;
    for (uint8_t i = 0; i < n; i++) {
        // w(i) = (i+1) * NEWEST / n  ->  при n=5: 1,2,3,4,5
        const uint32_t w = (uint32_t)(((uint32_t)(i + 1) * TH_BACKUP_WEIGHT_NEWEST) / n);
        sum  += (double)arr[i] * (double)w;
        wsum += w;
    }
    if (wsum == 0) return 0;
    return (uint32_t)(sum / (double)wsum);
}

uint32_t CycleHistory::estimatedHeating() const { return estimate(heating_, heatingCount_); }
uint32_t CycleHistory::estimatedCooling() const  { return estimate(cooling_,  coolingCount_); }

void CycleHistory::tick(uint32_t nowMs) {
    if (!dirty_) return;
    if (lastSaveMs_ == 0 || (uint32_t)(nowMs - lastSaveMs_) < TH_CYCLE_SAVE_MIN_GAP_MS) return;
    save();
}

bool CycleHistory::save() {
    CycleHistoryPayload p;
    memset(&p, 0, sizeof(p));
    p.heatingCount = heatingCount_;
    p.coolingCount  = coolingCount_;
    p.structureVersion = 1;
    for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE; i++) {
        p.heating[i] = heating_[i];
        p.cooling[i] = cooling_[i];
    }

    if (!storage().write(REC_CYCLE_HISTORY, &p, sizeof(p))) {
        logPrint(tlog::LVL_ERROR, "Cycle history: NVS write failed (err=%u)", (unsigned)storage().lastError());
        return false;
    }
    dirty_      = false;
    lastSaveMs_ = millis();
    saveCount_++;
    return true;
}

void CycleHistory::factoryReset() {
    memset(heating_, 0, sizeof(heating_));
    memset(cooling_,  0, sizeof(cooling_));
    heatingCount_ = 0;
    coolingCount_  = 0;
    dirty_ = true;
    save();
    logWarn(F("Cycle history: cleared"));
}

// ===========================================================================
//  GraphHistory
// ===========================================================================
GraphHistory& graphHistory() {
    static GraphHistory instance;
    return instance;
}

void GraphHistory::begin() {
    clear();
    lastSampleMs_ = 0;
}

static inline int16_t toCenti(float v) {
    // Ограничение ±327.67 °C покрывает весь диапазон DS18B20.
    float s = v * 100.0f;
    if (s >  32767.0f) s =  32767.0f;
    if (s < -32767.0f) s = -32767.0f;
    return (int16_t)s;
}

void GraphHistory::sample(uint32_t uptimeSec, float raw, float filt, float setp,
                          bool relay, uint8_t mode) {
    GraphPoint& p = ring_[head_];
    p.ts    = uptimeSec;
    p.raw   = toCenti(raw);
    p.filt  = toCenti(filt);
    p.setp  = toCenti(setp);
    p.relay = relay ? 1 : 0;
    p.mode  = mode;

    head_ = (uint16_t)((head_ + 1) % TH_GRAPH_RING_SIZE);
    if (count_ < (uint16_t)TH_GRAPH_RING_SIZE) count_++;
}

bool GraphHistory::get(uint16_t idx, GraphPoint& out) const {
    if (idx >= count_) return false;
    const uint16_t start = (uint16_t)((head_ + TH_GRAPH_RING_SIZE - count_) % TH_GRAPH_RING_SIZE);
    out = ring_[(start + idx) % TH_GRAPH_RING_SIZE];
    return true;
}

bool GraphHistory::isDue(uint32_t nowMs) {
    if (lastSampleMs_ != 0 &&
        (uint32_t)(nowMs - lastSampleMs_) < TH_GRAPH_SAMPLE_MS) {
        return false;
    }
    lastSampleMs_ = nowMs;
    return true;
}

} // namespace th
