/**
 * test_freeze_guard — нативная проверка чистой арифметики антизаморозки
 * [FREEZE] (src/thermostat/freeze_guard.h).
 *
 * Что проверяется:
 *   1. Копилка Offset: валидность после th::fz::minSamples, медиана,
 *      устойчивость к выбросу (Wi-Fi-бёрст), вытеснение старых выборок.
 *   2. Триггер входа и гистерезис выхода: расчётная комнатная (die − K)
 *      ниже порога -> нагрев; выше порога + margin -> снятие. Границы
 *      включительно/строго зафиксированы тестом.
 *   3. Сквозной сценарий: калибровка в NORMAL -> падение комнаты -> триггер
 *      -> импульс поднимает комнатную -> снятие.
 *
 * Числа совпадают с реальным замером .168 (21.11.2026): дельта 39.35 °C
 * (die 63.1 при комнате 23.75) — тест калибруется на ней же.
 *
 * Запуск:  pio test -e native
 */

#include <unity.h>
#include "thermostat/mode_rule.h"
#include <stdlib.h>
#include <string.h>
#include "thermostat/freeze_guard.h"
#include "filters/chip_temperature_filter.h"
#include "port/c3_chip_temperature.h"
#include "web/freeze_json.h"
#include "web/json_scan.h"

void setUp(void) {}
void tearDown(void) {}

// --- Offset: валидность и медиана -----------------------------------------

void test_offset_not_valid_below_min_samples(void) {
    th::fz::Offset k;
    for (int i = 0; i < th::fz::minSamples - 1; i++) k.add(3900);
    TEST_ASSERT_FALSE(k.valid());
}

void test_offset_valid_at_min_samples(void) {
    th::fz::Offset k;
    for (int i = 0; i < th::fz::minSamples; i++) k.add(3900);
    TEST_ASSERT_TRUE(k.valid());
    TEST_ASSERT_EQUAL_INT32(3900, k.median());
}

void test_offset_median_ignores_single_outlier(void) {
    // Wi-Fi-бёрст добавил +10 °C к одной выборке из восьми — медиана не сдвинулась.
    th::fz::Offset k;
    k.add(3935); k.add(3935); k.add(3935); k.add(4935);
    k.add(3935); k.add(3935); k.add(3935); k.add(3935);
    TEST_ASSERT_TRUE(k.valid());
    TEST_ASSERT_EQUAL_INT32(3935, k.median());
}

void test_offset_ring_evicts_oldest(void) {
    // Кольцо на 32 выборок: после 40 добавок остались
    // последние 32 (значения 1008..1039), и медиана отражает их, а не
    // первоначальные 1000..1007.
    th::fz::Offset k;
    for (int i = 0; i < 40; i++) k.add((int16_t)(1000 + i)); // 1000..1039
    TEST_ASSERT_TRUE(k.valid());
    TEST_ASSERT_EQUAL_INT32(1023, k.median()); // (32-1)/2-я из 1008..1039
}

void test_offset_reset_requires_new_samples(void) {
    th::fz::Offset k;
    for (int i = 0; i < th::fz::minSamples; i++) k.add(3900);
    k.reset();
    TEST_ASSERT_FALSE(k.valid());
}

// --- Триггер и гистерезис --------------------------------------------------

void test_trigger_below_threshold(void) {
    // Реальный замер .168: K = 3935 (die 63.1, комната 23.75).
    // Порог комнатной 5.00 °C -> die-порог 44.35 °C.
    TEST_ASSERT_TRUE(th::fz::triggered(4400, 3935, 500));   // комната 4.65 °C
    TEST_ASSERT_TRUE(th::fz::triggered(1000, 3935, 500));   // комната −29.35 °C
}

void test_trigger_at_and_above_threshold(void) {
    TEST_ASSERT_FALSE(th::fz::triggered(4435, 3935, 500));  // ровно 5.00 °C
    TEST_ASSERT_FALSE(th::fz::triggered(5000, 3935, 500));  // комната 10.65 °C
}

