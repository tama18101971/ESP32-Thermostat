#pragma once

#include "ui_format.h"

namespace th::ota {

constexpr size_t kLittleFsBlock = 4096;
constexpr size_t kLittleFsRootPair = 2 * kLittleFsBlock;

inline bool littleFsRootBlockMatches(const uint8_t* block, uint32_t partitionSize) {
    // See littlefs SPEC.md, Metadata pairs and Superblock. Compaction may
    // move the superblock fields anywhere in either metadata block.
    uint32_t previousTag = UINT32_MAX;
    size_t commitStart = 0;
    bool magic = false;
    bool matches = false;
    bool committed = false;
    for (size_t offset = 4; offset + 4 <= kLittleFsBlock;) {
        const auto* tagBytes = block + offset;
        const uint32_t encoded = (uint32_t(tagBytes[0]) << 24) | (uint32_t(tagBytes[1]) << 16) |
                                 (uint32_t(tagBytes[2]) << 8) | uint32_t(tagBytes[3]);
        const uint32_t tag = encoded ^ previousTag;
        if (tag & 0x80000000u) break;
        previousTag = tag;
        const uint32_t type = (tag >> 20) & 0x7ffu;
        const uint32_t id = (tag >> 10) & 0x3ffu;
        const size_t length = (tag & 0x3ffu) == 0x3ffu ? 0 : tag & 0x3ffu;
        const size_t next = offset + 4 + length;
        if (next > kLittleFsBlock) break;
        const uint8_t* data = tagBytes + 4;
        if (id == 0 && type == 0x0ff && length == 8) {
            magic = memcmp(data, "littlefs", length) == 0;
        } else if (id == 0 && type == 0x201 && length == 24) {
            const auto version = little32(data);
            matches = (version == 0x20000u || version == 0x20001u) && little32(data + 4) == kLittleFsBlock &&
                      little32(data + 8) == partitionSize / kLittleFsBlock;
        } else if (type == 0x500 || type == 0x501) {
            if (length < 4 || little32(data) != ~uiCrc32(block + commitStart, offset + 4 - commitStart)) break;
            committed = magic && matches;
            previousTag ^= (type & 1u) << 31;
            commitStart = next;
        }
        offset = next;
    }
    return committed;
}

inline bool littleFsImageMatches(const uint8_t* prefix, size_t length, uint32_t partitionSize) {
    return prefix && length >= kLittleFsRootPair && partitionSize % kLittleFsBlock == 0 &&
           (littleFsRootBlockMatches(prefix, partitionSize) ||
            littleFsRootBlockMatches(prefix + kLittleFsBlock, partitionSize));
}

} // namespace th::ota
