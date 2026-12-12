/**
 * board.cpp — реализация board.h.
 *
 * Файл существует один на обе платформы: он выбирает список страпингов и
 * уровни из макросов, которые задаёт сборка (platformio.ini), и вызывает
 * Arduino-примитивы, которые одинаковы на ESP8266 и ESP32. Различия между
 * платформами сведены к двум #include и одному списку пинов — то есть ровно
 * туда, где их видно.
 *
 * ПОЧЕМУ ЗДЕСЬ #if, А НЕ ДВЕ РЕАЛИЗАЦИИ. Дублировать функции ради двух строк
 * #include смысла нет: реализация совпадает целиком, различается только набор
 * страпингов. Настоящее различие платформ (флеш, Wi-Fi, HTTP, время, I2C)
 * находится в других файлах src/port/ — там интерфейсы действительно разные.
 */
#include "board.h"
#include "target.h"

#include <Arduino.h>
#include <Ticker.h>
#include <atomic>

#if defined(TH_PLATFORM_ESP8266)
#  include <ESP8266WiFi.h>
#else
#  include <WiFi.h>
#  include <esp_mac.h>
#  include <esp_err.h>
#  include <freertos/FreeRTOS.h>
#endif

namespace port {
// Электрические уровни. Макросы задаёт сборка; на ESP8266 оба значения
// совпадают с прежним жёстко зашитым поведением, поэтому поведение платы
// не изменилось.
#if TH_RELAY_ACTIVE_LOW
#  define TH_RELAY_ON_LEVEL  LOW
#  define TH_RELAY_OFF_LEVEL HIGH
#else
#  define TH_RELAY_ON_LEVEL  HIGH
#  define TH_RELAY_OFF_LEVEL LOW
#endif

#if TH_STATUS_LED_ACTIVE_LOW
#  define TH_LED_ON_LEVEL  LOW
#  define TH_LED_OFF_LEVEL HIGH
#else
#  define TH_LED_ON_LEVEL  HIGH
#  define TH_LED_OFF_LEVEL LOW
#endif

void boardInit() {
    // ШАГ 0 БЕЗОПАСНОСТИ: реле выключено, ДО всего остального.
    // Это единственное место, где пин реле пишется напрямую: Thermostat ещё
    // не существует. Сразу после этого его relay_ тоже выставляется в false
    // в Thermostat::begin(), так что состояния согласованы.
    digitalWrite(TH_RELAY_PIN, TH_RELAY_OFF_LEVEL);
    pinMode(TH_RELAY_PIN, OUTPUT);
#if defined(TH_RELAY2_PIN) && TH_RELAY2_PIN >= 0
    // Зеркало реле (второй котёл): гасим тем же «ШАГ 0», что и основной пин.
    digitalWrite(TH_RELAY2_PIN, TH_RELAY_OFF_LEVEL);
    pinMode(TH_RELAY2_PIN, OUTPUT);
#endif

#if TH_STATUS_LED_USE
    pinMode(TH_STATUS_LED_PIN, OUTPUT);
    // Светодиод гасим, а не зажигаем: на ESP8266 GPIO2 должен быть LOW при
    // загрузке, и «погашен» для активного низкого светодиода это LOW.
    // При активном высоком светодиоде уровень берётся из сборки.
    digitalWrite(TH_STATUS_LED_PIN, TH_LED_OFF_LEVEL);
#endif
}

namespace {
Ticker relayWatchdog;
std::atomic<uint32_t> relayHeartbeatMs{0};
std::atomic<bool> relayWatchdogTripped{false};
bool relayInhibited = false;
#if defined(TH_PLATFORM_ESP32)
portMUX_TYPE relayMux = portMUX_INITIALIZER_UNLOCKED;
void relayLock()   { portENTER_CRITICAL(&relayMux); }
void relayUnlock() { portEXIT_CRITICAL(&relayMux); }
#else
void relayLock()   { noInterrupts(); }
void relayUnlock() { interrupts(); }
#endif
}

bool boardRelayWatchdogTripped() {
    return relayWatchdogTripped.load();
}

void boardFeedRelayWatchdog() {
    relayHeartbeatMs.store(millis());
}

static void writeRelay(bool on) {
    digitalWrite(TH_RELAY_PIN, on ? TH_RELAY_ON_LEVEL : TH_RELAY_OFF_LEVEL);
#if defined(TH_RELAY2_PIN) && TH_RELAY2_PIN >= 0
    // Зеркало реле (второй котёл): тот же уровень, что и основной пин.
    digitalWrite(TH_RELAY2_PIN, on ? TH_RELAY_ON_LEVEL : TH_RELAY_OFF_LEVEL);
#endif
}

bool boardSetRelay(bool on) {
    relayLock();
    const bool allowed = !on || (!relayInhibited && !boardRelayWatchdogTripped());
    writeRelay(on && allowed);
    relayUnlock();
    return allowed;
}

void boardSetRelayInhibited(bool inhibited) {
    relayLock();
    relayInhibited = inhibited;
    if (inhibited || boardRelayWatchdogTripped()) writeRelay(false);
    relayUnlock();
}

void boardArmRelayWatchdog(uint32_t timeoutMs) {
    boardFeedRelayWatchdog();
    relayWatchdog.attach_ms(100, +[](uint32_t timeout) {
        const uint32_t last = relayHeartbeatMs.load();
        if ((uint32_t)(millis() - last) < timeout) return;
        relayWatchdogTripped.store(true);
        boardSetRelay(false);
        ESP.restart();
    }, timeoutMs);
}

void boardSetLed(bool on) {
#if TH_STATUS_LED_USE
    digitalWrite(TH_STATUS_LED_PIN, on ? TH_LED_ON_LEVEL : TH_LED_OFF_LEVEL);
#else
    (void)on;
#endif
}

void boardChipId(uint8_t out[4]) {
    // Старшие байты обнуляются всегда: на ESP32 идентификатор 24-битный, и
    // оставшийся байт не должен зависеть от того, что лежало в стеке.
    // Генератор токена подмешивает все четыре байта в FNV-1a, поэтому
    // неопределённый старший байт сделал бы секрет невоспроизводимым между
    // двумя загрузками одного и того же устройства.
    out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 0;

#if defined(TH_PLATFORM_ESP8266)
    const uint32_t id = ESP.getChipId();
    out[0] = (uint8_t)( id         & 0xFF);
    out[1] = (uint8_t)((id >>  8)   & 0xFF);
    out[2] = (uint8_t)((id >> 16)   & 0xFF);
    out[3] = (uint8_t)((id >> 24)   & 0xFF);
#else
    // На ESP32 отдельного «chip ID» нет; идентификатором микросхемы служит
    // MAC-адрес, а ESP.getChipId() на ESP8266 — это и есть его младшие
    // 3 байта. Берём efuse-MAC того же интерфейса Wi-Fi STA, чтобы значение
    // оставалось тем же смыслом, а не случайными байтами из другой подсистемы.
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        out[0] = mac[0];
        out[1] = mac[1];
        out[2] = mac[2];
        out[3] = mac[3];
    }
#endif
}

} // namespace port