void test_release_requires_full_margin(void) {
    // Снятие строго при die − K >= trigger + margin (>= 7.00 °C комнатной).
    TEST_ASSERT_TRUE(th::fz::released(4635, 3935, 500, 200));  // ровно 7.00 °C
    TEST_ASSERT_TRUE(th::fz::released(4700, 3935, 500, 200));  // 7.65 °C
    TEST_ASSERT_FALSE(th::fz::released(4634, 3935, 500, 200)); // 6.99 °C
    TEST_ASSERT_FALSE(th::fz::released(4500, 3935, 500, 200)); // 5.65 °C
}

// --- Сквозной сценарий ------------------------------------------------------

void test_end_to_end_calibrate_trigger_release(void) {
    th::fz::Offset k;

    // NORMAL: die 63.1, комната 23.75 -> дельта 3935.
    for (int i = 0; i < th::fz::minSamples; i++) k.add(3935);
    TEST_ASSERT_TRUE(k.valid());

    // Датчики умерли, комната остывает: die 45.0 -> комната 5.65 °C (не триггер).
    int32_t die = 4500;
    TEST_ASSERT_FALSE(th::fz::triggered(die, k.median(), 500));

    // Комната упала до 4.5 °C -> die 43.85 (4.50 + 39.35) -> триггер.
    die = 4385;
    TEST_ASSERT_TRUE(th::fz::triggered(die, k.median(), 500));

    // Импульсы греют: комнатная дошла до 7.2 °C -> die 46.55 -> снятие.
    die = 4655;
    TEST_ASSERT_TRUE(th::fz::released(die, k.median(), 500, 200));
    TEST_ASSERT_FALSE(th::fz::triggered(die, k.median(), 500));

    // Комната снова упала: цикл повторяется.
    die = 4400;
    TEST_ASSERT_TRUE(th::fz::triggered(die, k.median(), 500));
    TEST_ASSERT_FALSE(th::fz::released(die, k.median(), 500, 200));
}

namespace fz = th::fz;

static void test_calibration_prefers_wired_and_separates_sources() {
    TEST_ASSERT_TRUE(fz::referenceSource(3, true) == fz::Source::Ds18b20);
    TEST_ASSERT_TRUE(fz::referenceSource(1, true) == fz::Source::Ds18b20);
    TEST_ASSERT_TRUE(fz::referenceSource(0, true) == fz::Source::Ble);
    TEST_ASSERT_TRUE(fz::referenceSource(0, false) == fz::Source::None);

    fz::Calibration calibration;
    fz::Reference wired{fz::Source::Ds18b20, 3};
    calibration.select(wired);
    calibration.observe(599000, 599, 6310, 2375);
    TEST_ASSERT_EQUAL_UINT8(0, calibration.window.count());
    calibration.observe(600000, 600, 6310, 2375);
    calibration.observe(614999, 614, 6310, 2375);
    TEST_ASSERT_EQUAL_UINT8(1, calibration.window.count());
    wired.dsMask = 1;
    calibration.select(wired);
    TEST_ASSERT_EQUAL_UINT8(0, calibration.window.count());
    TEST_ASSERT_EQUAL_UINT32(2, calibration.windowId);
    calibration.observe(615000, 615, 6310, 2375);
    wired.address[0] = 0x28;
    calibration.select(wired);
    TEST_ASSERT_EQUAL_UINT8(0, calibration.window.count());
    calibration.select({fz::Source::Ble, 0});
    calibration.observe(630000, 630, 6400, 2500);
    TEST_ASSERT_EQUAL_UINT32(3, calibration.lastPair.seq);
    TEST_ASSERT_EQUAL_INT32(2500, calibration.lastPair.reference);
}

static void test_calibration_rejects_unstable_window_and_preserves_saved_k() {
    fz::Calibration calibration;
    calibration.load(3935);
    TEST_ASSERT_EQUAL_INT32(fz::missing, calibration.usableOffset(599));
    TEST_ASSERT_EQUAL_INT32(3935, calibration.usableOffset(600));
    calibration.select({fz::Source::Ds18b20, 1});
    for (uint32_t i = 0; i < 8; ++i) {
        calibration.observe(600000 + i * 15000, 600 + i * 15, i < 4 ? 6000 : 5500, 2200);
    }
    TEST_ASSERT_EQUAL_INT32(500, calibration.spread);
    TEST_ASSERT_EQUAL_INT32(3935, calibration.active);
    TEST_ASSERT_FALSE(calibration.shouldSave(800));
    calibration.observe(800000, 800, 900, 2200);
    TEST_ASSERT_EQUAL_UINT32(1, calibration.rejected);
    calibration.load(6001);
    TEST_ASSERT_EQUAL_INT32(fz::missing, calibration.usableOffset(800));
}

