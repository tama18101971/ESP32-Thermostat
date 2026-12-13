#include <unity.h>
#include "storage/storage.cpp"  // The native environment excludes firmware sources.
#include "storage/flash_wear.cpp"
#include "ble/ble_service.cpp"
#include "history/history.cpp"
#include "schedule/schedule.cpp"
#include "settings/settings.cpp"
#include "temperature/temp_source.h"

uint32_t g_fakeMillis;

namespace {
uint8_t flash[16 * 4096];
uint32_t journalCalls;
uint32_t statsCalls;
uint32_t erases[16];
uint32_t capacity;
uint32_t failAt;
uint32_t failStatsAt;
bool failFrom;
size_t tornBytes;

bool faultAt(uint32_t offset) {
    if (offset >= 8 * 4096) {
        return ++statsCalls == failStatsAt;
    }
    ++journalCalls;
    return failFrom ? journalCalls >= failAt : journalCalls == failAt;
}
}

namespace tlog {
void printf(Level, const char*, const char*, ...) {}
}

namespace port {
void lockAcquire() {}
void lockRelease() {}
uint32_t sysFreeHeap() { return 64 * 1024; }
bool bleBegin() { return false; }
bool bleStartScan(uint32_t) { return false; }
void bleStopScan() {}
bool bleSessionDone() { return false; }
bool blePopAdv(BleAdv&) { return false; }
uint32_t bleDropped() { return 0; }

FlashJournal& flashJournal() {
    static FlashJournal driver;
    return driver;
}
bool FlashJournal::begin() {
    capacity_ = capacity;
    base_ = 0x3F0000;
    blockSize_ = 4096;
    return ready_ = true;
}
bool FlashJournal::wearAreaAvailable() const { return capacity_ == 16u * 4096u; }
bool FlashJournal::read(uint32_t offset, void* dst, size_t len) const {
    if (!inRange(offset, len)) return false;
    memcpy(dst, flash + offset, len);
    return true;
}
bool FlashJournal::write(uint32_t offset, const void* src, size_t len) {
    if (!inRange(offset, len)) return false;
    const bool fail = faultAt(offset);
    if (fail && len > tornBytes) len = tornBytes;
    for (size_t i = 0; i < len; ++i) flash[offset + i] &= static_cast<const uint8_t*>(src)[i];
    return !fail;
}
bool FlashJournal::eraseBlock(uint32_t slot) {
    const uint32_t offset = slot * blockSize_;
    if (!inRange(offset, blockSize_)) return false;
    if (faultAt(offset)) return false;
    ++erases[slot];
    memset(flash + offset, 0xFF, blockSize_);
    return true;
}
}

namespace th {
Clock& clock() {
    static Clock offline;
    return offline;
}
namespace web {
bool wifiScanInProgress() { return false; }
}
namespace safety {
bool otaLocked() { return false; }
}
}

void setUp() {
    memset(flash, 0xFF, sizeof(flash));
    memset(erases, 0, sizeof(erases));
    capacity = sizeof(flash);
    g_fakeMillis = journalCalls = statsCalls = failAt = 0;
    failStatsAt = 0;
    failFrom = false;
    tornBytes = 1;
}
void tearDown() {}

static void backs_off_all_writers_after_a_physical_failure() {
    for (uint32_t failingCall = 1; failingCall <= 4; ++failingCall) {
        setUp();
        th::Storage store;
        TEST_ASSERT_TRUE(store.begin());
        failAt = failingCall;
        failFrom = true;
        g_fakeMillis = UINT32_MAX - 9000;
        uint32_t value = 42;
        TEST_ASSERT_FALSE(store.write(th::REC_SETTINGS, &value, sizeof(value)));
        TEST_ASSERT_EQUAL_UINT32(failingCall, journalCalls);
        const uint32_t delays[] = {10000, 30000, 60000, 300000, 900000, 900000};
        for (const uint32_t delay : delays) {
            const uint32_t calls = journalCalls;
            g_fakeMillis += delay - 1;
            TEST_ASSERT_FALSE(store.write(th::REC_RUNTIME, &value, sizeof(value)));
            TEST_ASSERT_EQUAL_UINT32_MESSAGE(calls, journalCalls, "Another writer reached the driver before the retry");
            ++g_fakeMillis;
            TEST_ASSERT_FALSE(store.write(th::REC_SETTINGS, &value, sizeof(value)));
            TEST_ASSERT_EQUAL_UINT32(calls + 1, journalCalls);
        }
        failFrom = false;
        g_fakeMillis += 900000;
        ++value;
        TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, &value, sizeof(value)));
        TEST_ASSERT_TRUE(store.write(th::REC_RUNTIME, &value, sizeof(value)));
    }
}

