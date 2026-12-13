#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace th::ota {

constexpr uint16_t kHttpApi = 1;
constexpr size_t kReleaseSize = 24;
constexpr size_t kFileCount = 11;
constexpr size_t kUiHeaderSize = 36 + kFileCount * 40;
constexpr uint32_t kMaxUiAsset = 144 * 1024;
constexpr uint32_t kMaxUiPackage = 320 * 1024;
constexpr uint32_t kUiTrialMs = 120000;

inline constexpr const char* kUiFiles[kFileCount] = {
    "index.html.gz", "style.css.gz", "app.js.gz", "climate.js.gz", "graph.js.gz",
    "history.js.gz", "schedule.js.gz", "sensors.js.gz", "system.js.gz", "favicon.ico", "favicon.svg"
};

inline uint16_t little16(const uint8_t* bytes) {
    return uint16_t(bytes[0]) | (uint16_t(bytes[1]) << 8);
}

inline uint32_t little32(const uint8_t* bytes) {
    return uint32_t(little16(bytes)) | (uint32_t(little16(bytes + 2)) << 16);
}

inline bool validRelease(const char id[kReleaseSize]) {
    if (!id[0]) return false;
    for (size_t i = 0; i < kReleaseSize; ++i) {
        const char c = id[i];
        if (c == 0) {
            for (; i < kReleaseSize; ++i) if (id[i] != 0) return false;
            return true;
        }
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') || c == '.' || c == '-')) return false;
    }
    return false;
}

class UiManifest {
public:
    bool valid(uint8_t platform) const {
        if (memcmp(bytes, "THUI", 4) || bytes[4] != 1 || bytes[5] != platform ||
            bytes[6] != kFileCount || bytes[7] != 0 || !supports(kHttpApi) || !validRelease(release())) {
            return false;
        }
        for (size_t i = 0; i < kFileCount; ++i) {
            const auto* entry = bytes + 36 + i * 40;
            if (little32(entry) != i || fileSize(i) < (i < 9 ? 18u : 1u) ||
                fileSize(i) > kMaxUiAsset) return false;
        }
        return packageSize() <= kMaxUiPackage;
    }

    bool supports(uint16_t api) const {
        return little16(bytes + 8) <= api && api <= little16(bytes + 10);
    }
    const char* release() const { return reinterpret_cast<const char*>(bytes + 12); }
    uint32_t fileSize(size_t index) const { return little32(bytes + 40 + index * 40); }
    const uint8_t* fileDigest(size_t index) const { return bytes + 44 + index * 40; }
    uint32_t packageSize() const {
        uint32_t size = kUiHeaderSize;
        for (size_t i = 0; i < kFileCount; ++i) size += fileSize(i);
        return size;
    }

    uint8_t bytes[kUiHeaderSize]{};
};

inline uint32_t uiCrc32(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint32_t crc = 0xffffffffu;
    while (size--) {
        crc ^= *bytes++;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xedb88320u : 0u);
        }
    }
    return ~crc;
}

enum class Slot : uint8_t { Legacy, A, B, None };

struct UiRelease {
    Slot slot;
    char id[kReleaseSize];
};

struct UiSelection {
    uint32_t magic = 0x31554954; // TUI1
    uint32_t generation = 0;
    uint8_t trial = 0;
    Slot active = Slot::None;
    Slot other = Slot::None;
    uint8_t reserved = 0;
    char activeId[kReleaseSize]{};
    char otherId[kReleaseSize]{};
    uint32_t crc = 0;

    void seal() { crc = uiCrc32(this, offsetof(UiSelection, crc)); }
    bool valid() const {
        return magic == 0x31554954 && trial <= 1 && active <= Slot::None && other <= Slot::None &&
               reserved == 0 && validSlot(active, activeId) && validSlot(other, otherId) &&
               crc == uiCrc32(this, offsetof(UiSelection, crc));
    }
    bool newerThan(const UiSelection& otherRecord) const {
        return static_cast<int32_t>(generation - otherRecord.generation) > 0;
    }

private:
    static bool validSlot(Slot slot, const char* id) {
        return slot == Slot::None ? *id == 0 : validRelease(id);
    }
};

static_assert(sizeof(UiSelection) == 64, "Persistent UI record layout");

} // namespace th::ota