static void test_calibration_save_retry_threshold_and_rate_limit() {
    fz::Calibration calibration;
    calibration.select({fz::Source::Ble, 0});
    for (uint32_t i = 0; i < 8; ++i) {
        calibration.observe(600000 + i * 15000, 600 + i * 15, i == 7 ? 7000 : 6200, 2300);
    }
    TEST_ASSERT_EQUAL_INT32(3900, calibration.active);
    TEST_ASSERT_EQUAL_INT32(0, calibration.spread);
    TEST_ASSERT_TRUE(calibration.shouldSave(705));
    calibration.saveResult(705, false);
    TEST_ASSERT_EQUAL_UINT32(1, calibration.saveErrors);
    TEST_ASSERT_EQUAL_INT32(fz::missing, calibration.saved);
    TEST_ASSERT_FALSE(calibration.shouldSave(1004));
    TEST_ASSERT_TRUE(calibration.shouldSave(1005));
    calibration.saveResult(1005, true);
    TEST_ASSERT_EQUAL_INT32(3900, calibration.saved);
    TEST_ASSERT_FALSE(calibration.shouldSave(4605));
    for (uint32_t i = 0; i < 32; ++i) {
        calibration.observe(1050000 + i * 15000, 1050 + i * 15, 6400, 2300);
    }
    TEST_ASSERT_EQUAL_INT32(4100, calibration.active);
    TEST_ASSERT_FALSE(calibration.shouldSave(4604));
    TEST_ASSERT_TRUE(calibration.shouldSave(4605));
}

static void test_control_entry_on_tenth_sample_and_backup_takeover_only_when_off() {
    fz::Control control;
    for (uint32_t i = 1; i < 10; ++i) {
        TEST_ASSERT_TRUE(control.sample(i * 1000, false, false, false, 499) == fz::Action::None);
    }
    TEST_ASSERT_TRUE(control.sample(10000, false, false, false, 499) == fz::Action::Enter);
    TEST_ASSERT_TRUE(control.sample(11000, false, false, false, 500) == fz::Action::None);
    for (uint32_t i = 12; i <= 21; ++i) {
        TEST_ASSERT_TRUE(control.sample(i * 1000, false, true, false, 499) == fz::Action::None);
    }
    TEST_ASSERT_TRUE(control.sample(22000, false, false, false, 499) == fz::Action::Enter);
    TEST_ASSERT_TRUE(control.sample(23000, false, false, false, fz::missing) == fz::Action::None);
    TEST_ASSERT_EQUAL_UINT8(0, control.coldTicks);
}

static void test_control_warm_exit_and_invalid_estimate_during_pulse_or_pause() {
    fz::Control control;
    control.relayOn(1000);
    TEST_ASSERT_TRUE(control.sample(2000, true, true, false, 699) == fz::Action::None);
    TEST_ASSERT_TRUE(control.sample(2000, true, true, false, 700) == fz::Action::Warm);
    TEST_ASSERT_TRUE(control.sample(2000, true, true, false, fz::missing) == fz::Action::Invalid);
    control.relayOff(2000);
    TEST_ASSERT_TRUE(control.sample(3000, true, false, false, fz::missing) == fz::Action::Invalid);
    TEST_ASSERT_TRUE(control.sample(603000, false, false, false, 600) == fz::Action::None);
    TEST_ASSERT_EQUAL_UINT32(1, control.aborts);
}

static void test_control_starts_timer_on_confirmed_on_and_survives_millis_wrap() {
    fz::Control control;
    const uint32_t start = UINT32_MAX - 1000;
    TEST_ASSERT_TRUE(control.sample(start, true, false, false, 400) == fz::Action::Heat);
    TEST_ASSERT_TRUE(control.sample(start + 1, true, false, false, 400) == fz::Action::Heat);
    TEST_ASSERT_EQUAL_UINT32(0, control.starts);
    control.relayOn(start);
    TEST_ASSERT_EQUAL_UINT32(1, control.heatRemaining(start + fz::pulseMs - 1));
    TEST_ASSERT_EQUAL_UINT32(0, control.heatRemaining(start + fz::pulseMs));
    control.relayOff(start + fz::pulseMs);
    TEST_ASSERT_EQUAL_UINT32(1800, control.heatingSeconds(start + fz::pulseMs));
    TEST_ASSERT_TRUE(control.sample(start + fz::pulseMs + fz::pauseMs - 1,
                                   true, false, false, 400) == fz::Action::None);
    TEST_ASSERT_TRUE(control.sample(start + fz::pulseMs + fz::pauseMs,
                                   true, false, false, 400) == fz::Action::Heat);
}

