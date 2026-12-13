#ifndef TH_STORAGE_FLASH_WEAR_H
#define TH_STORAGE_FLASH_WEAR_H

#include "config.h"
#include "storage/retry.h"

namespace th {

struct FlashWearInfo {
    uint32_t sectors[TH_NVS_SLOT_COUNT]{};
    uint32_t statsErases = 0;
    bool available = false;
    bool incomplete = false;
    bool error = false;
};

class FlashWear {
public:
    using Checksum = uint32_t (*)(const void*, size_t);
    enum : uint32_t { FirstSector = 11, SectorCount = 2 };
    static_assert(TH_NVS_SLOT_COUNT == 8 && TH_NVS_SECTOR_SIZE == 4096,
                  "Update statistics placement for a different journal layout");
    static_assert(FirstSector == TH_NVS_SLOT_COUNT + 3 && FirstSector + SectorCount == 13,
                  "Keep the granularity probe and free tail outside wear statistics");

    void begin(uint32_t journalBase, uint32_t journalMask, Checksum checksum);
    void countErase(uint32_t slot, uint32_t journalBase, uint32_t journalMask, Checksum checksum);
    bool service(uint32_t nowMs, Checksum checksum);
    const FlashWearInfo& info() const { return info_; }

private:
    struct Snapshot {
        uint32_t magic;
        uint32_t versionFlags;
        uint32_t generation;
        uint32_t journalBase;
        uint32_t journalMask;
        uint32_t sectors[TH_NVS_SLOT_COUNT];
        uint32_t statsErases;
        uint32_t crc;
        uint32_t commit;
    };
    static_assert(sizeof(Snapshot) == 64, "Wear statistics record must stay 64 bytes");
    static_assert(TH_NVS_SECTOR_SIZE % sizeof(Snapshot) == 0, "Whole records per sector");

    bool scan(uint8_t bank, Snapshot& newest, bool& hasSnapshot, Checksum checksum);
    bool save(Checksum checksum);

    FlashWearInfo info_;
    FlashRetry retry_;
    uint32_t journalBase_ = 0;
    uint32_t journalMask_ = 0;
    uint32_t generation_ = 0;
    uint8_t next_[SectorCount]{};
    uint8_t active_ = 0;
    bool enabled_ = false;
    bool pending_ = false;
    bool switching_ = false;
};

} // namespace th

#endif
