#include <unity.h>

// Native не компилирует src. Подключаем реализацию кольца без Flash и Serial.
#include "../../src/history/graph_ring.cpp"

using th::GraphHistory;
using th::GraphPoint;

static constexpr uint32_t kInterval = TH_GRAPH_SLOT_SEC;

static void sensorTick(GraphHistory& graph, uint32_t uptimeSec, bool fresh) {
    if (fresh && graph.needsSample(uptimeSec)) {
        graph.sample(uptimeSec, 23.75f, 23.5f, 24.0f, true, 1);
    }
}

static uint32_t pointTime(const GraphHistory& graph, uint16_t index) {
    GraphPoint point{};
    TEST_ASSERT_TRUE(graph.get(index, point));
    return graph.uptimeSec(point);
}

static void test_late_tick_keeps_consecutive_slots() {
    GraphHistory graph;
    // Начинаем в конце слота, как в момент разрыва. Старому таймеру
    // на тике 329099 не хватало 1 мс, поэтому он записывал сразу 329100.
    for (uint32_t tick = 328799; tick <= 329100; ++tick) {
        const uint32_t nowMs = tick * 1000 + (tick == 328799 ? 1u : 0u);
        sensorTick(graph, nowMs / 1000, true);
    }
    TEST_ASSERT_EQUAL_UINT16(3, graph.count());
    TEST_ASSERT_EQUAL_UINT32(328500u, pointTime(graph, 0));
    TEST_ASSERT_EQUAL_UINT32(328800u, pointTime(graph, 1));
    TEST_ASSERT_EQUAL_UINT32(329100u, pointTime(graph, 2));
}

static void test_recovery_fills_current_slot_only() {
    GraphHistory graph;
    sensorTick(graph, 1, true);
    for (uint32_t tick = kInterval; tick < 2 * kInterval + 4; ++tick) {
        sensorTick(graph, tick, false);
    }
    TEST_ASSERT_EQUAL_UINT16(1, graph.count());
    sensorTick(graph, 2 * kInterval + 4, true);
    sensorTick(graph, 2 * kInterval + 5, true);
    graph.sample(2 * kInterval + 6, 30.0f, 30.0f, 30.0f, false, 2);

    TEST_ASSERT_EQUAL_UINT16(2, graph.count());
    TEST_ASSERT_EQUAL_UINT32(0, pointTime(graph, 0));
    TEST_ASSERT_EQUAL_UINT32(2 * kInterval, pointTime(graph, 1));
    GraphPoint point{};
    TEST_ASSERT_TRUE(graph.get(1, point));
    TEST_ASSERT_EQUAL_INT16(2375, point.raw);
    TEST_ASSERT_EQUAL_INT16(2350, point.filt);
    TEST_ASSERT_EQUAL_INT16(2400, point.setp);
    TEST_ASSERT_EQUAL_UINT8(1, point.relay);
    TEST_ASSERT_EQUAL_UINT8(1, point.mode);
}

static void test_ring_stays_ordered_after_several_days() {
    GraphHistory graph;
    constexpr uint32_t kLastSlot = 5 * 24 * 3600 / kInterval;
    for (uint32_t slot = 0; slot <= kLastSlot; ++slot) {
        sensorTick(graph, slot * kInterval + slot % 37, true);
        sensorTick(graph, slot * kInterval + 298, true);
    }
    TEST_ASSERT_EQUAL_UINT16(graph.capacity(), graph.count());
    const uint32_t firstSlot = kLastSlot + 1 - graph.capacity();
    for (uint16_t i = 0; i < graph.count(); ++i) {
        TEST_ASSERT_EQUAL_UINT32((firstSlot + i) * kInterval, pointTime(graph, i));
    }
}

static void test_slot_rollover_preserves_absolute_time() {
    GraphHistory graph;
    constexpr uint32_t kFirstSlotOfNextEpoch = 65536u;
    sensorTick(graph, kFirstSlotOfNextEpoch * kInterval - 1, true);
    TEST_ASSERT_EQUAL_UINT32((kFirstSlotOfNextEpoch - 1) * kInterval, pointTime(graph, 0));
    sensorTick(graph, kFirstSlotOfNextEpoch * kInterval, true);
    sensorTick(graph, (kFirstSlotOfNextEpoch + 1) * kInterval + 8, true);
    TEST_ASSERT_EQUAL_UINT16(2, graph.count());
    TEST_ASSERT_EQUAL_UINT32(kFirstSlotOfNextEpoch * kInterval, pointTime(graph, 0));
    TEST_ASSERT_EQUAL_UINT32((kFirstSlotOfNextEpoch + 1) * kInterval, pointTime(graph, 1));

    // Валидное показание после долгой паузы может попасть в слот с той же
    // 16-битной меткой, что и у последней записи.
    constexpr uint32_t kAfterPause = 3 * kFirstSlotOfNextEpoch + 1;
    sensorTick(graph, kAfterPause * kInterval + 5, true);
    TEST_ASSERT_EQUAL_UINT16(1, graph.count());
    TEST_ASSERT_EQUAL_UINT32(kAfterPause * kInterval, pointTime(graph, 0));
}

void setUp() {}
void tearDown() {}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_late_tick_keeps_consecutive_slots);
    RUN_TEST(test_recovery_fills_current_slot_only);
    RUN_TEST(test_ring_stays_ordered_after_several_days);
    RUN_TEST(test_slot_rollover_preserves_absolute_time);
    return UNITY_END();
}