static void test_control_starts_full_pause_at_unlock() {
    fz::Control control;
    control.relayOn(1000);
    control.interlock(2000, true, true);
    control.relayOff(2000);
    control.interlock(900000, true, true);
    control.interlock(901000, false, true);
    TEST_ASSERT_EQUAL_UINT32(600000, control.pauseRemaining(901000));
    TEST_ASSERT_TRUE(control.sample(1500999, true, false, false, 400) == fz::Action::None);
    TEST_ASSERT_TRUE(control.sample(1501000, true, false, false, 400) == fz::Action::Heat);
}

static void test_freeze_json_allows_agent_to_reconstruct_calibration() {
    fz::Snapshot snapshot;
    char json[TH_JSON_BUF_SIZE];
    TEST_ASSERT_TRUE(th::web::encodeFreezeSnapshot(snapshot, json, sizeof(json)));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"chipCentiC\":null"));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"lastPair\":null"));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"acceptedPairs\":0"));

    fz::Calibration calibration;
    calibration.select({fz::Source::Ds18b20, 3});
    memcpy(snapshot.bootId, "0000000000000001", sizeof(snapshot.bootId));
    uint32_t lastSeq = 0;
    unsigned uniquePairs = 0;
    using th::web::jscan::findKey;
    for (uint32_t i = 0; i < 8; ++i) {
        calibration.observe(600000 + i * 15000, 600 + i * 15, 6310, 2375);
        snapshot.lastPair = calibration.lastPair;
        snapshot.acceptedPairs = calibration.accepted;
        snapshot.active = calibration.active;
        for (int poll = 0; poll < 2; ++poll) {
            TEST_ASSERT_TRUE(th::web::encodeFreezeSnapshot(snapshot, json, sizeof(json)));
            const char* calJson = findKey(json, strlen(json), "calibration");
            TEST_ASSERT_NOT_NULL(calJson);
            const char* pairJson = findKey(calJson, strlen(calJson), "lastPair");
            TEST_ASSERT_NOT_NULL(pairJson);
            const char* seqJson = findKey(pairJson, strlen(pairJson), "seq");
            TEST_ASSERT_NOT_NULL(seqJson);
            const uint32_t seq = strtoul(seqJson, nullptr, 10);
            if (seq == lastSeq) continue;
            TEST_ASSERT_EQUAL_UINT32(lastSeq + 1, seq);
            lastSeq = seq;
            ++uniquePairs;
            TEST_ASSERT_NOT_NULL(strstr(pairJson, "\"deltaCentiC\":3935"));
        }
    }
    TEST_ASSERT_EQUAL_UINT(8, uniquePairs);
    TEST_ASSERT_NOT_NULL(strstr(json, "\"activeKCentiC\":3935"));

    fz::Snapshot restarted;
    memcpy(restarted.bootId, "0000000000000002", sizeof(restarted.bootId));
    restarted.saved = snapshot.active;
    TEST_ASSERT_TRUE(th::web::encodeFreezeSnapshot(restarted, json, sizeof(json)));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"bootId\":\"0000000000000002\""));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"acceptedPairs\":0"));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"savedKCentiC\":3935"));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"activeKCentiC\":null"));
}

