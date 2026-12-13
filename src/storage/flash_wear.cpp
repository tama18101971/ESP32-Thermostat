#include "storage/flash_wear.h"
#include "port/flash.h"
#include "log.h"
#include <string.h>

namespace th {

namespace {
constexpr uint32_t kMagic = 0x31525746u; // FWR1
constexpr uint32_t kVersion = 1u;
constexpr uint32_t kIncomplete = 0x100u;
constexpr uint32_t kCommit = 0x7FC04D11u;

uint32_t bankOffset(uint8_t bank) {
    return (FlashWear::FirstSector + bank) * TH_NVS_SECTOR_SIZE;
}

void increment(uint32_t& count) {
    if (count != UINT32_MAX) ++count;
}
}

bool FlashWear::scan(uint8_t bank, Snapshot& newest, bool& hasSnapshot, Checksum checksum) {
    bool owned = true;
    for (uint32_t i = 0; i < TH_NVS_SECTOR_SIZE / sizeof(Snapshot); ++i) {
        Snapshot entry;
        if (!port::flashJournal().read(bankOffset(bank) + i * sizeof(entry), &entry, sizeof(entry))) {
            return false;
        }
        const auto* bytes = reinterpret_cast<const uint8_t*>(&entry);
        size_t used = 0;
        while (used < sizeof(entry) && bytes[used] == 0xFF) ++used;
        if (used == sizeof(entry)) continue;

        next_[bank] = (uint8_t)(i + 1);
        // A torn append with our signature can be skipped. Foreign data and
        // unknown versions prevent erasure even if another record is readable.
        if (entry.magic != kMagic ||
            ((entry.versionFlags & ~kIncomplete) != kVersion && entry.versionFlags != UINT32_MAX)) {
            owned = false;
            continue;
        }
        if (entry.versionFlags == UINT32_MAX) {
            if (entry.commit == UINT32_MAX) info_.incomplete = true;
            else owned = false;
            continue;
        }
        if (entry.generation == 0 || entry.commit != (kCommit ^ entry.generation) ||
            entry.crc != checksum(&entry, offsetof(Snapshot, crc))) {
            info_.incomplete = true;
            continue;
        }
        hasSnapshot = true;
        if (entry.generation != newest.generation &&
            (newest.generation == 0 || (int32_t)(entry.generation - newest.generation) > 0)) {
            newest = entry;
            active_ = bank;
        }
    }
    return owned;
}

void FlashWear::begin(uint32_t journalBase, uint32_t journalMask, Checksum checksum) {
    *this = FlashWear{};
    if (!port::flashJournal().wearAreaAvailable()) return;

    Snapshot newest{};
    bool hasSnapshot[SectorCount]{};
    const bool first = scan(0, newest, hasSnapshot[0], checksum);
    const bool second = scan(1, newest, hasSnapshot[1], checksum);
    enabled_ = first && second;
    info_.error = !enabled_;
    if (!enabled_) LOG_W("NVS", "wear statistics disabled: unreadable or foreign data in sectors 11-12");
    if (newest.generation == 0) return;

    generation_ = newest.generation;
    switching_ = next_[1 - active_] != 0 && !hasSnapshot[1 - active_];
    info_.available = true;
    memcpy(info_.sectors, newest.sectors, sizeof(info_.sectors));
    info_.statsErases = newest.statsErases;
    info_.incomplete = info_.incomplete || info_.error || (newest.versionFlags & kIncomplete) ||
                       newest.journalBase != journalBase || newest.journalMask != journalMask;
}

void FlashWear::countErase(uint32_t slot, uint32_t journalBase, uint32_t journalMask,
                           Checksum checksum) {
    if (!enabled_) return;
    increment(info_.sectors[slot]);
    info_.available = true;
    journalBase_ = journalBase;
    journalMask_ = journalMask;
    pending_ = true;
    service(millis(), checksum);
}

bool FlashWear::service(uint32_t nowMs, Checksum checksum) {
    if (!enabled_ || !pending_ || retry_.remaining(nowMs)) return false;
    if (save(checksum)) {
        pending_ = info_.error = false;
        if (retry_.recover()) LOG_I("NVS", "wear statistics write recovered");
    } else {
        info_.error = true;
        const uint32_t delay = retry_.fail(millis());
        if (delay) LOG_W("NVS", "wear statistics write failed, retry in %u s",
                         (unsigned)(delay / 1000));
    }
    return true;
}

bool FlashWear::save(Checksum checksum) {
    auto& flash = port::flashJournal();
    constexpr uint32_t slots = TH_NVS_SECTOR_SIZE / sizeof(Snapshot);
    uint8_t target = active_;
    if (next_[active_] >= slots) {
        target = (uint8_t)(1 - active_);
        // Keep the last confirmed snapshot until the replacement verifies.
        if (next_[target] != 0 && (!switching_ || next_[target] >= slots)) {
            if (!flash.eraseBlock(FirstSector + target)) return false;
            increment(info_.statsErases);
            next_[target] = 0;
        }
        switching_ = true;
    }

    Snapshot entry{};
    entry.magic = kMagic;
    entry.versionFlags = kVersion | (info_.incomplete ? kIncomplete : 0u);
    entry.generation = generation_ + 1;
    if (!entry.generation) entry.generation = 1;
    generation_ = entry.generation;  // A readback failure can leave a committed record.
    entry.journalBase = journalBase_;
    entry.journalMask = journalMask_;
    memcpy(entry.sectors, info_.sectors, sizeof(entry.sectors));
    entry.statsErases = info_.statsErases;
    entry.crc = checksum(&entry, offsetof(Snapshot, crc));
    entry.commit = kCommit ^ entry.generation;

    const uint32_t offset = bankOffset(target) + next_[target]++ * sizeof(entry);
    constexpr uint32_t commitOffset = offsetof(Snapshot, commit);
    if (!flash.write(offset, &entry, commitOffset)) return false;
    flash.write(offset + commitOffset, &entry.commit, sizeof(entry.commit));
    Snapshot written;
    if (!flash.read(offset, &written, sizeof(written)) ||
        memcmp(&entry, &written, sizeof(entry)) != 0) return false;

    active_ = target;
    switching_ = false;
    return true;
}

} // namespace th
