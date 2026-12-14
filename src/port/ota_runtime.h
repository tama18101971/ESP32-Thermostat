#pragma once

#include "target.h"
#include "ota/trial.h"

#include <stddef.h>
#include <stdint.h>
#if defined(TH_PLATFORM_ESP32)
#define TH_RELIABLE_OTA 1
#include <mbedtls/sha256.h>
#include <mutex>
#else
#define TH_RELIABLE_OTA 0
#endif

namespace port {

class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    bool begin();
    bool add(const void* bytes, size_t size);
    bool finish(uint8_t digest[32]);

private:
#if defined(TH_PLATFORM_ESP32)
    mbedtls_sha256_context context_;
#endif
};

#if defined(TH_PLATFORM_ESP32)
using OtaMutex = std::mutex;
#else
class OtaMutex {
public:
    void lock() {}
    bool try_lock() { return true; }
    void unlock() {}
};
#endif

class OtaLock {
public:
    explicit OtaLock(OtaMutex& mutex, bool tryOnly = false)
        : mutex_(mutex), locked_(tryOnly ? mutex_.try_lock() : (mutex_.lock(), true)) {}
    ~OtaLock() { if (locked_) mutex_.unlock(); }
    explicit operator bool() const { return locked_; }
    OtaLock(const OtaLock&) = delete;
    OtaLock& operator=(const OtaLock&) = delete;

private:
    OtaMutex& mutex_;
    bool locked_;
};

struct ImageInfo {
    uint32_t address;
    uint32_t size;
    const char* state;
    char build[17];
};

struct TrialTicket {
    uint8_t build[32];
    uint8_t uiDigest[32];
    uint32_t targetAddress;
    bool recoveryOnly;
};

th::ota::BootState otaBootState();
ImageInfo otaRunningImage();
ImageInfo otaOtherImage();
bool otaLayoutMatches();
constexpr size_t kOtaImagePrefix = 328;
bool otaImageHeaderMatches(const uint8_t* header, size_t length,
                           uint16_t apiMin, uint16_t apiMax, uint8_t build[32]);
bool otaWatchdogStart();
void otaWatchdogFeed();
void otaWatchdogStop();
bool otaRequestRollback();
bool otaSaveTrialTicket(const TrialTicket& ticket);
bool otaReadTrialTicket(TrialTicket& ticket);
bool otaStartHttpProbe(bool recovery, bool (*verifyFiles)() = nullptr, void (*onHealthy)() = nullptr);
bool otaHttpProbeFinished();
bool otaHttpProbeHealthy(uint32_t now);

} // namespace port