static void tracks_ten_thousand_erases_across_both_banks_and_reboot() {
    th::Storage store;
    TEST_ASSERT_TRUE(store.begin());
    TEST_ASSERT_FALSE(store.wearInfo().available);
    for (unsigned i = 0; i < 1250; ++i) TEST_ASSERT_TRUE(store.eraseAll());
    TEST_ASSERT_EQUAL_UINT32(10000, store.erases());
    TEST_ASSERT_GREATER_THAN_UINT32(0, erases[11]);
    TEST_ASSERT_GREATER_THAN_UINT32(0, erases[12]);
    TEST_ASSERT_EQUAL_UINT32(155, erases[11] + erases[12]);

    th::Storage rebooted;
    const uint32_t calls = statsCalls + journalCalls;
    TEST_ASSERT_TRUE(rebooted.begin());
    TEST_ASSERT_EQUAL_UINT32(calls, statsCalls + journalCalls);
    TEST_ASSERT_EQUAL_UINT32(0, rebooted.erases());
    const auto& wear = rebooted.wearInfo();
    TEST_ASSERT_TRUE(wear.available);
    TEST_ASSERT_FALSE(wear.incomplete);
    TEST_ASSERT_EQUAL_UINT32_ARRAY(erases, wear.sectors, 8);
    TEST_ASSERT_EQUAL_UINT32(erases[11] + erases[12], wear.statsErases);
}

static void keeps_confirmed_wear_snapshot_when_replacement_is_torn() {
    th::Storage store;
    TEST_ASSERT_TRUE(store.begin());
    for (unsigned i = 0; i < 16; ++i) TEST_ASSERT_TRUE(store.eraseAll());
    failStatsAt = statsCalls + 3;  // Erase spare, write body, fail commit.
    TEST_ASSERT_TRUE(store.eraseAll());
    TEST_ASSERT_TRUE(store.wearInfo().error);
    TEST_ASSERT_EQUAL_UINT32(failStatsAt, statsCalls);

    th::Storage rebooted;
    TEST_ASSERT_TRUE(rebooted.begin());
    TEST_ASSERT_TRUE(rebooted.wearInfo().available);
    TEST_ASSERT_TRUE(rebooted.wearInfo().incomplete);
    for (const auto count : rebooted.wearInfo().sectors) TEST_ASSERT_EQUAL_UINT32(16, count);
    TEST_ASSERT_TRUE(rebooted.eraseAll());
    TEST_ASSERT_EQUAL_UINT32(17, rebooted.wearInfo().sectors[0]);
}

static void leaves_unknown_wear_data_and_esp8266_tail_alone() {
    flash[12 * 4096 + 127] = 0xA5;
    th::Storage store;
    TEST_ASSERT_TRUE(store.begin());
    TEST_ASSERT_TRUE(store.wearInfo().error);
    TEST_ASSERT_TRUE(store.eraseAll());
    TEST_ASSERT_EQUAL_UINT8(0xA5, flash[12 * 4096 + 127]);
    TEST_ASSERT_EQUAL_UINT32(0, statsCalls);

    capacity = 8 * 4096;
    TEST_ASSERT_TRUE(store.begin());
    TEST_ASSERT_TRUE(store.eraseAll());
    TEST_ASSERT_FALSE(store.wearInfo().available);
    TEST_ASSERT_FALSE(store.wearInfo().error);
    TEST_ASSERT_EQUAL_UINT32(0, statsCalls);
}

