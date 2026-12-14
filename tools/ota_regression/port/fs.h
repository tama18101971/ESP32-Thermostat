#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

// Approximate block usage. Faults affect only the next selection replacement.
using Bytes = std::vector<uint8_t>;

struct File {
    Bytes* data = nullptr;
    size_t cursor = 0;
    explicit operator bool() const { return data != nullptr; }
    size_t size() const { return data->size(); }
    void close() { data = nullptr; }
    size_t read(uint8_t* dst, size_t count) {
        size_t n = std::min(data->size() - cursor, count);
        if (n) memcpy(dst, data->data() + cursor, n);
        cursor += n;
        return n;
    }
    size_t write(const uint8_t* src, size_t count) {
        data->insert(data->end(), src, src + count);
        return count;
    }
};

struct RamFiles {
    std::map<std::string, Bytes> files;
    size_t occupied = 0;
    bool failRename = false;
    std::string failRemove;
    unsigned failedReads = 0;
    std::string replaced;
    size_t totalBytes() const { return 917504; }
    size_t usedBytes() const {
        size_t bytes = occupied;
        for (auto& row : files) bytes += ((row.second.size() + 4095) / 4096) * 4096;
        return bytes;
    }
    bool exists(const char* path) { return files.count(path); }
    bool remove(const char* path) { return failRemove != path && files.erase(path); }
    bool mkdir(const char* path) { files[path] = {}; return true; }
    bool rename(const char* from, const char* to) {
        if (failRename || !exists(from)) return false;
        files[to] = std::move(files[from]);
        remove(from);
        replaced = to;
        return true;
    }
    File open(const char* path, const char* mode) {
        if (*mode == 'w') {
            files[path].clear();
            return File{&files[path]};
        }
        if (failedReads && replaced == path) {
            --failedReads;
            return {};
        }
        return exists(path) ? File{&files[path]} : File{};
    }
};
inline RamFiles LittleFS;
