/**
 * sys.cpp — реализация sys.h.
 *
 * Различие платформ здесь настоящее: на ESP8266 функции живут в объекте ESP
 * (класс Esp), на ESP32 — свободные функции ESP-IDF с другими именами.
 * Отсюда #if, и отсюда же необходимость самого слоя: без него эти имена
 * разошлись бы по main.cpp, api.cpp и web.cpp.
 */
#include "sys.h"
#include "target.h"
#include "config.h"
#include "log.h"

#if defined(TH_PLATFORM_ESP8266)
#  include <ESP8266WiFi.h>
#else
#  include <esp_system.h>
#  include <esp_heap_caps.h>
#  include <esp32-hal.h>
#  include <mutex>
#  include <math.h>
#endif
#if defined(TH_PLATFORM_ESP32)
#  include <nvs.h>
#endif
#if TH_FREEZE_PROTECT
#  include <atomic>
#  if defined(CONFIG_IDF_TARGET_ESP32C3)
#    include <driver/temp_sensor.h>
#  elif !defined(CONFIG_IDF_TARGET_ESP32)
#    error "FREEZE requires ESP32 or ESP32-C3"
#  endif
#endif

namespace port {

#if defined(TH_PLATFORM_ESP32)
namespace {
constexpr char freezeNamespace[] = "th_freeze";
constexpr char freezeKey[] = "cal";
}
#endif

bool sysClearFreezeOffset() {
#if defined(TH_PLATFORM_ESP32)
    nvs_handle_t handle;
    esp_err_t err = nvs_open(freezeNamespace, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    if (err != ESP_OK) return false;
    nvs_close(handle);
    if (nvs_open(freezeNamespace, NVS_READWRITE, &handle) != ESP_OK) return false;
    err = nvs_erase_key(handle, freezeKey);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
#else
    return true;
#endif
}

#if TH_FREEZE_PROTECT
namespace {
std::atomic<int32_t> chipTempCentiC{INT32_MIN};
struct FreezeOffsetRecord {
    uint16_t version;
    int16_t centiC;
};
constexpr uint16_t freezeRecordVersion = 1;
static_assert(sizeof(FreezeOffsetRecord) == 4, "freeze NVS record layout");
}

int32_t sysSampleChipTempCentiC() {
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    const temp_sensor_config_t config = TSENS_CONFIG_DEFAULT();
    int32_t sample = INT32_MIN;
    if (temp_sensor_set_config(config) == ESP_OK && temp_sensor_start() == ESP_OK) {
        float c = NAN;
        const esp_err_t read = temp_sensor_read_celsius(&c);
        const esp_err_t stop = temp_sensor_stop();
        if (read == ESP_OK && stop == ESP_OK && c >= -10.0f && c <= 80.0f) {
            sample = static_cast<int32_t>(lroundf(c * 100.0f));
        }
    }
#else
    // Используем то же чтение Arduino, что и в системном статусе ESP32.
    const float c = temperatureRead();
    const int32_t sample = isfinite(c) ? static_cast<int32_t>(lroundf(c * 100.0f)) : INT32_MIN;
#endif
    chipTempCentiC.store(sample);
    return sample;
}

int32_t sysLoadFreezeOffset() {
    nvs_handle_t handle;
    if (nvs_open(freezeNamespace, NVS_READONLY, &handle) != ESP_OK) return INT32_MIN;
    FreezeOffsetRecord record{};
    size_t size = sizeof(record);
    const esp_err_t err = nvs_get_blob(handle, freezeKey, &record, &size);
    nvs_close(handle);
    if (err != ESP_OK || size != sizeof(record) || record.version != freezeRecordVersion) {
        return INT32_MIN;
    }
    return record.centiC;
}

bool sysSaveFreezeOffset(int16_t centiC) {
    nvs_handle_t handle;
    if (nvs_open(freezeNamespace, NVS_READWRITE, &handle) != ESP_OK) return false;
    const FreezeOffsetRecord record{freezeRecordVersion, centiC};
    esp_err_t err = nvs_set_blob(handle, freezeKey, &record, sizeof(record));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK;
}
#endif

#if defined(TH_PLATFORM_ESP8266)

uint32_t sysFreeHeap() { return ESP.getFreeHeap(); }
uint32_t sysMaxFreeBlock() { return ESP.getMaxFreeBlockSize(); }

bool sysChipTempC(float& /*outC*/) {
    // У ESP8266 внутреннего температурного сенсора нет: поле честно
    // отсутствует в /api/status, симулировать его нечем.
    return false;
}

void     sysRestart()  { ESP.restart(); }

bool sysRestartSafeFromHandler() {
    // [BUG-056] Обработчик web-слоя выполняется в loop(), send() ядра
    // синхронный — ответ уже вылит в сокет к моменту возврата.
    return true;
}

const char* sysPlatformName() { return "esp8266"; }

const char* sysResetReason() {
    // Коды rst cause — из SDK (user_interface.h). Токены те же, что на ESP32:
    // событие boot публикует их в одном словаре независимо от платформы.
    const rst_info* ri = ESP.getResetInfoPtr();
    switch (ri ? (int)ri->reason : -1) {
        case REASON_DEFAULT_RST:      return "power_on";
        case REASON_EXT_SYS_RST:      return "external";
        case REASON_SOFT_RESTART:     return "software_restart";
        case REASON_WDT_RST:          return "hardware_watchdog";
        case REASON_SOFT_WDT_RST:     return "software_watchdog";
        case REASON_EXCEPTION_RST:    return "exception";
        case REASON_DEEP_SLEEP_AWAKE: return "deep_sleep";
        default:                      return "unknown";
    }
}

// Взаимное исключение — пустышка: на ESP8266 писатель и читатель очереди команд
// один и тот же поток (loop()). См. sys.h.
void lockAcquire() {}
void lockRelease() {}

// [AUD-030] Аварийный резерв кучи. Состояние живёт здесь, в порте, потому что
// сам механизм платформенный: getMaxFreeBlockSize() существует только у
// ESP8266, и вся политика «куче плохо» (см. sys.h) описывает именно его
// ограниченную кучу.
static uint8_t* s_heapReserve   = nullptr;
static bool     s_reserveHeld   = false;
static bool     s_heapEmergency = false;
static uint32_t s_reserveLostMs = 0;

bool heapLow() {
    return ESP.getFreeHeap() < TH_HTTP_STREAM_HEAP_FLOOR ||
           ESP.getMaxFreeBlockSize() < TH_HEAP_MIN_BLOCK;
}

bool heapCritical() { return s_heapEmergency; }

void heapGuardBegin() {
    s_heapReserve = (uint8_t*)malloc(TH_HEAP_RESERVE_BYTES);
    s_reserveHeld = (s_heapReserve != nullptr);
    if (!s_reserveHeld) {
        LOG_W("HEAP", "heap reserve: failed to allocate %u bytes at boot",
              (unsigned)TH_HEAP_RESERVE_BYTES);
    }
}

void heapGuardRelease() {
    // [BUG-064] Отдача резерва по запросу (приём образа OTA). Отличие от
    // аварийной отдачи в heapGuardTick(): emergency НЕ защёлкивается — здесь
    // нет провала, есть сознательный обмен страховки на запас приёму.
    // Взвод — штатный re-arm: !s_reserveHeld + s_reserveLostMs дают ему
    // сработать после TH_HEAP_REARM_MS.
    if (!s_reserveHeld) return;
    free(s_heapReserve);
    s_heapReserve   = nullptr;
    s_reserveHeld   = false;
    s_reserveLostMs = millis();
    LOG_W("HEAP", "heap reserve: %u bytes released (free=%u B) - on demand",
          (unsigned)TH_HEAP_RESERVE_BYTES, (unsigned)ESP.getFreeHeap());
}

void heapGuardTick() {
    const uint32_t freeNow = ESP.getFreeHeap();
    if (freeNow < TH_HEAP_CRITICAL) {
        // [AUD-030] Аварийный провал: отдаём резерв (один раз) и защёлкиваем
        // признак emergency — по нему web-слой обрывает активный поток и
        // сбрасывает зависших WS-клиентов, возвращая их очереди TCP TX куче.
        // Стенд steal-4288 (07.10) доказал: одного резерва мало, когда дефицит
        // структурный, — minBlock упал до 280 Б и через 9 с после отдачи
        // резерва, и blob всё равно получил NULL. Отсчёт re-arm идёт от
        // ПОСЛЕДНЕГО провала, а не от первого.
        s_heapEmergency = true;
        s_reserveLostMs = millis();
        if (s_reserveHeld) {
            free(s_heapReserve);
            s_heapReserve   = nullptr;
            s_reserveHeld   = false;
            LOG_W("HEAP",
                  "heap reserve: %u bytes released (free=%u B) - emergency cushion given back",
                  (unsigned)TH_HEAP_RESERVE_BYTES, (unsigned)freeNow);
        }
        return;
    }
    // Выход из аварии и повторное взведение резерва: куча держится выше
    // RESUME непрерывно REARM_MS. Гистерезис встроен порогом
    // TH_HTTP_STREAM_HEAP_RESUME (выше рабочего пола), и сразу после отдачи
    // куча обычно ниже него.
    if ((s_heapEmergency || !s_reserveHeld) &&
        freeNow >= TH_HTTP_STREAM_HEAP_RESUME &&
        (uint32_t)(millis() - s_reserveLostMs) >= TH_HEAP_REARM_MS) {
        s_heapEmergency = false;
        if (!s_reserveHeld) {
            uint8_t* p = (uint8_t*)malloc(TH_HEAP_RESERVE_BYTES);
            if (p) {
                s_heapReserve = p;
                s_reserveHeld = true;
                LOG_I("HEAP", "heap reserve: re-armed (%u bytes, free=%u B)",
                      (unsigned)TH_HEAP_RESERVE_BYTES, (unsigned)freeNow);
            } else {
                // Куча ещё не позволила — повтор через TH_HEAP_REARM_MS.
                s_reserveLostMs = millis();
                LOG_W("HEAP", "heap reserve: re-arm failed (free=%u B), will retry",
                      (unsigned)freeNow);
            }
        }
    }
}

#else  // ESP32 / ESP32-C3

uint32_t sysFreeHeap() { return (uint32_t)esp_get_free_heap_size(); }
uint32_t sysMaxFreeBlock() { return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT); }

bool sysChipTempC(float& outC) {
#if TH_FREEZE_PROTECT
    const int32_t centi = chipTempCentiC.load();
    if (centi == INT32_MIN) return false;
    outC = centi / 100.0f;
#else
    // temperatureRead() — Arduino-обёртка над TSEN: на ESP32-C3 калиброванный
    // сенсор (±~1 °C), на классическом ESP32 — сырой, годится для трендов.
    // NaN означает «драйвер сенсора недоступен» — тогда и поле не отдаём.
    const float t = temperatureRead();
    if (isnan(t)) return false;
    outC = t;
#endif
    return true;
}

void     sysRestart()  { esp_restart(); }

bool sysRestartSafeFromHandler() {
    // [BUG-056] Обработчик идёт в задаче AsyncTCP, send() только ставит
    // ответ в очередь; рестарт прямо здесь выльет неотправленный ответ.
    return false;
}

const char* sysPlatformName() { return "esp32"; }

const char* sysResetReason() {
    // Токены те же, что на ESP8266 (см. sys.h): словарь события boot един.
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   return "power_on";
        case ESP_RST_EXT:       return "external";
        case ESP_RST_SW:        return "software_restart";
        case ESP_RST_PANIC:     return "exception";
        case ESP_RST_INT_WDT:   return "interrupt_watchdog";
        case ESP_RST_TASK_WDT:  return "task_watchdog";
        case ESP_RST_WDT:       return "other_watchdog";
        case ESP_RST_DEEPSLEEP: return "deep_sleep";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_SDIO:      return "sdio";
        default:                return "unknown";
    }
}

// Взаимное исключение: настоящий мьютекс. loop() (задача Arduino) и MQTT-колбэк
// (тоже loop) с одной стороны, задача AsyncTCP (HTTP-обработчики) — с другой.
// См. sys.h.
namespace { std::mutex s_queueLock; }
void lockAcquire() { s_queueLock.lock(); }
void lockRelease() { s_queueLock.unlock(); }

// [AUD-030] На ESP32 механизм не нужен (см. sys.h): кучи ~150 КБ, порог
// недостижим, закрытый blob'а крэш не воспроизводится. Пустые заглушки.
bool heapLow() { return false; }
bool heapCritical() { return false; }
void heapGuardBegin() {}
void heapGuardTick() {}
void heapGuardRelease() {}

#endif

} // namespace port
