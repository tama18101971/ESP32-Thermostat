#include <unity.h>
#include "history/relay_usage.h"

using th::RelayUsage;

static void expectMinutes(const RelayUsage& relay, unsigned on, unsigned off) {
    const auto usage = relay.minutes();
    TEST_ASSERT_EQUAL_UINT16(on, usage.on);
    TEST_ASSERT_EQUAL_UINT16(off, usage.off);
}

static void test_partial_startup_counts_current_phase() {
    RelayUsage relay;
    relay.begin(10);
    expectMinutes(relay, 0, 0);
    relay.setRelay(true, 30010);
    relay.advance(120010);
    expectMinutes(relay, 1, 1);
    relay.setRelay(false, 120010);
    relay.advance(180010);
    expectMinutes(relay, 1, 2);
}

static void test_off_minutes_stay_constant_during_heating() {
    RelayUsage relay;
    relay.begin(0);
    relay.setRelay(true, 330000);
    relay.advance(750000);
    expectMinutes(relay, 7, 6);
    relay.advance(789000);
    expectMinutes(relay, 8, 6);
    relay.advance(86400000);
    expectMinutes(relay, 1434, 6);
}

static void test_full_day_changes_only_at_minute_boundaries() {
    RelayUsage relay;
    relay.begin(100);
    relay.setRelay(true, 60100);
    relay.advance(86400100);
    expectMinutes(relay, 1439, 1);
    relay.advance(86460100 - 1);
    expectMinutes(relay, 1439, 1);
    relay.advance(86460100);
    expectMinutes(relay, 1440, 0);
    relay.setRelay(false, 86460100);
    relay.advance(86520100);
    expectMinutes(relay, 1439, 1);
}

static void test_seconds_are_carried_across_minutes() {
    RelayUsage relay;
    relay.begin(0);
    for (uint32_t i = 0; i < 1440; ++i) {
        relay.setRelay(true, i * 60000);
        relay.setRelay(false, i * 60000 + 30500);
    }
    relay.advance(86400000);
    expectMinutes(relay, 732, 708);
}

static void test_millis_wrap_and_long_constant_interval() {
    RelayUsage relay;
    constexpr uint32_t start = UINT32_MAX - 59999;
    relay.begin(start);
    relay.setRelay(true, start + 60000u);
    relay.advance(start + 120000u);
    expectMinutes(relay, 1, 1);
    relay.advance(start + 3 * 86400000u + 12345);
    expectMinutes(relay, 1440, 0);
    relay.begin(100);
    relay.advance(60100);
    expectMinutes(relay, 0, 1);
}

void setUp() {}
void tearDown() {}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_partial_startup_counts_current_phase);
    RUN_TEST(test_off_minutes_stay_constant_during_heating);
    RUN_TEST(test_full_day_changes_only_at_minute_boundaries);
    RUN_TEST(test_seconds_are_carried_across_minutes);
    RUN_TEST(test_millis_wrap_and_long_constant_interval);
    return UNITY_END();
}
