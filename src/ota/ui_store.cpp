#include "ui_store.h"

#if TH_RELIABLE_OTA
#include <Arduino.h>

namespace th::ota {
namespace {

constexpr UiRelease kMissing{Slot::None, {}};
constexpr const char* kRecords[] = {"/.ui-state0", "/.ui-state1"};
constexpr const char* kTemporary = "/.ui-state.tmp";
constexpr const char* kCleanup = "/.ui-retiring";
constexpr size_t kBlock = 4096;
constexpr size_t kReserve = 8 * kBlock;

size_t slotIndex(Slot slot) { return slot == Slot::A ? 0 : 1; }
bool directorySlot(Slot slot) { return slot == Slot::A || slot == Slot::B; }

void pathFor(char (&path)[36], Slot slot, const char* file) {
    snprintf(path, sizeof(path), "%s/%s", UiStore::directory(slot), file);
}

template <typename T>
bool readExact(const char* path, T& value) {
    File file = LittleFS.open(path, "r");
    return file && file.size() == sizeof(value) &&
           file.read(reinterpret_cast<uint8_t*>(&value), sizeof(value)) == sizeof(value);
}

bool writeExact(const char* path, const void* data, size_t size) {
    File file = LittleFS.open(path, "w");
    if (!file) return false;
    const bool ok = file.write(static_cast<const uint8_t*>(data), size) == size;
    file.close();
    return ok;
}

bool fileDigest(const char* path, size_t size, bool gzip, uint8_t digest[32]) {
    File file = LittleFS.open(path, "r");
    if (!file || size == 0 || size > kMaxUiAsset || file.size() != size) return false;
    port::Sha256 hash;
    uint8_t buffer[512];
    if (!hash.begin()) return false;
    bool first = true;
    size_t readSinceYield = 0;
    while (size) {
        const size_t count = size < sizeof(buffer) ? size : sizeof(buffer);
        if (file.read(buffer, count) != count || !hash.add(buffer, count)) return false;
        if (first && gzip && (count < 18 || buffer[0] != 0x1f || buffer[1] != 0x8b || buffer[2] != 8)) return false;
        first = false;
        size -= count;
        readSinceYield += count;
        if (readSinceYield >= kBlock) {
            delay(1);
            readSinceYield = 0;
        }
    }
    return hash.finish(digest);
}

UiRelease makeRelease(Slot slot, const char* id) {
    UiRelease release{slot, {}};
    memcpy(release.id, id, sizeof(release.id));
    return release;
}

} // namespace

const char* UiStore::directory(Slot slot) {
    switch (slot) {
        case Slot::A: return "/ui_a";
        case Slot::B: return "/ui_b";
        case Slot::Legacy: return "";
        default: return "/recovery";
    }
}

void UiStore::begin(bool mounted, uint8_t platform) {
    abort();
    mounted_ = mounted;
    selectionUnknown_ = false;
    platform_ = platform;
    active_ = candidate_ = legacy_ = previous_ = slots_[0] = slots_[1] = kMissing;
    record_ = UiSelection{};
    recordIndex_ = -1;
    cleanupPending_ = mounted && LittleFS.exists(kCleanup);
    if (!mounted_) return;
    if (readLegacy(legacy_, legacyDigest_)) active_ = legacy_;
    for (Slot slot : {Slot::A, Slot::B}) {
        UiManifest manifest;
        if (!readManifest(slot, manifest) || !verify(slot, manifest)) continue;
        port::Sha256 hash;
        if (hash.begin() && hash.add(manifest.bytes, sizeof(manifest.bytes)) &&
            hash.finish(slotDigests_[slotIndex(slot)])) {
            slots_[slotIndex(slot)] = makeRelease(slot, manifest.release());
        }
    }

    UiSelection records[2];
    const bool valid[] = {readRecord(0, records[0]), readRecord(1, records[1])};
    if (!valid[0] && !valid[1]) return;
    recordIndex_ = valid[1] && (!valid[0] || records[1].newerThan(records[0])) ? 1 : 0;
    record_ = records[recordIndex_];
    for (int index : {recordIndex_, 1 - recordIndex_}) {
        if (valid[index] && !records[index].trial) {
            previous_ = lookup(records[index].other, records[index].otherId);
            break;
        }
    }
    for (int index : {recordIndex_, 1 - recordIndex_}) {
        if (!valid[index]) continue;
        const UiSelection& state = records[index];
        const UiRelease selected = lookup(state.active, state.activeId);
        if (selected.slot != Slot::None) { active_ = selected; return; }
        if (!state.trial) {
            const UiRelease previous = lookup(state.other, state.otherId);
            if (previous.slot != Slot::None) { active_ = previous; previous_ = kMissing; return; }
        }
    }
}

bool UiStore::needsMigration() const {
    return mounted_ && !trial() && !selectionUnknown_ && !expected_ &&
           (legacy_.slot == Slot::Legacy || cleanupPending_) && recordIndex_ >= 0 &&
           !record_.trial && directorySlot(active_.slot) && directorySlot(previous_.slot) &&
           active_.slot != previous_.slot && record_.active == active_.slot && record_.other == previous_.slot;
}

bool UiStore::retireLegacy() {
    if (!needsMigration()) return false;
    UiSelection saved;
    if (!readRecord(recordIndex_, saved) || memcmp(&saved, &record_, sizeof(saved))) return false;
    for (const auto& release : {active_, previous_}) {
        UiManifest manifest;
        if (!readManifest(release.slot, manifest) || strcmp(release.id, manifest.release()) ||
            !verify(release.slot, manifest)) return false;
    }
    // Keep an interruption marker until every known root asset is gone.
    if (!cleanupPending_ && !writeExact(kCleanup, "1", 1)) return false;
    cleanupPending_ = true;
    legacy_ = kMissing;
    for (size_t i = 0; i < kFileCount; ++i) {
        char path[36];
        pathFor(path, Slot::Legacy, kUiFiles[i]);
        if (LittleFS.exists(path) && !LittleFS.remove(path)) return false;
        if (i < 9) {
            path[strlen(path) - 3] = 0; // matching uncompressed asset
            if (LittleFS.exists(path) && !LittleFS.remove(path)) return false;
        }
        delay(1);
    }
    cleanupPending_ = !LittleFS.remove(kCleanup);
    return !cleanupPending_;
}

bool UiStore::readLegacy(UiRelease& release, uint8_t result[32]) {
    File app = LittleFS.open("/app.js", "r");
    if (!app) return false;
    char source[256]{};
    app.read(reinterpret_cast<uint8_t*>(source), sizeof(source) - 1);
    app.close();
    auto* start = strstr(source, "UI_VERSION = '");
    if (!start) return false;
    start += sizeof("UI_VERSION = '") - 1;
    const auto* end = strchr(start, '\'');
    char id[kReleaseSize]{};
    if (!end || end - start >= static_cast<ptrdiff_t>(sizeof(id))) return false;
    memcpy(id, start, end - start);
    if (!validRelease(id)) return false;
    port::Sha256 aggregate;
    if (!aggregate.begin()) return false;
    for (size_t i = 0; i < kFileCount; ++i) {
        char path[36];
        pathFor(path, Slot::Legacy, kUiFiles[i]);
        File file = LittleFS.open(path, "r");
        if (!file) return false;
        const size_t size = file.size();
        file.close();
        uint8_t digest[32];
        if (!fileDigest(path, size, i < 9, digest) || !aggregate.add(digest, sizeof(digest))) return false;
    }
    if (!aggregate.finish(result)) return false;
    release = makeRelease(Slot::Legacy, id);
    return true;
}

bool UiStore::readManifest(Slot slot, UiManifest& manifest) {
    char path[36];
    pathFor(path, slot, ".ready");
    return readExact(path, manifest) && manifest.valid(platform_);
}

bool UiStore::verify(Slot slot, const UiManifest& manifest) {
    for (size_t i = 0; i < kFileCount; ++i) {
        char path[36];
        pathFor(path, slot, kUiFiles[i]);
        uint8_t digest[32];
        if (!fileDigest(path, manifest.fileSize(i), i < 9, digest) ||
            memcmp(digest, manifest.fileDigest(i), sizeof(digest))) return false;
    }
    return true;
}

bool UiStore::readRecord(int index, UiSelection& selection) {
    return readExact(kRecords[index], selection) && selection.valid();
}

bool UiStore::record(UiRelease active, UiRelease other, bool trial) {
    UiSelection selection;
    selection.generation = record_.generation + 1;
    selection.trial = trial;
    selection.active = active.slot;
    selection.other = other.slot;
    memcpy(selection.activeId, active.id, sizeof(active.id));
    memcpy(selection.otherId, other.id, sizeof(other.id));
    selection.seal();
    const int next = recordIndex_ == 0 ? 1 : 0;
    UiSelection readBack;
    if (!writeExact(kTemporary, &selection, sizeof(selection)) || !readExact(kTemporary, readBack) ||
        memcmp(&readBack, &selection, sizeof(selection)) || !LittleFS.rename(kTemporary, kRecords[next])) {
        LittleFS.remove(kTemporary);
        return false;
    }
    // Rename is the commit point. A failed read cannot establish that the
    // previous record is still authoritative. Reopen once, then fail closed.
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (readRecord(next, readBack) && !memcmp(&readBack, &selection, sizeof(selection))) {
            record_ = selection;
            recordIndex_ = next;
            return true;
        }
    }
    selectionUnknown_ = true;
    candidate_ = kMissing;
    return false;
}

