#include "ota_runtime.h"

#if defined(TH_PLATFORM_ESP32)
#include <Arduino.h>
#include <WiFiClient.h>
#include <esp_app_format.h>
#include <esp_ota_ops.h>
#include <esp_task_wdt.h>
#include <nvs.h>

#include "atomic.h"
#include "config.h"
#include "ota/ui_format.h"
#include "ota/probe.h"

struct FirmwareDescriptor {
    char magic[8];
    char profile[24];
    uint16_t layout;
    uint16_t apiMin;
    uint16_t apiMax;
    uint16_t reserved;
    char versionTag[4];
    char version[16];
};

// IDF places this section immediately after esp_app_desc_t in the image.
extern "C" const FirmwareDescriptor th_ota_descriptor __attribute__((section(".rodata_custom_desc"), used)) = {
    "THOTA01", TH_TARGET_NAME, TH_FLASH_LAYOUT_ID, th::ota::kHttpApi, th::ota::kHttpApi, 0,
    {'T','H','V','1'}, TH_FIRMWARE_VERSION
};

namespace {

constexpr uint32_t kAppSize = 0x180000;
constexpr uint32_t kAppA = 0x10000;
constexpr uint32_t kAppB = 0x190000;
constexpr char kTicketNamespace[] = "th_ota";
constexpr char kTicketKey[] = "trial1";
port::Atomic<uint32_t> probeSuccessMs{0};
port::Atomic<bool> probeRunning{false};

const char* imageState(const esp_partition_t* partition) {
    if (!partition) return "missing";
    esp_ota_img_states_t state;
    const auto result = esp_ota_get_state_partition(partition, &state);
    if (result == ESP_ERR_NOT_FOUND) return "untracked";
    if (result != ESP_OK) return "read_error";
    switch (state) {
        case ESP_OTA_IMG_NEW: return "new";
        case ESP_OTA_IMG_PENDING_VERIFY: return "pending";
        case ESP_OTA_IMG_VALID: return "valid";
        case ESP_OTA_IMG_INVALID: return "invalid";
        case ESP_OTA_IMG_ABORTED: return "aborted";
        default: return "undefined";
    }
}

port::ImageInfo imageInfo(const esp_partition_t* partition) {
    port::ImageInfo info{};
    info.state = imageState(partition);
    if (!partition) return info;
    info.address = partition->address;
    info.size = partition->size;
    uint8_t magic = 0;
    if (esp_partition_read(partition, 0, &magic, sizeof(magic)) != ESP_OK) {
        info.state = "read_error";
        return info;
    }
    if (magic != ESP_IMAGE_HEADER_MAGIC) {
        info.state = "image_incomplete";
        return info;
    }
    esp_app_desc_t desc{};
    if (esp_ota_get_partition_description(partition, &desc) == ESP_OK) {
        for (size_t i = 0; i < 8; ++i) {
            snprintf(info.build + 2 * i, 3, "%02x", (unsigned)desc.app_elf_sha256[i]);
        }
    }
    return info;
}

bool partitionMatches(esp_partition_type_t type, esp_partition_subtype_t subtype,
                      const char* label, uint32_t address, uint32_t size) {
    const auto* part = esp_partition_find_first(type, subtype, label);
    return part && part->address == address && part->size == size;
}

struct ProbeOptions {
    bool recovery;
    bool (*verifyFiles)();
    void (*onHealthy)();
};

void httpProbe(void* context) {
    const auto options = *static_cast<const ProbeOptions*>(context);
    WiFiClient client;
    if ((!options.verifyFiles || options.verifyFiles()) &&
        client.connect(IPAddress(127, 0, 0, 1), TH_MDNS_DEFAULT_PORT, 800)) {
        client.printf("HEAD %s HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      "Accept-Encoding: gzip\r\nConnection: close\r\n\r\n",
                      options.recovery ? "/recovery" : "/index.html");
        th::ota::ProbeHeaders headers;
        size_t headerBytes = 0;
        const uint32_t started = millis();
        while (headerBytes < 2048 && millis() - started < 1500) {
            const int next = client.read();
            if (next < 0) {
                if (!client.connected()) break;
                delay(10);
                continue;
            }
            ++headerBytes;
            headers.push(static_cast<char>(next));
            if (headers.complete()) break;
        }
        probeSuccessMs.store(headers.healthy() ? millis() : 0);
    } else {
        probeSuccessMs.store(0);
    }
    client.stop();
    if (options.onHealthy && probeSuccessMs.load()) options.onHealthy();
    probeRunning.store(false);
    vTaskDelete(nullptr);
}

} // namespace
#endif