static void test_freeze_json_fits_bounded_buffer() {
    fz::Snapshot snapshot;
    memcpy(snapshot.bootId, "ffffffffffffffff", sizeof(snapshot.bootId));
    snapshot.uptimeSeconds = snapshot.windowId = UINT32_MAX;
    snapshot.mode = "SENSOR BACKUP";
    snapshot.phase = "suspended";
    snapshot.reason = "confirming_cold";
    snapshot.remainingSeconds = 1800;
    snapshot.coldTicks = 10;
    snapshot.chip = -1000;
    snapshot.reference = 12500;
    snapshot.estimatedRoom = -7000;
    snapshot.source = fz::Source::Ds18b20;
    snapshot.calibrationState = "waiting_reference";
    snapshot.dsMask = 3;
    snapshot.sampleCount = 32;
    snapshot.candidate = snapshot.spread = snapshot.active = snapshot.saved = 6000;
    snapshot.origin = "learned";
    snapshot.saveStatus = "pending";
    snapshot.lastPair = {UINT32_MAX, UINT32_MAX, 8000, 2000};
    snapshot.acceptedPairs = snapshot.rejectedPairs = snapshot.chipReadErrors =
        snapshot.nvsSaveErrors = snapshot.freezeEntries = snapshot.pulseStarts =
        snapshot.pulseAborts = snapshot.relayOnSeconds = UINT32_MAX;
    char json[TH_JSON_BUF_SIZE];
    TEST_ASSERT_TRUE(th::web::encodeFreezeSnapshot(snapshot, json, sizeof(json)));
    TEST_ASSERT_EQUAL_CHAR('}', json[strlen(json) - 1]);
    TEST_ASSERT_FALSE(th::web::encodeFreezeSnapshot(snapshot, json, strlen(json)));
}

static void test_reference_disagreement() {
    TEST_ASSERT_FALSE(fz::consistentReference(3, 20, 0, true, 20));
    TEST_ASSERT_FALSE(fz::consistentReference(1, 0, 0, true, 20));
    TEST_ASSERT_TRUE(fz::consistentReference(3, 20, 21, true, 20));
    TEST_ASSERT_FALSE(fz::consistentReference(3, 20, 0, false, 0));
}

static void test_watchdog_recovery_requires_estimate() {
    th::mrl::LatchInput in{};
    in.forcedOff = true;
    TEST_ASSERT_FALSE(th::mrl::shouldRearm(in));
    in.freezeReady = true;
    TEST_ASSERT_TRUE(th::mrl::shouldRearm(in));
}

static void test_unlock_with_previous_loop_timestamp() {
    fz::Control c;
    c.interlock(1000, true, true);
    c.interlock(2001, false, true);
    c.interlock(2000, false, true);
    TEST_ASSERT_TRUE(c.sample(2000, true, false, false, 400) == fz::Action::None);
    TEST_ASSERT_EQUAL_UINT32(600000, c.pauseRemaining(2001));
}

static void test_backup_off_before_freeze() {
    fz::Control c;
    for (unsigned i=1; i<=10; ++i)
        TEST_ASSERT_TRUE(c.sample(i*1000, false, true, false, 400) == fz::Action::None);
    c.relayOff(10000, true);
    TEST_ASSERT_TRUE(c.sample(11000, false, false, false, 400) == fz::Action::None);
    TEST_ASSERT_TRUE(c.sample(609999, false, false, false, 400) == fz::Action::None);
    TEST_ASSERT_TRUE(c.sample(610000, false, false, false, 400) == fz::Action::Enter);
    TEST_ASSERT_EQUAL_UINT32(0, c.aborts);
}

static void test_freeze_exit_matrix() {
    for (int history = 0; history <= 1; ++history)
    for (int paused = 0; paused <= 1; ++paused)
    for (int invalid = 0; invalid <= 1; ++invalid) {
        fz::Control c;
        c.relayOn(1000);
        if (paused) c.relayOff(1801000);
        const uint32_t now = paused ? 1802000 : 2000;
        const auto action = c.transition(now, true, c.heating, false,
                                         invalid ? fz::missing : 700, history);
        TEST_ASSERT_TRUE(action == (history ? fz::Action::Backup : fz::Action::Safe));
        c.relayOff(now);
        TEST_ASSERT_EQUAL_UINT32(600000, c.pauseRemaining(now));
        TEST_ASSERT_FALSE(c.heating);
        TEST_ASSERT_EQUAL_UINT32(0, c.coldTicks);
    }
}

