/**
 * test_temp_source — выбор источника DS18B20/BLE, восстановление BLE и
 * ограничение скорости перехода входа регулятора.
 */
#include <unity.h>
#include <math.h>

#include "temperature/temp_source.h"
#include "temperature/source_transfer.h"

using namespace th;

static void test_ds_preferred(void) {
    src::State st;
    src::Input in;
    in.nowMs = 0;
    in.ds18Valid = true;
    src::Output o = src::step(st, in);
    TEST_ASSERT_EQUAL(src::Kind::kDs18b20, o.active);
    TEST_ASSERT_EQUAL(src::Reason::kDs18Preferred, o.reason);
    TEST_ASSERT_TRUE(o.switched);

    in.ds18Valid = false;
    o = src::step(st, in);
    TEST_ASSERT_EQUAL(src::Kind::kNone, o.active);
    TEST_ASSERT_EQUAL(src::Reason::kNoSource, o.reason);
}

static void test_ble_fallback_to_ds(void) {
    src::State st;
    src::setPreferred(st, true);
    src::Input in;
    in.nowMs = 1000;
    in.bleLive = false;
    in.ds18Valid = true;
    src::Output o = src::step(st, in);
    TEST_ASSERT_EQUAL(src::Kind::kDs18b20, o.active);
    TEST_ASSERT_EQUAL(src::Reason::kBleFallback, o.reason);
    TEST_ASSERT_FALSE(o.restoring);

    in.ds18Valid = false;
    o = src::step(st, in);
    TEST_ASSERT_EQUAL(src::Kind::kNone, o.active);
    TEST_ASSERT_EQUAL(src::Reason::kNoSource, o.reason);
}

static void test_ble_reappear_requires_samples_and_time(void) {
    src::State st;
    src::setPreferred(st, true);
    src::Input in;
    in.nowMs = 0;
    in.ds18Valid = true;
    in.bleLive = false;
    src::step(st, in);                    // выбрали BLE, его нет -> DS18

    in.nowMs = 10000;
    in.bleLive = true;
    in.bleNewSample = true;
    src::Output o = src::step(st, in);
    TEST_ASSERT_TRUE(o.restoring);
    TEST_ASSERT_EQUAL(src::Kind::kDs18b20, o.active);   // ещё не вернулись
    TEST_ASSERT_EQUAL(src::Reason::kBleRestoring, o.reason);
    TEST_ASSERT_EQUAL_UINT8(1, o.restoreSamples);

    in.nowMs = 20000;
    o = src::step(st, in);
    TEST_ASSERT_EQUAL_UINT8(2, o.restoreSamples);
    TEST_ASSERT_TRUE(o.restoring);

    in.nowMs = 70000;                     // 60 с прошло, и сэмплов уже 3
    o = src::step(st, in);
    TEST_ASSERT_EQUAL(src::Kind::kBle, o.active);
    TEST_ASSERT_FALSE(o.restoring);
    TEST_ASSERT_EQUAL_UINT8(0, o.restoreSamples);   // счётчик сброшен
    TEST_ASSERT_TRUE(o.switched);
    TEST_ASSERT_EQUAL(src::Reason::kBleLive, o.reason);
}

static void test_ble_reappear_needs_time_even_with_samples(void) {
    src::State st;
    src::setPreferred(st, true);
    src::Input in;
    in.nowMs = 0;
    in.ds18Valid = false;
    in.bleLive = false;
    src::step(st, in);

    in.nowMs = 1000;
    in.bleLive = true;
    for (uint8_t i = 0; i < 5; i++) {
        in.bleNewSample = true;
        in.nowMs += 1000;
        src::step(st, in);
    }
    TEST_ASSERT_EQUAL(src::Kind::kNone, st.active);   // 60 с ещё не прошло
    TEST_ASSERT_TRUE(st.restoring);

    in.nowMs = 62000;                     // 60 с от первого живого шага (2000)
    in.bleNewSample = true;
    src::Output o = src::step(st, in);
    TEST_ASSERT_EQUAL(src::Kind::kBle, o.active);
}

