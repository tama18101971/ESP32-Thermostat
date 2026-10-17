/**
 * test_ble_adv — разбор рекламы LYWSD03MMC (Custom/ATC), реестр и автомат
 * сессий скана. Те же заголовки, что в прошивке: проверяется не копия правил.
 */
#include <unity.h>
#include <string.h>

#include "ble/ble_atc.h"
#include "ble/ble_registry.h"
#include "ble/ble_scan_cycle.h"

using namespace th::ble;

static const uint8_t MAC[6] = {0xA4, 0xC1, 0x38, 0x5F, 0x23, 0x34};

// Custom (pvvx): 19 байт, MAC LSB-first.
static size_t buildCustom(uint8_t* out, const uint8_t mac[6], int16_t tempCenti,
                          uint16_t humCenti, uint16_t mv, uint8_t batt, uint8_t cnt) {
    size_t i = 0;
    out[i++] = 0x12; out[i++] = 0x16; out[i++] = 0x1A; out[i++] = 0x18;
    for (int b = 5; b >= 0; b--) out[i++] = mac[b];
    out[i++] = (uint8_t)(tempCenti & 0xFF);
    out[i++] = (uint8_t)((tempCenti >> 8) & 0xFF);
    out[i++] = (uint8_t)(humCenti & 0xFF);
    out[i++] = (uint8_t)((humCenti >> 8) & 0xFF);
    out[i++] = (uint8_t)(mv & 0xFF);
    out[i++] = (uint8_t)((mv >> 8) & 0xFF);
    out[i++] = batt;
    out[i++] = cnt;
    out[i++] = 0x00;
    return i;
}

// ATC (atc1441): 17 байт, MAC MSB-first, температура x0.1.
static size_t buildAtc(uint8_t* out, const uint8_t mac[6], int16_t tempTenths,
                       uint8_t hum, uint8_t batt, uint16_t mv, uint8_t cnt) {
    size_t i = 0;
    out[i++] = 0x10; out[i++] = 0x16; out[i++] = 0x1A; out[i++] = 0x18;
    for (int b = 0; b < 6; b++) out[i++] = mac[b];
    out[i++] = (uint8_t)(tempTenths & 0xFF);
    out[i++] = (uint8_t)((tempTenths >> 8) & 0xFF);
    out[i++] = hum;
    out[i++] = batt;
    out[i++] = (uint8_t)(mv & 0xFF);
    out[i++] = (uint8_t)((mv >> 8) & 0xFF);
    out[i++] = cnt;
    return i;
}

static void test_atc_custom_parse(void) {
    uint8_t adv[31];
    const size_t n = buildCustom(adv, MAC, 2134, 4512, 2950, 87, 7);
    TEST_ASSERT_EQUAL_UINT(19, n);

    AtcReading r;
    TEST_ASSERT_EQUAL(ParseStatus::kOk, parseAtc(adv, n, MAC, r));
    TEST_ASSERT_EQUAL(AtcFormat::kCustom, r.format);
    TEST_ASSERT_TRUE(macEqual(r.mac, MAC));
    TEST_ASSERT_EQUAL_INT16(2134, r.tempCenti);
    TEST_ASSERT_EQUAL_UINT16(4512, r.humidityCenti);
    TEST_ASSERT_EQUAL_UINT16(2950, r.voltageMv);
    TEST_ASSERT_EQUAL_UINT8(87, r.battery);
    TEST_ASSERT_EQUAL_UINT8(7, r.counter);
}

static void test_atc_atc1441_parse(void) {
    uint8_t adv[31];
    const size_t n = buildAtc(adv, MAC, 235, 60, 91, 3010, 3);
    TEST_ASSERT_EQUAL_UINT(17, n);

    AtcReading r;
    TEST_ASSERT_EQUAL(ParseStatus::kOk, parseAtc(adv, n, MAC, r));
    TEST_ASSERT_EQUAL(AtcFormat::kAtc, r.format);
    TEST_ASSERT_TRUE(macEqual(r.mac, MAC));
    TEST_ASSERT_EQUAL_INT16(2350, r.tempCenti);
    TEST_ASSERT_EQUAL_UINT16(6000, r.humidityCenti);
    TEST_ASSERT_EQUAL_UINT16(3010, r.voltageMv);
    TEST_ASSERT_EQUAL_UINT8(91, r.battery);
    TEST_ASSERT_EQUAL_UINT8(3, r.counter);
}

static void test_atc_mac_mismatch_rejected(void) {
    uint8_t adv[31];
    const size_t n = buildCustom(adv, MAC, 2000, 5000, 2900, 80, 1);
    uint8_t other[6] = {0xA4, 0xC1, 0x38, 0x00, 0x00, 0x01};
    AtcReading r;
    TEST_ASSERT_EQUAL(ParseStatus::kMacMismatch, parseAtc(adv, n, other, r));
}