static void test_c3_chip_temperature_calibration_and_filter() {
    using th::c3tsens::celsius;
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 50.3946f, celsius(161, 0, -3.0f));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 50.8332f, celsius(162, 0, -3.0f));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 49.7946f, celsius(161, 0, 3.0f));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 50.285f, celsius(225, 1, 0.0f));

    th::ChipTemperatureFilter filter;
    TEST_ASSERT_EQUAL_INT32(5039, filter.sample(celsius(161, 0, -3.0f)));
    TEST_ASSERT_EQUAL_INT32(5039, filter.sample(65.0f));
    // Median3 rejects the spike; the window averages the two valid samples.
    TEST_ASSERT_EQUAL_INT32(5054, filter.sample(celsius(162, 0, -3.0f)));
    TEST_ASSERT_EQUAL_INT32(fz::missing, filter.sample(NAN));
    TEST_ASSERT_EQUAL_INT32(3900, filter.sample(39.0f));
    TEST_ASSERT_EQUAL_INT32(fz::missing, filter.sample(INFINITY));
}

static void test_c3_filtered_freeze_with_legacy_offset_and_relearning() {
    fz::Calibration calibration;
    calibration.load(4000, true);
    TEST_ASSERT_EQUAL_INT32(fz::missing, calibration.estimate(4540, 599));
    TEST_ASSERT_EQUAL_INT32(440, calibration.estimate(4540, 600));

    th::ChipTemperatureFilter filter;
    fz::Control control;
    TEST_ASSERT_EQUAL_INT32(4620, filter.sample(46.2f));
    for (uint32_t seconds = 1; seconds <= 11; ++seconds) {
        const auto room = calibration.estimate(filter.sample(45.4f), 600 + seconds);
        const auto action = control.transition(seconds * 1000, false, false, false, room, false);
        // The median ignores the first cold sample. The next ten estimates
        // below 5 °C satisfy the normal FREEZE confirmation.
        TEST_ASSERT_TRUE(action == (seconds == 11 ? fz::Action::Enter : fz::Action::None));
    }
    control.relayOn(11000);
    const auto invalid = calibration.estimate(filter.sample(NAN), 612);
    TEST_ASSERT_TRUE(control.transition(12000, true, true, false, invalid, false) == fz::Action::Safe);

    calibration.select({fz::Source::Ds18b20, 1});
    for (uint32_t i = 0; i < fz::minSamples; ++i) {
        calibration.observe(700000 + 15000 * i, 700 + 15 * i, 6400, 2350);
    }
    TEST_ASSERT_EQUAL_INT32(490, calibration.estimate(4540, 850));
    TEST_ASSERT_TRUE(calibration.shouldSave(850));
    calibration.saveResult(850, true);
    TEST_ASSERT_FALSE(calibration.pending());

    fz::Control warm;
    warm.relayOn(1000);
    const auto coldRoom = calibration.estimate(filter.sample(45.0f), 850);
    TEST_ASSERT_TRUE(warm.transition(2000, true, true, false, coldRoom, false) == fz::Action::None);
    auto action = fz::Action::None;
    for (uint32_t ms = 3000; ms <= 25000 && action == fz::Action::None; ms += 1000) {
        const auto room = calibration.estimate(filter.sample(49.0f), 850);
        action = warm.transition(ms, true, true, false, room, false);
    }
    TEST_ASSERT_TRUE(action == fz::Action::Safe);
}

static void test_esp32_filtered_freeze_with_saved_offset() {
    // Whole-degree Fahrenheit codes from the classic ESP32 Arduino reader,
    // converted to Celsius.
    constexpr float aboveTrigger = 41.11111f; // 106 °F
    constexpr float belowTrigger = 40.0f;    // 104 °F
    constexpr float aboveExit = 44.44444f;   // 112 °F
    th::ChipTemperatureFilter filter;
    fz::Calibration calibration;
    calibration.load(3600);
    fz::Control control;
    TEST_ASSERT_EQUAL_INT32(511, calibration.estimate(filter.sample(aboveTrigger), 600));
    TEST_ASSERT_EQUAL_INT32(511, calibration.estimate(filter.sample(belowTrigger), 601));
    TEST_ASSERT_EQUAL_INT32(511, calibration.estimate(filter.sample(aboveTrigger), 602));
    TEST_ASSERT_EQUAL_INT32(511, calibration.estimate(filter.sample(aboveTrigger), 603));

    for (uint32_t seconds = 1; seconds <= 11; ++seconds) {
        const auto room = calibration.estimate(filter.sample(belowTrigger), 603 + seconds);
        const auto action = control.transition(seconds * 1000, false, false, false, room, false);
        TEST_ASSERT_TRUE(action == (seconds == 11 ? fz::Action::Enter : fz::Action::None));
    }

    control.relayOn(11000);
    TEST_ASSERT_TRUE(control.transition(12000, true, true, false,
        calibration.estimate(filter.sample(aboveExit), 615), false) == fz::Action::None);
    TEST_ASSERT_TRUE(control.transition(13000, true, true, false,
        calibration.estimate(filter.sample(aboveExit), 616), false) == fz::Action::None);
    auto warmAction = fz::Action::None;
    for (uint32_t ms = 14000; ms <= 30000 && warmAction == fz::Action::None; ms += 1000) {
        warmAction = control.transition(ms, true, true, false,
            calibration.estimate(filter.sample(aboveExit), 617 + (ms - 14000) / 1000), false);
    }
    TEST_ASSERT_TRUE(warmAction == fz::Action::Safe);

    TEST_ASSERT_EQUAL_INT32(fz::missing, filter.sample(NAN));
    TEST_ASSERT_EQUAL_INT32(8500, filter.sample(85.0f)); // 185 °F is valid on classic ESP32.
}