bool UiStore::fail(const char* reason) {
    error_ = selectionUnknown_ ? "ui_selection_unknown_reboot" : reason;
    abort();
    return false;
}

bool UiStore::start(size_t total) {
    if (selectionUnknown_ || !mounted_ || total < kUiHeaderSize || total > kMaxUiPackage || trial()) return fail("ui_start_refused");
    abort();
    expected_ = total;
    error_ = "receiving";
    return true;
}

bool UiStore::startFiles(bool canReplace) {
    if (!incoming_.valid(platform_) || incoming_.packageSize() != expected_) return fail("ui_manifest");
    if (assets(incoming_.release()).slot != Slot::None) return fail("ui_release_exists");
    const Slot use = active_.slot == Slot::A ? Slot::B : Slot::A;
    if (!canReplace) return fail("ui_stream_open");
    const size_t capacity = LittleFS.totalBytes();
    size_t free = LittleFS.usedBytes();
    if (!capacity || free > capacity) return fail("ui_no_space");
    free = capacity - free;
    size_t required = kReserve;
    for (size_t i = 0; i < kFileCount; ++i) {
        required += ((incoming_.fileSize(i) + kBlock - 1) / kBlock) * kBlock;
    }
    if (free < 2 * kBlock) return fail("ui_no_space");
    char path[36];
    UiManifest old;
    if (readManifest(use, old)) {
        for (size_t i = 0; i < kFileCount; ++i) {
            // Count only whole blocks and recheck actual usage after removing.
            free += (old.fileSize(i) / kBlock) * kBlock;
        }
    }
    pathFor(path, use, ".ready");
    // An interrupted download has no manifest. Reclaim its known files
    // before assessing the actual free space. Protect complete backups.
    if (free < required && (verified(use).slot != Slot::None || LittleFS.exists(path))) {
        return fail("ui_no_space");
    }
    if (LittleFS.exists(path) && !LittleFS.remove(path)) return fail("ui_clear_manifest");
    slots_[slotIndex(use)] = kMissing;
    if (previous_.slot == use) previous_ = kMissing;
    for (size_t i = 0; i < kFileCount; ++i) {
        pathFor(path, use, kUiFiles[i]);
        if (LittleFS.exists(path)) {
            if (!LittleFS.remove(path)) return fail("ui_clear_file");
            // Removing a file can compact LittleFS metadata and erase flash.
            // Give the idle task a turn between those operations in AsyncTCP.
            delay(1);
        }
    }
    const size_t usedAfterCleanup = LittleFS.usedBytes();
    if (usedAfterCleanup > capacity || capacity - usedAfterCleanup < required) return fail("ui_no_space");
    if (!LittleFS.exists(directory(use)) && !LittleFS.mkdir(directory(use))) return fail("ui_mkdir");
    writing_ = use;
    return true;
}

