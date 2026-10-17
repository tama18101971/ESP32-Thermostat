/**
 * port/ble.cpp — драйвер BLE-скана на NimBLE.
 *
 * Реализация есть только для ESP32/C3 при TH_BLE_USE=1. На ESP8266 и при
 * выключенном рычаге — пустышки: прошивка ESP8266 не тянет BLE-заголовки и не
 * расходует на них Flash.
 *
 * ПОЧЕМУ NIMBLE, А НЕ ШТАТНЫЙ BLUEDROID. Замер 17.10.2026 (минимальная
 * прошивка, тот же framework): Bluedroid добавляет ~770 КБ Flash и 84 КБ кучи
 * (ESP32) / 60 КБ (C3) — полная прошивка 1.82 МБ не влезает в раздел 1.125 МБ,
 * а куча падает ниже TH_HEAP_LOW_WARN. NimBLE добавляет ~230 КБ Flash и
 * 19 КБ кучи (ESP32) / 49 КБ (C3), init 269/38 мс. Этого достаточно, чтобы
 * фича жила на тех же платах.
 *
 * Контракт тот же, что был у Bluedroid-версии: колбэк скана работает в задаче
 * стека, поэтому он НЕ разбирает пакеты и не трогает состояние — копирует
 * адрес, тип адреса, RSSI и до 31 Б рекламы в очередь FreeRTOS. Разбор делает
 * loop() через blePopAdv().
 */
#include "port/ble.h"
#include "log.h"

#if TH_BLE_USE && defined(TH_PLATFORM_ESP32)

#include <Arduino.h>
#include <string.h>
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

namespace port {

namespace {

QueueHandle_t s_queue = nullptr;
NimBLEScan*  s_scan = nullptr;
bool         s_available = false;
uint32_t     s_initMs = 0;
volatile bool s_sessionDone = true;
uint32_t     s_dropped = 0;

class ScanCallback : public NimBLEScanCallbacks {
public:
    void onResult(const NimBLEAdvertisedDevice* dev) override {
        if (!s_queue || !dev) return;
        BleAdv a;
        memset(&a, 0, sizeof(a));
        // NimBLE хранит адрес в LSB-first (ble_addr_t.val), а ble_atc.h ждёт
        // канон MSB-first, как на этикетке датчика. Без разворота Custom-пакет
        // (в нём MAC лежит LSB-first и парсер его разворачивает) не совпадал
        // с адресом рекламы: на стенде 17.10.2026 датчик 02:00:00:00:00:03
        // приходил как 03:00:00:00:00:02 и отбраковывался kMacMismatch.
        const uint8_t* raw = dev->getAddress().getVal();
        if (raw) {
            for (uint8_t i = 0; i < 6; i++) a.mac[i] = raw[5 - i];
        }
        a.addrType = dev->getAddressType();
        a.rssi     = dev->getRSSI();
        const std::vector<uint8_t>& payload = dev->getPayload();
        size_t n = payload.size();
        if (n > sizeof(a.data)) n = sizeof(a.data);
        a.len = (uint8_t)n;
        if (n) memcpy(a.data, payload.data(), n);

        // Не блокировать задачу стека ни при каких обстоятельствах: полная
        // очередь — это счётчик потерь, а не ожидание.
        if (xQueueSend(s_queue, &a, 0) != pdTRUE) s_dropped++;
    }

    void onScanEnd(const NimBLEScanResults&, int) override {
        s_sessionDone = true;
    }
};

ScanCallback s_cb;

} // namespace

bool bleBegin() {
    if (s_available) return true;
    if (NimBLEDevice::isInitialized()) {
        s_available = true;
        return true;
    }

    const uint32_t t0 = millis();
    const bool ok = NimBLEDevice::init("Thermostat");
    s_initMs = (uint32_t)(millis() - t0);

    if (!ok || !NimBLEDevice::isInitialized()) {
        LOG_E("BLE", "NimBLE init failed after %u ms", (unsigned)s_initMs);
        return false;
    }

    s_queue = xQueueCreate(TH_BLE_QUEUE_LEN, sizeof(BleAdv));
    if (!s_queue) {
        LOG_E("BLE", "queue allocation failed (%u entries)", (unsigned)TH_BLE_QUEUE_LEN);
        return false;
    }

    s_scan = NimBLEDevice::getScan();
    if (!s_scan) {
        LOG_E("BLE", "scan object unavailable");
        return false;
    }

    // Пассивный скан: датчик рекламирует сам, активный запрос не нужен.
    // wantDuplicates=true обязателен: нам нужен КАЖДЫЙ пакет — по нему видно,
    // что счётчик измерения не менялся.
    s_scan->setActiveScan(false);
    s_scan->setInterval(TH_BLE_SCAN_INTERVAL_MS);
    s_scan->setWindow(TH_BLE_SCAN_WINDOW_MS);
    // Результаты скана не хранятся: каждую рекламу сразу забирает колбэк в
    // очередь. Иначе NimBLE копит до 255 объектов устройств — это ~15 КБ
    // кучи на ровном месте (замер .106: 108 888 -> 93 752 при старте скана).
    s_scan->setMaxResults(0);
    NimBLEDevice::setScanDuplicateCacheSize(10);
    s_scan->setScanCallbacks(&s_cb, true);

    s_available = true;
    LOG_I("BLE", "NimBLE init ok in %u ms, heap %u B", (unsigned)s_initMs,
          (unsigned)ESP.getFreeHeap());
    return true;
}

bool bleAvailable() { return s_available; }

uint32_t bleInitMs() { return s_initMs; }

bool bleStartScan(uint32_t durationMs) {
    if (!s_available || !s_scan) return false;
    s_sessionDone = false;
    const bool ok = s_scan->start(durationMs, false, true);
    if (!ok) {
        s_sessionDone = true;
        LOG_W("BLE", "scan start failed");
    }
    return ok;
}

void bleStopScan() {
    if (s_scan) s_scan->stop();
    s_sessionDone = true;
}

bool bleSessionDone() { return s_sessionDone; }

bool blePopAdv(BleAdv& out) {
    if (!s_queue) return false;
    return xQueueReceive(s_queue, &out, 0) == pdTRUE;
}

uint32_t bleDropped() { return s_dropped; }

} // namespace port

#else  // !TH_BLE_USE || !ESP32

namespace port {

bool     bleBegin()                 { return false; }
bool     bleAvailable()             { return false; }
uint32_t bleInitMs()                { return 0; }
bool     bleStartScan(uint32_t)     { return false; }
void     bleStopScan()              {}
bool     bleSessionDone()           { return true; }
bool     blePopAdv(BleAdv&)         { return false; }
uint32_t bleDropped()               { return 0; }

} // namespace port

#endif