static void flags_a_journal_rotation_without_a_wear_checkpoint() {
    th::Storage store;
    TEST_ASSERT_TRUE(store.begin());
    uint8_t value[192]{};
    for (uint8_t i = 0; i < 19; ++i) {
        value[0] = i;
        TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, value, sizeof(value)));
    }
    // A previous firmware can rotate the journal while leaving the wear area intact.
    uint8_t checkpoint[8192];
    memcpy(checkpoint, flash + 11 * 4096, sizeof(checkpoint));
    ++value[0];
    TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, value, sizeof(value)));
    memcpy(flash + 11 * 4096, checkpoint, sizeof(checkpoint));

    th::Storage rebooted;
    TEST_ASSERT_TRUE(rebooted.begin());
    TEST_ASSERT_TRUE(rebooted.wearInfo().available);
    TEST_ASSERT_TRUE(rebooted.wearInfo().incomplete);
    TEST_ASSERT_TRUE(rebooted.read(th::REC_SETTINGS, value, sizeof(value)));
    TEST_ASSERT_EQUAL_UINT8(19, value[0]);
}

static void skips_identical_values_even_at_the_end_of_a_full_sector() {
    th::Storage store;
    TEST_ASSERT_TRUE(store.begin());
    uint8_t value[192]{};
    for (uint8_t i = 0; i < 19; ++i) {
        value[0] = i;
        TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, value, sizeof(value)));
    }
    const uint32_t calls = journalCalls + statsCalls;
    const uint32_t sequence = store.sequence();
    for (unsigned i = 0; i < 1000; ++i) {
        TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, value, sizeof(value)));
    }
    TEST_ASSERT_EQUAL_UINT32(calls, journalCalls + statsCalls);
    TEST_ASSERT_EQUAL_UINT32(sequence, store.sequence());
    TEST_ASSERT_EQUAL_UINT32(19, store.writes());

    ++value[0];
    TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, value, sizeof(value)));
    --value[0];
    TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, value, sizeof(value)));
    th::Storage rebooted;
    TEST_ASSERT_TRUE(rebooted.begin());
    uint8_t saved[sizeof(value)];
    TEST_ASSERT_TRUE(rebooted.read(th::REC_SETTINGS, saved, sizeof(saved)));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(value, saved, sizeof(value));
}

static void keeps_previous_value_until_rotation_commits() {
    for (uint32_t cut = 2; cut <= 6; ++cut) {
        setUp();
        th::Storage store;
        TEST_ASSERT_TRUE(store.begin());
        uint8_t value[192]{};
        for (uint8_t i = 0; i < 19; ++i) {
            value[0] = i;
            TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, value, sizeof(value)));
        }
        uint32_t other = 42;
        TEST_ASSERT_TRUE(store.write(th::REC_RUNTIME, &other, sizeof(other)));
        const uint32_t expected = value[0];
        ++value[0];
        failAt = journalCalls + cut;
        TEST_ASSERT_FALSE(store.write(th::REC_SETTINGS, value, sizeof(value)));
        --value[0];
        TEST_ASSERT_FALSE(store.write(th::REC_SETTINGS, value, sizeof(value)));

        th::Storage rebooted;
        TEST_ASSERT_TRUE(rebooted.begin());
        TEST_ASSERT_TRUE(rebooted.read(th::REC_SETTINGS, value, sizeof(value)));
        TEST_ASSERT_EQUAL_UINT8(expected, value[0]);
        uint32_t savedOther;
        TEST_ASSERT_TRUE(rebooted.read(th::REC_RUNTIME, &savedOther, sizeof(savedOther)));
        TEST_ASSERT_EQUAL_UINT32(other, savedOther);
    }
}