static void test_chip_filter_smooths_periodic_wave() {
    // One 15-second BLE scan cycle measured on the board (1 Hz samples).
    const float wave[15] = {48.9f, 48.9f, 48.9f, 48.9f, 48.9f, 48.9f, 48.9f,
                            48.9f, 48.9f, 50.0f, 51.7f, 52.5f, 52.9f, 53.1f, 53.2f};
    th::ChipTemperatureFilter filter;
    for (uint32_t i = 0; i < 15; ++i) filter.sample(wave[i]);
    int32_t minOut = INT32_MAX;
    int32_t maxOut = INT32_MIN;
    int64_t sum = 0;
    constexpr uint32_t kSteadySamples = 45;
    for (uint32_t i = 0; i < kSteadySamples; ++i) {
        const int32_t out = filter.sample(wave[(15 + i) % 15]);
        if (out < minOut) minOut = out;
        if (out > maxOut) maxOut = out;
        sum += out;
    }
    const float mean = static_cast<float>(sum) / kSteadySamples / 100.0f;
    TEST_ASSERT_TRUE(maxOut - minOut <= 30); // was ~430 centi before the window
    TEST_ASSERT_FLOAT_WITHIN(0.5f, 50.2f, mean);
}

static void test_chip_filter_rejects_single_spike() {
    th::ChipTemperatureFilter filter;
    int32_t out = 0;
    for (uint32_t i = 0; i < 20; ++i) out = filter.sample(50.0f);
    TEST_ASSERT_EQUAL_INT32(5000, out);
    TEST_ASSERT_EQUAL_INT32(5000, filter.sample(53.0f));
    for (uint32_t i = 0; i < 15; ++i) TEST_ASSERT_EQUAL_INT32(5000, filter.sample(50.0f));
}

static void test_chip_filter_step_response_and_window_eviction() {
    th::ChipTemperatureFilter filter;
    for (uint32_t i = 0; i < 20; ++i) filter.sample(50.0f);
    int32_t out = 5000;
    uint32_t seconds = 0;
    while (out > 4730 && seconds < 30) {
        out = filter.sample(47.0f);
        ++seconds;
        TEST_ASSERT_TRUE(out >= 4700 && out <= 5000); // no overshoot
    }
    // 90 % of a 3 °C step is reached within the 15-second window.
    TEST_ASSERT_TRUE(seconds >= 11 && seconds <= 16);
    for (; seconds < 30; ++seconds) {
        out = filter.sample(47.0f);
        TEST_ASSERT_TRUE(out >= 4700 && out <= 5000);
    }
    TEST_ASSERT_EQUAL_INT32(4700, out);

    th::ChipTemperatureFilter ring;
    for (uint32_t i = 0; i < 15; ++i) ring.sample(40.0f);
    TEST_ASSERT_EQUAL_INT32(4000, ring.sample(60.0f)); // median still holds the old floor
    TEST_ASSERT_EQUAL_INT32(4133, ring.sample(60.0f)); // one 40.0 evicted, 60.0 added
    for (uint32_t i = 0; i < 13; ++i) ring.sample(60.0f);
    TEST_ASSERT_EQUAL_INT32(6000, ring.sample(60.0f));
}