static void test_select_live_ble_is_immediate(void) {
    src::State st;
    src::Input in;
    in.nowMs = 0;
    in.ds18Valid = true;
    in.bleLive = true;
    src::step(st, in);
    TEST_ASSERT_EQUAL(src::Kind::kDs18b20, st.active);

    src::setPreferred(st, true, true);    // сценарий 6: датчик уже живой
    src::Output o = src::step(st, in);
    TEST_ASSERT_EQUAL(src::Kind::kBle, o.active);
    TEST_ASSERT_TRUE(o.switched);
    TEST_ASSERT_FALSE(o.restoring);
}

static void test_ble_stale_falls_back(void) {
    src::State st;
    src::setPreferred(st, true, true);
    src::Input in;
    in.nowMs = 0;
    in.ds18Valid = true;
    in.bleLive = true;
    in.bleNewSample = true;
    src::step(st, in);
    // Выбор живого BLE действует немедленно.
    TEST_ASSERT_EQUAL(src::Kind::kBle, st.active);

    in.nowMs = 60000;
    in.bleLive = false;
    src::Output o = src::step(st, in);
    TEST_ASSERT_EQUAL(src::Kind::kDs18b20, o.active);
    TEST_ASSERT_EQUAL(src::Reason::kBleFallback, o.reason);
    TEST_ASSERT_FALSE(st.restoring);
}

static void test_transfer_same_source_is_exact(void) {
    xfer::State st;
    xfer::Output o = xfer::step(st, src::Kind::kDs18b20, true, 21.5f, 1000);
    TEST_ASSERT_TRUE(o.valid);
    TEST_ASSERT_FALSE(o.freeze);
    TEST_ASSERT_EQUAL_FLOAT(21.5f, o.value);

    o = xfer::step(st, src::Kind::kDs18b20, true, 21.7f, 1000);
    TEST_ASSERT_EQUAL_FLOAT(21.7f, o.value);   // без смены — точно
}

static void test_transfer_slew_and_freeze(void) {
    xfer::State st;
    xfer::step(st, src::Kind::kDs18b20, true, 20.0f, 1000);
    xfer::Output o = xfer::step(st, src::Kind::kBle, true, 22.0f, 1000);
    TEST_ASSERT_TRUE(o.freeze);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 20.02f, o.value);

    o = xfer::step(st, src::Kind::kBle, true, 22.0f, 1000);
    TEST_ASSERT_TRUE(o.freeze);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 20.04f, o.value);
}

static void test_transfer_from_none_is_direct(void) {
    xfer::State st;
    xfer::Output o = xfer::step(st, src::Kind::kBle, true, 23.0f, 1000);
    TEST_ASSERT_FALSE(o.freeze);
    TEST_ASSERT_EQUAL_FLOAT(23.0f, o.value);
}

static void test_transfer_small_difference_settles(void) {
    xfer::State st;
    xfer::step(st, src::Kind::kDs18b20, true, 20.0f, 1000);
    xfer::Output o = xfer::step(st, src::Kind::kBle, true, 20.01f, 1000);
    TEST_ASSERT_FALSE(o.freeze);               // 0.01 < порога 0.02
    TEST_ASSERT_EQUAL_FLOAT(20.01f, o.value);
}

static void test_transfer_loss_of_value(void) {
    xfer::State st;
    xfer::step(st, src::Kind::kDs18b20, true, 20.0f, 1000);
    xfer::Output o = xfer::step(st, src::Kind::kDs18b20, false, 0.0f, 1000);
    TEST_ASSERT_FALSE(o.valid);
    TEST_ASSERT_FALSE(o.freeze);
}

void setUp(void) {}
void tearDown(void) {}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_ds_preferred);
    RUN_TEST(test_ble_fallback_to_ds);
    RUN_TEST(test_ble_reappear_requires_samples_and_time);
    RUN_TEST(test_ble_reappear_needs_time_even_with_samples);
    RUN_TEST(test_select_live_ble_is_immediate);
    RUN_TEST(test_ble_stale_falls_back);
    RUN_TEST(test_transfer_same_source_is_exact);
    RUN_TEST(test_transfer_slew_and_freeze);
    RUN_TEST(test_transfer_from_none_is_direct);
    RUN_TEST(test_transfer_small_difference_settles);
    RUN_TEST(test_transfer_loss_of_value);
    return UNITY_END();
}