static void repairs_a_corrupt_latest_record_even_if_its_fallback_matches() {
    th::Storage store;
    TEST_ASSERT_TRUE(store.begin());
    uint32_t value = 33;
    TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, &value, sizeof(value)));
    ++value;
    TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, &value, sizeof(value)));
    // Corrupt the second record body while keeping its header and sequence.
    flash[STORAGE_SLOT_HDR_SIZE + 2 * sizeof(th::RecordHeader) + sizeof(value)] = 0;

    TEST_ASSERT_TRUE(store.begin());
    TEST_ASSERT_TRUE(store.read(th::REC_SETTINGS, &value, sizeof(value)));
    TEST_ASSERT_EQUAL_UINT32(33, value);
    const uint32_t calls = journalCalls;
    TEST_ASSERT_TRUE(store.write(th::REC_SETTINGS, &value, sizeof(value)));
    TEST_ASSERT_TRUE(journalCalls > calls);
    TEST_ASSERT_EQUAL_UINT32(0, store.duplicateWrites());
}

static void restores_ble_choice_even_with_a_working_ds18b20() {
    auto& store = th::storage();
    TEST_ASSERT_TRUE(store.begin());
    const uint8_t mac[6] = {0xA4, 0xC1, 0x38, 0xDE, 0xAD, 0x42};
    th::BleNamesPayload names{};
    names.structureVersion = BLE_NAMES_VERSION;
    names.count = 1;
    memcpy(names.entries[0].mac, mac, sizeof(mac));
    memcpy(names.entries[0].name, "Room", 4);
    names.entries[0].len = 4;
    TEST_ASSERT_TRUE(store.write(th::REC_BLE_NAMES, &names, sizeof(names)));

    th::ble::Service selected;
    selected.begin(g_fakeMillis);
    selected.loadNames();
    TEST_ASSERT_FALSE(selected.preferredBle());
    TEST_ASSERT_TRUE(selected.selectBle(mac));

    const uint32_t writes = journalCalls + statsCalls;
    TEST_ASSERT_TRUE(store.begin());
    th::ble::Service rebooted;
    rebooted.begin(g_fakeMillis);
    rebooted.loadNames();
    TEST_ASSERT_TRUE(rebooted.preferredBle());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(mac, rebooted.preferredMac(), sizeof(mac));
    TEST_ASSERT_EQUAL_UINT32(writes, journalCalls + statsCalls);

    th::src::State selector;
    th::src::setPreferred(selector, rebooted.preferredBle());
    th::src::Input reading{};
    reading.ds18Valid = true;
    TEST_ASSERT_TRUE(th::src::step(selector, reading).active == th::src::Kind::kDs18b20);
    reading.bleLive = reading.bleNewSample = true;
    for (unsigned i = 0; i <= TH_BLE_RESTORE_SAMPLES; ++i) {
        reading.nowMs += TH_BLE_RESTORE_MIN_MS;
        th::src::step(selector, reading);
    }
    TEST_ASSERT_TRUE(selector.active == th::src::Kind::kBle);

    failAt = journalCalls + 1;
    TEST_ASSERT_FALSE(rebooted.selectDs18b20());
    TEST_ASSERT_TRUE(rebooted.preferredBle());
    g_fakeMillis += TH_BLE_NAMES_SAVE_RETRY_MS;
    rebooted.tick(g_fakeMillis);
    TEST_ASSERT_TRUE(rebooted.preferredBle());
    TEST_ASSERT_TRUE(rebooted.selectDs18b20());
    TEST_ASSERT_TRUE(store.begin());
    selected.begin(g_fakeMillis);
    selected.loadNames();
    TEST_ASSERT_FALSE(selected.preferredBle());
}