static void test_chip_filter_resets_on_invalid_sample() {
    th::ChipTemperatureFilter filter;
    for (uint32_t i = 0; i < 15; ++i) filter.sample(50.0f);
    TEST_ASSERT_EQUAL_INT32(fz::missing, filter.sample(NAN));
    TEST_ASSERT_EQUAL_INT32(4000, filter.sample(40.0f));
    TEST_ASSERT_EQUAL_INT32(4000, filter.sample(44.0f));
    TEST_ASSERT_EQUAL_INT32(4133, filter.sample(44.0f));
    TEST_ASSERT_EQUAL_INT32(fz::missing, filter.sample(INFINITY));
    TEST_ASSERT_EQUAL_INT32(4200, filter.sample(42.0f));
}

static void test_chip_filter_periodic_wave_calibration() {
    const float wave[15] = {48.9f, 48.9f, 48.9f, 48.9f, 48.9f, 48.9f, 48.9f,
                            48.9f, 48.9f, 50.0f, 51.7f, 52.5f, 52.9f, 53.1f, 53.2f};
    th::ChipTemperatureFilter filter;
    fz::Calibration calibration;
    calibration.select({fz::Source::Ds18b20, 1});
    uint32_t accepted = 0;
    for (uint32_t second = 1; second <= 1200; ++second) {
        const int32_t chip = filter.sample(wave[(second - 1) % 15]);
        if (second >= 600 && second % 15 == 0) {
            calibration.observe(second * 1000, second, chip, 2400);
            ++accepted;
        }
    }
    TEST_ASSERT_TRUE(accepted >= fz::minSamples);
    TEST_ASSERT_TRUE(calibration.spread >= 0 && calibration.spread <= 20);
    TEST_ASSERT_TRUE(calibration.active > 2400);
    const int32_t estimate = calibration.estimate(filter.sample(wave[0]), 1201);
    TEST_ASSERT_TRUE(estimate >= 2350 && estimate <= 2450);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_c3_chip_temperature_calibration_and_filter);
    RUN_TEST(test_c3_filtered_freeze_with_legacy_offset_and_relearning);
    RUN_TEST(test_esp32_filtered_freeze_with_saved_offset);
    RUN_TEST(test_chip_filter_smooths_periodic_wave);
    RUN_TEST(test_chip_filter_rejects_single_spike);
    RUN_TEST(test_chip_filter_step_response_and_window_eviction);
    RUN_TEST(test_chip_filter_resets_on_invalid_sample);
    RUN_TEST(test_chip_filter_periodic_wave_calibration);
    RUN_TEST(test_freeze_exit_matrix);
    RUN_TEST(test_backup_off_before_freeze);
    RUN_TEST(test_unlock_with_previous_loop_timestamp);
    RUN_TEST(test_watchdog_recovery_requires_estimate);
    RUN_TEST(test_reference_disagreement);
    RUN_TEST(test_offset_not_valid_below_min_samples);
    RUN_TEST(test_offset_valid_at_min_samples);
    RUN_TEST(test_offset_median_ignores_single_outlier);
    RUN_TEST(test_offset_ring_evicts_oldest);
    RUN_TEST(test_offset_reset_requires_new_samples);
    RUN_TEST(test_trigger_below_threshold);
    RUN_TEST(test_trigger_at_and_above_threshold);
    RUN_TEST(test_release_requires_full_margin);
    RUN_TEST(test_end_to_end_calibrate_trigger_release);
    RUN_TEST(test_calibration_prefers_wired_and_separates_sources);
    RUN_TEST(test_calibration_rejects_unstable_window_and_preserves_saved_k);
    RUN_TEST(test_calibration_save_retry_threshold_and_rate_limit);
    RUN_TEST(test_control_entry_on_tenth_sample_and_backup_takeover_only_when_off);
    RUN_TEST(test_control_warm_exit_and_invalid_estimate_during_pulse_or_pause);
    RUN_TEST(test_control_starts_timer_on_confirmed_on_and_survives_millis_wrap);
    RUN_TEST(test_control_starts_full_pause_at_unlock);
    RUN_TEST(test_freeze_json_allows_agent_to_reconstruct_calibration);
    RUN_TEST(test_freeze_json_fits_bounded_buffer);
    return UNITY_END();
}