bool UiStore::write(const uint8_t* bytes, size_t length, bool canReplace) {
    if (!expected_ || length > expected_ - received_) return fail("ui_length");
    if (received_ < kUiHeaderSize) {
        const size_t left = kUiHeaderSize - received_;
        const size_t take = length < left ? length : left;
        memcpy(incoming_.bytes + received_, bytes, take);
        received_ += take;
        length -= take;
        bytes += take;
        if (received_ < kUiHeaderSize) return true;
        if (!startFiles(canReplace)) return false;
    }
    while (length) {
        if (fileIndex_ >= kFileCount) return fail("ui_length");
        if (!file_) {
            char path[36];
            pathFor(path, writing_, kUiFiles[fileIndex_]);
            file_ = LittleFS.open(path, "w");
            if (!file_ || !hash_.begin()) return fail("ui_open");
        }
        const size_t left = incoming_.fileSize(fileIndex_) - fileBytes_;
        const size_t take = length < left ? length : left;
        if (file_.write(bytes, take) != take || !hash_.add(bytes, take)) return fail("ui_write");
        bytes += take;
        length -= take;
        received_ += take;
        fileBytes_ += take;
        if (fileBytes_ == incoming_.fileSize(fileIndex_)) {
            file_.close();
            uint8_t digest[32];
            if (!hash_.finish(digest) || memcmp(digest, incoming_.fileDigest(fileIndex_), sizeof(digest))) {
                return fail("ui_hash");
            }
            ++fileIndex_;
            fileBytes_ = 0;
        }
    }
    return true;
}

