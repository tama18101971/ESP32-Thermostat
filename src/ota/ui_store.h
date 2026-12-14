#pragma once

#include "ui_format.h"
#include "port/fs.h"
#include "port/ota_runtime.h"

namespace th::ota {

class UiStore {
public:
    void begin(bool mounted, uint8_t platform);
    bool start(size_t total);
    bool write(const uint8_t* bytes, size_t length, bool canReplace);
    bool finish(uint32_t now);
    void abort();
    void expire(uint32_t now);
    bool commit(const char* id, uint32_t now);
    bool select(const char* id);
    bool compatible(uint16_t minApi, uint16_t maxApi) const;
    bool identity(uint8_t digest[32]) const;
    bool verifyActive();
    bool needsMigration() const;
    bool retireLegacy();
    uint32_t trialRemaining(uint32_t now) const;
    bool cancelTrial(const char* id);

    UiRelease active() const { return active_; }
    UiRelease candidate() const { return candidate_; }
    UiRelease legacy() const { return legacy_; }
    UiRelease verified(Slot slot) const;
    UiRelease selectable(Slot slot) const;
    UiRelease page(const char* trial) const;
    UiRelease assets(const char* id) const;
    bool trial() const { return candidate_.slot != Slot::None; }
    bool selectionUnknown() const { return selectionUnknown_; }
    const char* error() const { return error_; }
    static const char* directory(Slot slot);

private:
    bool fail(const char* reason);
    bool startFiles(bool canReplace);
    bool verify(Slot slot, const UiManifest& manifest);
    bool readManifest(Slot slot, UiManifest& manifest);
    bool readRecord(int index, UiSelection& record);
    bool record(UiRelease active, UiRelease other, bool trial);
    UiRelease lookup(Slot slot, const char* id) const;
    bool readLegacy(UiRelease& release, uint8_t digest[32]);

    UiRelease active_{Slot::None, {}};
    UiRelease candidate_{Slot::None, {}};
    UiRelease legacy_{Slot::None, {}};
    UiRelease previous_{Slot::None, {}};
    UiRelease slots_[2]{{Slot::None, {}}, {Slot::None, {}}};
    UiSelection record_{};
    UiManifest incoming_{};
    port::Sha256 hash_;
    File file_;
    uint8_t legacyDigest_[32]{};
    uint8_t slotDigests_[2][32]{};
    size_t expected_ = 0;
    size_t received_ = 0;
    size_t fileIndex_ = 0;
    size_t fileBytes_ = 0;
    uint32_t trialStarted_ = 0;
    int recordIndex_ = -1;
    Slot writing_ = Slot::None;
    uint8_t platform_ = 0;
    bool mounted_ = false;
    bool cleanupPending_ = false;
    bool selectionUnknown_ = false;
    const char* error_ = "idle";
};

} // namespace th::ota