namespace port {

Sha256::Sha256() {
#if defined(TH_PLATFORM_ESP32)
    mbedtls_sha256_init(&context_);
#endif
}

Sha256::~Sha256() {
#if defined(TH_PLATFORM_ESP32)
    mbedtls_sha256_free(&context_);
#endif
}

bool Sha256::begin() {
#if defined(TH_PLATFORM_ESP32)
    return mbedtls_sha256_starts_ret(&context_, 0) == 0;
#else
    return false;
#endif
}

bool Sha256::add(const void* bytes, size_t size) {
#if defined(TH_PLATFORM_ESP32)
    return mbedtls_sha256_update_ret(&context_, static_cast<const uint8_t*>(bytes), size) == 0;
#else
    return false;
#endif
}

bool Sha256::finish(uint8_t digest[32]) {
#if defined(TH_PLATFORM_ESP32)
    return mbedtls_sha256_finish_ret(&context_, digest) == 0;
#else
    return false;
#endif
}

th::ota::BootState otaBootState() {
    using th::ota::BootState;
#if defined(TH_PLATFORM_ESP32)
    const auto* running = esp_ota_get_running_partition();
    if (!running) return BootState::Unreadable;
    esp_ota_img_states_t state;
    const auto result = esp_ota_get_state_partition(running, &state);
    if (result == ESP_ERR_NOT_FOUND) return BootState::Normal;
    if (result != ESP_OK) return BootState::Unreadable;
    if (state == ESP_OTA_IMG_PENDING_VERIFY || state == ESP_OTA_IMG_NEW) return BootState::Pending;
    if (state != ESP_OTA_IMG_VALID && state != ESP_OTA_IMG_UNDEFINED) return BootState::Unreadable;
#endif
    return BootState::Normal;
}

ImageInfo otaRunningImage() {
#if defined(TH_PLATFORM_ESP32)
    return imageInfo(esp_ota_get_running_partition());
#else
    return {0, 0, "unsupported", {}};
#endif
}

ImageInfo otaOtherImage() {
#if defined(TH_PLATFORM_ESP32)
    return imageInfo(esp_ota_get_next_update_partition(nullptr));
#else
    return {0, 0, "unsupported", {}};
#endif
}

bool otaLayoutMatches() {
#if defined(TH_PLATFORM_ESP32)
    return partitionMatches(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, "app0", kAppA, kAppSize) &&
           partitionMatches(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, "app1", kAppB, kAppSize) &&
           partitionMatches(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, "otadata", 0xe000, 0x2000) &&
           partitionMatches(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "littlefs", 0x310000, 0xe0000) &&
           partitionMatches(ESP_PARTITION_TYPE_DATA, esp_partition_subtype_t(0x40), "thnvs", 0x3f0000, 0x10000);
#else
    return false;
#endif
}

bool otaImageHeaderMatches(const uint8_t* header, size_t length,
                           uint16_t apiMin, uint16_t apiMax, uint8_t build[32]) {
#if defined(TH_PLATFORM_ESP32)
    constexpr size_t offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    constexpr size_t digestOffset = offset + offsetof(esp_app_desc_t, app_elf_sha256);
    constexpr size_t customOffset = offset + sizeof(esp_app_desc_t);
    static_assert(customOffset + offsetof(FirmwareDescriptor, versionTag) == kOtaImagePrefix, "OTA image descriptor offset");
    if (length < kOtaImagePrefix) return false;
    esp_image_header_t image{};
    uint32_t magic = 0;
    FirmwareDescriptor candidate{};
    memcpy(&image, header, sizeof(image));
    memcpy(&magic, header + offset, sizeof(magic));
    memcpy(&candidate, header + customOffset, offsetof(FirmwareDescriptor, versionTag));
    // Keep the descriptor section during link-time garbage collection.
    asm volatile("" : : "r"(&th_ota_descriptor));
    if (image.magic != ESP_IMAGE_HEADER_MAGIC || image.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID ||
        magic != ESP_APP_DESC_MAGIC_WORD || !image.hash_appended ||
        memcmp(candidate.magic, th_ota_descriptor.magic, sizeof(candidate.magic)) ||
        memcmp(candidate.profile, th_ota_descriptor.profile, sizeof(candidate.profile)) ||
        candidate.layout != TH_FLASH_LAYOUT_ID || candidate.apiMin != apiMin ||
        candidate.apiMax != apiMax || candidate.reserved != 0) return false;
    memcpy(build, header + digestOffset, 32);
    return true;
#else
    return false;
#endif
}

bool otaWatchdogStart() {
#if defined(TH_PLATFORM_ESP32) && CONFIG_ESP_TASK_WDT_PANIC
    return esp_task_wdt_add(nullptr) == ESP_OK;
#else
    return false;
#endif
}

void otaWatchdogFeed() {
#if defined(TH_PLATFORM_ESP32)
    esp_task_wdt_reset();
#endif
}

void otaWatchdogStop() {
#if defined(TH_PLATFORM_ESP32)
    esp_task_wdt_delete(nullptr);
#endif
}

bool otaRequestRollback() {
#if defined(TH_PLATFORM_ESP32)
    if (esp_ota_check_rollback_is_possible()) {
        return esp_ota_mark_app_invalid_rollback_and_reboot() == ESP_OK;
    }
#endif
    return false;
}

bool otaSaveTrialTicket(const TrialTicket& ticket) {
#if defined(TH_PLATFORM_ESP32)
    nvs_handle_t nvs;
    if (nvs_open(kTicketNamespace, NVS_READWRITE, &nvs) != ESP_OK) return false;
    const bool saved = nvs_set_blob(nvs, kTicketKey, &ticket, sizeof(ticket)) == ESP_OK &&
                       nvs_commit(nvs) == ESP_OK;
    nvs_close(nvs);
    return saved;
#else
    return false;
#endif
}

bool otaReadTrialTicket(TrialTicket& ticket) {
#if defined(TH_PLATFORM_ESP32)
    nvs_handle_t nvs;
    if (nvs_open(kTicketNamespace, NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t size = sizeof(ticket);
    const bool read = nvs_get_blob(nvs, kTicketKey, &ticket, &size) == ESP_OK && size == sizeof(ticket);
    nvs_close(nvs);
    const auto* running = esp_ota_get_running_partition();
    esp_app_desc_t desc{};
    return read && running && running->address == ticket.targetAddress &&
           esp_ota_get_partition_description(running, &desc) == ESP_OK &&
           memcmp(ticket.build, desc.app_elf_sha256, sizeof(ticket.build)) == 0;
#else
    return false;
#endif
}

bool otaStartHttpProbe(bool recovery, bool (*verifyFiles)(), void (*onHealthy)()) {
#if defined(TH_PLATFORM_ESP32)
    bool expected = false;
    if (!probeRunning.compare_exchange_strong(expected, true)) return false;
    // Only one task owns the options until it publishes probeRunning=false.
    static ProbeOptions options;
    options = {recovery, verifyFiles, onHealthy};
    if (xTaskCreate(httpProbe, "ota-http", onHealthy ? 8192 : verifyFiles ? 6144 : 4096, &options,
                    tskIDLE_PRIORITY + 1, nullptr) == pdPASS) return true;
    probeRunning.store(false);
#endif
    return false;
}

bool otaHttpProbeFinished() {
#if defined(TH_PLATFORM_ESP32)
    return !probeRunning.load();
#else
    return false;
#endif
}

bool otaHttpProbeHealthy(uint32_t now) {
#if defined(TH_PLATFORM_ESP32)
    const auto last = probeSuccessMs.load();
    return last != 0 && static_cast<int32_t>(now - last) < 12000;
#else
    return false;
#endif
}

} // namespace port