static void test_atc_not_atc(void) {
    uint8_t adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x1A, 0x18};
    AtcReading r;
    TEST_ASSERT_EQUAL(ParseStatus::kNotAtc, parseAtc(adv, sizeof(adv), MAC, r));
}

static void test_atc_bad_length(void) {
    uint8_t adv[31];
    const size_t n = buildCustom(adv, MAC, 2000, 5000, 2900, 80, 1);
    AtcReading r;
    TEST_ASSERT_EQUAL(ParseStatus::kBadLength, parseAtc(adv, n - 2, MAC, r));
}

static void test_atc_out_of_range(void) {
    uint8_t adv[31];
    size_t n = buildCustom(adv, MAC, 9000, 5000, 2900, 80, 1);
    AtcReading r;
    TEST_ASSERT_EQUAL(ParseStatus::kOutOfRange, parseAtc(adv, n, MAC, r));

    n = buildCustom(adv, MAC, 2000, 10001, 2900, 80, 1);
    TEST_ASSERT_EQUAL(ParseStatus::kOutOfRange, parseAtc(adv, n, MAC, r));
}

static AtcReading reading(uint8_t counter, int16_t temp, uint16_t hum = 5000,
                          uint16_t mv = 2900, uint8_t batt = 80) {
    AtcReading r;
    memset(&r, 0, sizeof(r));
    memcpy(r.mac, MAC, 6);
    r.format = AtcFormat::kCustom;
    r.counter = counter;
    r.tempCenti = temp;
    r.humidityCenti = hum;
    r.voltageMv = mv;
    r.battery = batt;
    return r;
}

static void test_registry_new_and_duplicate(void) {
    Registry reg;
    reg.reset();
    TEST_ASSERT_EQUAL(Ingest::kNewDevice, reg.ingest(reading(5, 2000), 1000));
    TEST_ASSERT_EQUAL_UINT8(1, reg.count());
    TEST_ASSERT_EQUAL(Ingest::kDuplicate, reg.ingest(reading(5, 2000), 3000));

    const Entry* e = reg.find(MAC);
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_EQUAL_UINT32(3000, e->lastSeenMs);
    TEST_ASSERT_EQUAL_UINT32(1000, e->lastNewMs);   // дубликат не «омолаживает»
    TEST_ASSERT_EQUAL_INT16(2000, e->tempCenti);
}

static void test_registry_conflict_keeps_values(void) {
    Registry reg;
    reg.reset();
    reg.ingest(reading(5, 2000), 1000);
    TEST_ASSERT_EQUAL(Ingest::kConflict, reg.ingest(reading(5, 2100), 2000));
    const Entry* e = reg.find(MAC);
    TEST_ASSERT_EQUAL_INT16(2000, e->tempCenti);
}

static void test_registry_period_and_stale(void) {
    Registry reg;
    reg.reset();
    reg.ingest(reading(0, 2000), 0);
    TEST_ASSERT_EQUAL(Ingest::kNewMeasurement, reg.ingest(reading(1, 2010), 10000));
    const Entry* e = reg.find(MAC);
    TEST_ASSERT_EQUAL_UINT32(10000, e->periodMs);
    TEST_ASSERT_EQUAL_UINT32(TH_BLE_STALE_MIN_MS, Registry::staleMs(*e));
    TEST_ASSERT_TRUE(Registry::live(*e, 99999));
    TEST_ASSERT_FALSE(Registry::live(*e, 100000));
}

static void test_registry_default_stale_clamped(void) {
    Registry reg;
    reg.reset();
    reg.ingest(reading(0, 2000), 0);
    const Entry* e = reg.find(MAC);
    TEST_ASSERT_EQUAL_UINT32(180000, Registry::staleMs(*e));
}

static void test_registry_full_evicts_oldest(void) {
    Registry reg;
    reg.reset();
    for (uint8_t i = 0; i < TH_BLE_MAX_DEVICES; i++) {
        AtcReading r = reading(i, 2000 + i);
        r.mac[5] = (uint8_t)(0x10 + i);
        TEST_ASSERT_TRUE(reg.ingest(r, 1000 + i * 1000) != Ingest::kOverflow);
    }
    TEST_ASSERT_EQUAL_UINT8(TH_BLE_MAX_DEVICES, reg.count());

    AtcReading n = reading(0, 2200);
    n.mac[5] = 0x99;
    TEST_ASSERT_EQUAL(Ingest::kNewDevice, reg.ingest(n, 99000));
    TEST_ASSERT_EQUAL_UINT8(TH_BLE_MAX_DEVICES, reg.count());

    uint8_t oldest[6];
    memcpy(oldest, MAC, 6);
    oldest[5] = 0x10;
    TEST_ASSERT_NULL(reg.find(oldest));
    TEST_ASSERT_NOT_NULL(reg.find(n.mac));
}