bool UiStore::finish(uint32_t now) {
    if (received_ != expected_ || fileIndex_ != kFileCount || !verify(writing_, incoming_)) {
        return fail("ui_readback");
    }
    char path[36];
    pathFor(path, writing_, ".ready");
    UiManifest readBack;
    port::Sha256 hash;
    if (!hash.begin() || !hash.add(incoming_.bytes, sizeof(incoming_.bytes)) ||
        !hash.finish(slotDigests_[slotIndex(writing_)]) ||
        !writeExact(path, &incoming_, sizeof(incoming_)) || !readManifest(writing_, readBack) ||
        memcmp(readBack.bytes, incoming_.bytes, sizeof(readBack.bytes))) {
        LittleFS.remove(path);
        return fail("ui_ready_write");
    }
    const UiRelease release = makeRelease(writing_, incoming_.release());
    if (!record(active_, release, true)) {
        if (!selectionUnknown_) LittleFS.remove(path);
        return fail("ui_trial_write");
    }
    slots_[slotIndex(writing_)] = release;
    candidate_ = release;
    trialStarted_ = now;
    abort();
    error_ = "trial";
    return true;
}

void UiStore::abort() {
    if (file_) file_.close();
    writing_ = Slot::None;
    expected_ = received_ = fileIndex_ = fileBytes_ = 0;
}

uint32_t UiStore::trialRemaining(uint32_t now) const {
    const uint32_t elapsed = now - trialStarted_;
    return trial() && elapsed < kUiTrialMs ? kUiTrialMs - elapsed : 0;
}

bool UiStore::cancelTrial(const char* id) {
    if (!trial() || strcmp(candidate_.id, id)) return fail("ui_trial_missing");
    candidate_ = kMissing;
    error_ = "cancelled";
    return true;
}

void UiStore::expire(uint32_t now) {
    if (trial() && static_cast<int32_t>(now - trialStarted_) >= static_cast<int32_t>(kUiTrialMs)) {
        candidate_ = kMissing;
        error_ = "ui_trial_expired";
    }
}

