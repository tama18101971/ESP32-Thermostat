/**
 * main.cpp — ESP8266 Wi-Fi термостат.
 *
 * Портировано с Arduino Uno (Thermostat v2.b8) БЕЗ изменения математики
 * регулирования. См. README.md, раздел «Анализ оригинала».
 *
 * ===========================================================================
 *  ДВА НЕЗАВИСИМЫХ УРОВНЯ  [SPEC §21]
 * ===========================================================================
 *
 *   LEVEL 1 — THERMOSTAT CORE (не зависит от Wi-Fi)
 *       temperature -> Median3 -> Kalman -> GyverRelay -> реле
 *       cycle history, SENSOR_BACKUP, SAFE MODE, safety
 *       Вызывается ПЕРВЫМ в loop() и не блокируется ничем.
 *
 *   LEVEL 2 — USER INTERFACE (может полностью исчезнуть)
 *       Wi-Fi, HTTP, WebSocket, REST API, Web UI
 *       Вызывается ПОСЛЕ ядра; обращается к ядру только через Thermostat API.
 *
 *  Ни в setup(), ни в loop() нет бесконечных ожиданий и длительных delay().
 *  Даже если Wi-Fi не поднимется, LEVEL 1 продолжает управлять отоплением.
 */

#include <Arduino.h>

#include "config.h"
#include "log.h"

#include "safety/safety.h"
#include "storage/storage.h"
#include "settings/settings.h"
#include "history/history.h"
#include "temperature/temperature.h"
#include "thermostat/thermostat.h"
#include "thermostat/api.h"
#include "web/web.h"

// ---------------------------------------------------------------------------
//  Диагностика
// ---------------------------------------------------------------------------
static uint32_t s_heartbeatMs = 0;

static void printBanner() {
    Serial.println();
    Serial.println(F("================================================="));
    Serial.println(F("THERMOSTAT START"));
    Serial.print(F("Firmware: "));  Serial.println(TH_FIRMWARE_VERSION);
    Serial.print(F("Device: "));    Serial.println(TH_DEVICE_MODEL);
    Serial.println(F("================================================="));
}

static void heartbeat(uint32_t nowMs) {
    if (TH_SERIAL_HEARTBEAT_MS == 0) return;
    if ((uint32_t)(nowMs - s_heartbeatMs) < TH_SERIAL_HEARTBEAT_MS) return;
    s_heartbeatMs = nowMs;

    const th::Thermostat& t = th::thermostat();
    logPrint(tlog::LVL_INFO, "[HB] mode=%s relay=%s temp=%.2f filtered=%.2f cycle=%us heap=%u wifi=%s",
             th::thermostatModeName(t.mode()),
             t.relayState() ? "ON" : "OFF",
             (double)t.measured(), (double)t.filtered(),
             (unsigned)t.currentCycleSeconds(),
             (unsigned)ESP.getFreeHeap(),
             th::web::wifiConnected() ? "up" : "down");
}

// ---------------------------------------------------------------------------
//  setup()
// ---------------------------------------------------------------------------
void setup() {
    // --- Диагностика (ограниченное ожидание, не блокирует термостат) ---
    tlog::begin();
    printBanner();

    // --- ШАГ 0. БЕЗОПАСНОСТЬ: реле ВЫКЛЮЧЕНО до всего остального ---
    th::safety::begin();

    // --- LEVEL 1: ядро ---
    th::storage().begin();
    th::settings().begin();
    th::cycleHistory().begin();
    th::graphHistory().begin();

    const uint32_t now = millis();
    th::thermostat().begin(now);
    th::api().begin();

    logPrint(tlog::LVL_INFO, "Setpoint: %.2f", (double)th::settings().setpoint());
    logPrint(tlog::LVL_INFO, "Hysteresis: %.2f", (double)th::settings().hysteresis());
    logPrint(tlog::LVL_INFO, "K: %.2f", (double)th::settings().k());
    logPrint(tlog::LVL_INFO, "Mode: %s", th::thermostatModeName(th::thermostat().mode()));

    // --- LEVEL 2: интерфейс (не блокирует, может не подняться) ---
    th::web::begin();

    s_heartbeatMs = millis();
}

// ---------------------------------------------------------------------------
//  loop()
// ---------------------------------------------------------------------------
void loop() {
    const uint32_t now = millis();

    // 0) Отметка живости главного цикла.
    th::safety::feed();

    // 1) LEVEL 1 — ЯДРО. Всегда первым, всегда без блокировок.
    th::thermostat().update(now);

    // 2) Отложенные записи в Flash (debounce 5 с, циклы — по факту).
    th::settings().tick(now);
    th::cycleHistory().tick(now);
    // Закрытие часа и запись страницы агрегатов графика: 1 запись в Flash
    // на 18 часов, износ пренебрежимо мал [SPEC §13, §17].
    th::graphHistory().tick(now);

    // 3) Отложенные опасные операции (reboot / factory reset).
    th::api().service();

    // 4) LEVEL 2 — интерфейс.
    th::web::loop();

    // 5) Контроль живости и диагностика.
    th::safety::tick();
    heartbeat(now);

    yield();
}