static void restores_latest_deferred_settings_mqtt_schedule_and_cycles() {
    auto& store = th::storage();
    TEST_ASSERT_TRUE(store.begin());
    th::SettingsStore config;
    config.begin();
    th::ScheduleManager timetable;
    timetable.begin();
    th::CycleHistory cycles;
    cycles.begin();
    uint32_t first = millis();

    config.setSetpoint(21.0f);
    th::MqttSettings mqtt{};
    strcpy(mqtt.host, "previous");
    mqtt.enabled = true;
    config.setMqtt(mqtt);
    timetable.setEnabled(true);
    g_fakeMillis = first + TH_CYCLE_SAVE_MIN_GAP_MS;
    TEST_ASSERT_TRUE(cycles.addHeating(1800, millis(), 0, 0));
    failAt = journalCalls + 1;
    failFrom = true;
    config.tick(millis());
    timetable.tick(millis());
    cycles.tick(millis());
    TEST_ASSERT_EQUAL_UINT32(failAt, journalCalls);
    TEST_ASSERT_FALSE(config.setNetwork("failed-network", "", "device"));

    config.setSetpoint(22.0f);
    strcpy(mqtt.host, "latest");
    config.setMqtt(mqtt);
    timetable.setEnabled(false);
    g_fakeMillis += 11000;
    config.tick(millis());
    timetable.tick(millis());
    TEST_ASSERT_EQUAL_UINT32(failAt, journalCalls);
    g_fakeMillis = first + 2 * TH_CYCLE_SAVE_MIN_GAP_MS;
    TEST_ASSERT_TRUE(cycles.addHeating(2400, millis(), 0, 0));
    failFrom = false;
    config.tick(millis());
    timetable.tick(millis());
    cycles.tick(millis());
    TEST_ASSERT_TRUE(store.begin());
    th::SettingsStore restored;
    restored.begin();
    TEST_ASSERT_EQUAL_FLOAT(22.0f, restored.setpoint());
    TEST_ASSERT_EQUAL_STRING("latest", restored.mqtt().host);
    char ssid[33];
    restored.getNetwork(ssid, sizeof(ssid), nullptr, 0, nullptr, 0);
    TEST_ASSERT_TRUE(strcmp(ssid, "failed-network") != 0);
    timetable.begin();
    TEST_ASSERT_FALSE(timetable.enabled());
    TEST_ASSERT_TRUE(store.exists(th::REC_SCHEDULE));
    cycles.begin();
    TEST_ASSERT_EQUAL_UINT32(2400, cycles.lastHeating());
}

static void full_graph_page_recovers_without_waiting_another_hour() {
    auto& store = th::storage();
    TEST_ASSERT_TRUE(store.begin());
    th::GraphHistory graph;
    graph.begin();
    g_fakeMillis = 1;
    graph.tick(millis());
    failAt = journalCalls + 1;
    failFrom = true;
    for (unsigned i = 0; i < TH_GRAPH_PAGE_HOURS + 1; ++i) {
        g_fakeMillis += TH_GRAPH_PERSIST_MS;
        graph.tick(millis());
    }
    TEST_ASSERT_EQUAL_UINT16(TH_GRAPH_PAGE_HOURS, graph.persistedCount());
    failFrom = false;
    g_fakeMillis += 30000;
    graph.tick(millis());
    TEST_ASSERT_EQUAL_UINT32(1, graph.persistCount());
    TEST_ASSERT_TRUE(store.begin());
    graph.begin();
    TEST_ASSERT_EQUAL_UINT16(TH_GRAPH_PAGE_HOURS, graph.persistedCount());
    th::GraphHour oldest{};
    TEST_ASSERT_TRUE(graph.persistedGet(0, oldest));
    TEST_ASSERT_EQUAL_UINT16(1, oldest.hourIdx);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(backs_off_all_writers_after_a_physical_failure);
    RUN_TEST(tracks_ten_thousand_erases_across_both_banks_and_reboot);
    RUN_TEST(keeps_confirmed_wear_snapshot_when_replacement_is_torn);
    RUN_TEST(leaves_unknown_wear_data_and_esp8266_tail_alone);
    RUN_TEST(flags_a_journal_rotation_without_a_wear_checkpoint);
    RUN_TEST(skips_identical_values_even_at_the_end_of_a_full_sector);
    RUN_TEST(keeps_previous_value_until_rotation_commits);
    RUN_TEST(repairs_a_corrupt_latest_record_even_if_its_fallback_matches);
    RUN_TEST(restores_ble_choice_even_with_a_working_ds18b20);
    RUN_TEST(restores_latest_deferred_settings_mqtt_schedule_and_cycles);
    RUN_TEST(full_graph_page_recovers_without_waiting_another_hour);
    return UNITY_END();
}