static void test_registry_full_keeps_preferred(void) {
    Registry reg;
    reg.reset();
    for (uint8_t i = 0; i < TH_BLE_MAX_DEVICES; i++) {
        AtcReading r = reading(i, 2000 + i);
        r.mac[5] = (uint8_t)(0x10 + i);
        reg.ingest(r, 1000 + i * 1000);
    }
    uint8_t pref[6];
    memcpy(pref, MAC, 6);
    pref[5] = 0x10;                       // самая давняя запись
    AtcReading n = reading(0, 2200);
    n.mac[5] = 0x99;
    TEST_ASSERT_EQUAL(Ingest::kNewDevice, reg.ingest(n, 99000, pref));
    TEST_ASSERT_NOT_NULL(reg.find(pref));
}

static void test_scan_cycle_period(void) {
    ScanCycle c;
    c.nextStartMs = 0;
    TEST_ASSERT_EQUAL(ScanAction::kStart, step(c, 0, false, false));
    notifyStartResult(c, 0, true);
    TEST_ASSERT_EQUAL(ScanState::kRunning, c.state);

    TEST_ASSERT_EQUAL(ScanAction::kNone, step(c, 4000, false, true));
    TEST_ASSERT_EQUAL(ScanState::kIdle, c.state);
    TEST_ASSERT_EQUAL_UINT32(TH_BLE_SCAN_PERIOD_MS, c.nextStartMs);

    TEST_ASSERT_EQUAL(ScanAction::kNone, step(c, 14999, false, false));
    TEST_ASSERT_EQUAL(ScanAction::kStart, step(c, 15000, false, false));
}

static void test_scan_cycle_start_backoff(void) {
    ScanCycle c;
    c.nextStartMs = 0;
    TEST_ASSERT_EQUAL(ScanAction::kStart, step(c, 0, false, false));
    notifyStartResult(c, 0, false);
    TEST_ASSERT_EQUAL(ScanState::kBackoff, c.state);
    TEST_ASSERT_EQUAL_UINT32(TH_BLE_START_BACKOFF_MS, c.nextStartMs);
    TEST_ASSERT_EQUAL(ScanAction::kNone, step(c, 29999, false, false));
}

static void test_scan_cycle_watchdog(void) {
    ScanCycle c;
    c.nextStartMs = 0;
    TEST_ASSERT_EQUAL(ScanAction::kStart, step(c, 0, false, false));
    notifyStartResult(c, 0, true);
    const uint32_t limit = TH_BLE_SCAN_SESSION_MS + TH_BLE_SCAN_WATCHDOG_MS;
    TEST_ASSERT_EQUAL(ScanAction::kNone, step(c, limit, false, false));
    TEST_ASSERT_EQUAL(ScanAction::kStop, step(c, limit + 1, false, false));
    TEST_ASSERT_EQUAL(ScanState::kBackoff, c.state);
}

static void test_scan_cycle_pause_stops(void) {
    ScanCycle c;
    c.nextStartMs = 0;
    TEST_ASSERT_EQUAL(ScanAction::kStart, step(c, 0, false, false));
    notifyStartResult(c, 0, true);
    TEST_ASSERT_EQUAL(ScanAction::kStop, step(c, 1000, true, false));
    TEST_ASSERT_EQUAL(ScanState::kPaused, c.state);
    TEST_ASSERT_EQUAL(ScanAction::kNone, step(c, 2000, true, false));
    TEST_ASSERT_EQUAL(ScanAction::kNone, step(c, 3000, false, false));
    TEST_ASSERT_EQUAL(ScanState::kIdle, c.state);
    TEST_ASSERT_EQUAL(ScanAction::kStart, step(c, 3000, false, false));
}

void setUp(void) {}
void tearDown(void) {}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_atc_custom_parse);
    RUN_TEST(test_atc_atc1441_parse);
    RUN_TEST(test_atc_mac_mismatch_rejected);
    RUN_TEST(test_atc_not_atc);
    RUN_TEST(test_atc_bad_length);
    RUN_TEST(test_atc_out_of_range);
    RUN_TEST(test_registry_new_and_duplicate);
    RUN_TEST(test_registry_conflict_keeps_values);
    RUN_TEST(test_registry_period_and_stale);
    RUN_TEST(test_registry_default_stale_clamped);
    RUN_TEST(test_registry_full_evicts_oldest);
    RUN_TEST(test_registry_full_keeps_preferred);
    RUN_TEST(test_scan_cycle_period);
    RUN_TEST(test_scan_cycle_start_backoff);
    RUN_TEST(test_scan_cycle_watchdog);
    RUN_TEST(test_scan_cycle_pause_stops);
    return UNITY_END();
}
