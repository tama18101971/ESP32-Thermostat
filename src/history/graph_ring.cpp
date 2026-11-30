#include "history.h"

namespace th {

static int16_t toCenti(float value) {
    // Ограничение ±327.67 °C покрывает весь диапазон DS18B20.
    float centi = value * 100.0f;
    if (centi >  32767.0f) centi =  32767.0f;
    if (centi < -32767.0f) centi = -32767.0f;
    return (int16_t)centi;
}

void GraphHistory::sample(uint32_t uptimeSec, float raw, float filt, float setp,
                          bool relay, uint8_t mode) {
    if (!needsSample(uptimeSec)) return;

    const uint32_t slot = uptimeSec / TH_GRAPH_SLOT_SEC;
    if (count_ > 0 && (slot & kSlotBaseMask) != (lastSlot_ & kSlotBaseMask)) {
        // При переполнении 16-битной метки начинаем новое кольцо.
        // Сравнение полных слотов учитывает и пропуски вокруг границы.
        clear();
    }

    GraphPoint& p = ring_[head_];
    p.ts    = (uint16_t)slot;
    p.raw   = toCenti(raw);
    p.filt  = toCenti(filt);
    p.setp  = toCenti(setp);
    p.relay = relay ? 1 : 0;
    p.mode  = mode;

    lastSlot_ = slot;
    head_ = (uint16_t)((head_ + 1) % TH_GRAPH_RING_SIZE);
    if (count_ < (uint16_t)TH_GRAPH_RING_SIZE) count_++;
}

bool GraphHistory::get(uint16_t idx, GraphPoint& out) const {
    if (idx >= count_) return false;
    const uint16_t start = (uint16_t)((head_ + TH_GRAPH_RING_SIZE - count_) % TH_GRAPH_RING_SIZE);
    out = ring_[(start + idx) % TH_GRAPH_RING_SIZE];
    return true;
}

} // namespace th