bool UiStore::commit(const char* id, uint32_t now) {
    expire(now);
    if (!trial() || strcmp(candidate_.id, id)) return fail("ui_trial_missing");
    UiManifest manifest;
    if (!readManifest(candidate_.slot, manifest) || strcmp(candidate_.id, manifest.release()) ||
        !verify(candidate_.slot, manifest)) return fail("ui_readback");
    if (!record(candidate_, active_, false)) return fail("ui_commit_write");
    previous_ = active_;
    active_ = candidate_;
    candidate_ = kMissing;
    error_ = "committed";
    return true;
}

bool UiStore::select(const char* id) {
    UiRelease release = kMissing;
    for (Slot slot : {Slot::A, Slot::B, Slot::Legacy}) {
        release = selectable(slot);
        if (release.slot != Slot::None && !strcmp(release.id, id)) break;
        release = kMissing;
    }
    if (selectionUnknown_ || !mounted_ || trial() || release.slot == Slot::None) return fail("ui_selection_refused");
    if (release.slot == Slot::Legacy) {
        UiRelease checked;
        uint8_t digest[32];
        if (!readLegacy(checked, digest) || strcmp(checked.id, release.id) ||
            memcmp(digest, legacyDigest_, sizeof(digest))) return fail("ui_readback");
    } else {
        UiManifest manifest;
        if (!readManifest(release.slot, manifest) || !verify(release.slot, manifest) ||
            strcmp(release.id, manifest.release())) return fail("ui_readback");
    }
    if (release.slot == active_.slot) return true;
    if (!record(release, active_, false)) return fail("ui_selection_write");
    previous_ = active_;
    active_ = release;
    error_ = "selected";
    return true;
}

UiRelease UiStore::verified(Slot slot) const {
    if (slot == Slot::Legacy) return legacy_;
    return directorySlot(slot) ? slots_[slotIndex(slot)] : kMissing;
}

UiRelease UiStore::selectable(Slot slot) const {
    if (slot == Slot::Legacy || slot == active_.slot || slot == previous_.slot || recordIndex_ < 0) {
        return verified(slot);
    }
    return kMissing;
}

UiRelease UiStore::lookup(Slot slot, const char* id) const {
    const auto release = verified(slot);
    return release.slot != Slot::None && !strcmp(release.id, id) ? release : kMissing;
}

UiRelease UiStore::page(const char* trialId) const {
    if (!*trialId) return active_;
    return trial() && !strcmp(trialId, candidate_.id) ? candidate_ : kMissing;
}

UiRelease UiStore::assets(const char* id) const {
    for (const UiRelease release : {active_, candidate_, legacy_, previous_}) {
        if (release.slot != Slot::None && !strcmp(release.id, id)) return release;
    }
    return kMissing;
}

bool UiStore::compatible(uint16_t minApi, uint16_t maxApi) const {
    if (active_.slot == Slot::None) return true;
    // The device serves one concrete API. A future transition may expand the
    // set of implemented API versions, including when serving the fallback.
    return minApi <= kHttpApi && kHttpApi <= maxApi;
}

bool UiStore::identity(uint8_t digest[32]) const {
    if (active_.slot == Slot::None) return false;
    const uint8_t* source = active_.slot == Slot::Legacy ? legacyDigest_ : slotDigests_[slotIndex(active_.slot)];
    memcpy(digest, source, 32);
    return true;
}

bool UiStore::verifyActive() {
    uint8_t expected[32], actual[32];
    if (!identity(expected)) return false;
    if (active_.slot == Slot::Legacy) {
        UiRelease checked;
        return readLegacy(checked, actual) && !strcmp(checked.id, active_.id) &&
               !memcmp(expected, actual, sizeof(actual));
    }
    UiManifest manifest;
    port::Sha256 hash;
    return readManifest(active_.slot, manifest) && hash.begin() &&
           hash.add(manifest.bytes, sizeof(manifest.bytes)) && hash.finish(actual) &&
           !memcmp(expected, actual, sizeof(actual)) && verify(active_.slot, manifest);
}

} // namespace th::ota
#endif
