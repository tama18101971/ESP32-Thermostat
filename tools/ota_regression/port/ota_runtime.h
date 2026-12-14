#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <cassert>

#define TH_RELIABLE_OTA 1

namespace port {

// Exercise real SHA-256 using Windows CNG instead of the embedded mbedTLS port.
class Sha256 {
public:
    Sha256() {
        assert(BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0);
    }
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    ~Sha256() {
        if (hash_) BCryptDestroyHash(hash_);
        BCryptCloseAlgorithmProvider(alg_, 0);
    }

    bool begin() {
        if (hash_) BCryptDestroyHash(hash_);
        hash_ = nullptr;
        return BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, 0) == 0;
    }
    bool add(const void* src, size_t len) {
        auto bytes = static_cast<const uint8_t*>(src);
        return BCryptHashData(hash_, const_cast<uint8_t*>(bytes), static_cast<ULONG>(len), 0) == 0;
    }
    bool finish(uint8_t out[32]) { return BCryptFinishHash(hash_, out, 32, 0) == 0; }

private:
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};

} // namespace port
