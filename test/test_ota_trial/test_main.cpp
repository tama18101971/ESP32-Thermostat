#include <unity.h>
#include "ota/littlefs_geometry.h"
#include "ota/trial.h"
#include "ota/probe.h"
#include "ota/ui_format.h"

using namespace th::ota;

void setUp() {}
void tearDown() {}

static void probe_requires_a_complete_nonempty_success_response() {
    auto healthy = [](const char* bytes) {
        ProbeHeaders headers;
        while (*bytes && !headers.complete()) headers.push(*bytes++);
        return headers.healthy();
    };
    TEST_ASSERT_TRUE(healthy("HTTP/1.1 200 OK\r\ncontent-length: 3492\r\n\r\n"));
    TEST_ASSERT_FALSE(healthy("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"));
    TEST_ASSERT_FALSE(healthy("HTTP/1.1 200 OK\r\nContent-Length: 300\r\n"));
    TEST_ASSERT_FALSE(healthy("HTTP/1.1 200 OK\r\n\r\n"));
    TEST_ASSERT_FALSE(healthy("HTTP/1.1 503 Busy\r\nContent-Length: 100\r\n\r\n"));
}

static void last_pass_and_journal_faults_restart_the_stable_window() {
    for (unsigned fault = 0; fault < 4; ++fault) {
        Trial trial;
        trial.begin(BootState::Pending, 0);
        TrialHealth health{true, true, false, 8192, 10};
        TEST_ASSERT_EQUAL_INT(Action::None, trial.update(4000, health.readiness(50000, 45000)));
        if (fault == 0) health.writeFailed = true;
        if (fault == 1) health.loopMs = loopDuration(65000, 62000, 10);
        if (fault == 2) health.largestBlock = 8191;
        if (fault == 3) health.httpReady = false;
        TEST_ASSERT_EQUAL_INT(Action::None, trial.update(65000, health.readiness(50000, 45000)));
        TEST_ASSERT_EQUAL_INT(Action::None, trial.update(66000, Readiness::Ready));
        TEST_ASSERT_EQUAL_INT(Action::None, trial.update(125999, Readiness::Ready));
        TEST_ASSERT_EQUAL_INT(Action::Confirm, trial.update(126000, Readiness::Ready));
    }
    TEST_ASSERT_EQUAL_UINT32(3000, loopDuration(100, UINT32_MAX-2899, 10));
    TEST_ASSERT_EQUAL_UINT32(3000, loopDuration(100, 95, 3000));
}

static void short_heap_dips_pause_but_never_confirm_a_trial() {
    Trial trial;
    TrialHealth h{true, true, false, 16000, 10};
    const auto ok = h.readiness(45000, 45000);
    const auto low = h.readiness(19428, 45000);
    trial.begin(BootState::Pending, 0);
    trial.update(5000, ok);
    trial.update(15000, low);
    trial.update(16000, ok);
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(66000, low));
    TEST_ASSERT_EQUAL_INT(Action::Confirm, trial.update(67000, ok));
    trial.begin(BootState::Pending, 0);
    trial.update(5000, ok);
    trial.update(64000, low);
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(66000, ok));
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(125999, ok));
    TEST_ASSERT_EQUAL_INT(Action::Confirm, trial.update(126000, ok));
    TEST_ASSERT_EQUAL_INT(Readiness::Waiting, h.readiness(8191, 45000));
    h.httpReady = false;
    TEST_ASSERT_EQUAL_INT(Readiness::Waiting, h.readiness(19428, 45000));
    trial.begin(BootState::Pending, 0);
    trial.update(1, ok);
    trial.update(59999, low);
    TEST_ASSERT_EQUAL_INT(Action::Rollback, trial.update(180000, low));
}

static void fresh_candidate_needs_sixty_continuous_seconds() {
    Trial trial;
    trial.begin(BootState::Pending, 0);
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(1000, Readiness::Ready));
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(46000, Readiness::Waiting));
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(47000, Readiness::Ready));
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(106999, Readiness::Ready));
    TEST_ASSERT_EQUAL_INT(Action::Confirm, trial.update(107000, Readiness::Ready));
    TEST_ASSERT_FALSE(trial.canUpdate());
    trial.confirmed();
    TEST_ASSERT_TRUE(trial.canUpdate());
}

static void uptime_wrap_and_interruptions_do_not_extend_deadline() {
    Trial trial;
    constexpr uint32_t start = UINT32_MAX - 1000;
    trial.begin(BootState::Pending, start);
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(start + 179999u, Readiness::Ready));
    TEST_ASSERT_EQUAL_INT(Action::Rollback, trial.update(start + 180000u, Readiness::Waiting));
    trial.diagnostic();
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(start + 181000u, Readiness::Critical));
    TEST_ASSERT_FALSE(trial.canUpdate());
}

static void normal_boot_and_unreadable_state_are_distinct() {
    Trial trial;
    trial.begin(BootState::Normal, 0);
    TEST_ASSERT_TRUE(trial.canUpdate());
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(200000, Readiness::Critical));
    trial.begin(BootState::Unreadable, 0);
    TEST_ASSERT_FALSE(trial.canUpdate());
    TEST_ASSERT_EQUAL_INT(Action::None, trial.update(200000, Readiness::Ready));
}

static void ui_selection_rejects_torn_record_and_orders_across_wrap() {
    UiSelection committed;
    committed.generation = UINT32_MAX;
    committed.active = Slot::A;
    strcpy(committed.activeId, "6.2.13-a");
    committed.seal();
    TEST_ASSERT_TRUE(committed.valid());

    UiSelection trial = committed;
    trial.generation = 0;
    trial.trial = 1;
    trial.other = Slot::B;
    strcpy(trial.otherId, "6.2.13-b");
    trial.seal();
    TEST_ASSERT_TRUE(trial.valid());
    TEST_ASSERT_TRUE(trial.newerThan(committed));
    TEST_ASSERT_EQUAL_STRING("6.2.13-a", trial.activeId);

    trial.active = Slot::B;
    TEST_ASSERT_FALSE(trial.valid());
    TEST_ASSERT_TRUE(committed.valid());
    TEST_ASSERT_EQUAL_HEX32(0xcbf43926, uiCrc32("123456789", 9));
}

static void ui_manifest_rejects_wrong_platform_duplicate_and_oversized_asset() {
    UiManifest package;
    memcpy(package.bytes, "THUI\x01\x01\x0b\x00\x01\x00\x01\x00", 12);
    memcpy(package.bytes + 12, "6.2.13-427a", 12);
    for (size_t i = 0; i < kFileCount; ++i) {
        package.bytes[36 + i * 40] = i;
        package.bytes[40 + i * 40] = 20;
    }
    TEST_ASSERT_TRUE(package.valid(1));
    TEST_ASSERT_EQUAL_UINT32(696, package.packageSize());
    TEST_ASSERT_FALSE(package.valid(2));
    package.bytes[36 + 2 * 40] = 1;
    TEST_ASSERT_FALSE(package.valid(1));
    package.bytes[36 + 2 * 40] = 2;
    package.bytes[40 + 3 * 40 + 3] = 1;
    TEST_ASSERT_FALSE(package.valid(1));
}

static void recovery_reads_relocated_superblock_and_checks_its_commit() {
    // Revision, magic tag, filename tag, relocated inline struct, then commit CRC.
    const uint8_t root[] = {
        0x06, 0x00, 0x00, 0x00, 0xf0, 0x0f, 0xff, 0xf7, 0x6c, 0x69, 0x74, 0x74,
        0x6c, 0x65, 0x66, 0x73, 0x0f, 0xe0, 0x04, 0x0e, 0x6c, 0x65, 0x64, 0x67,
        0x65, 0x72, 0x20, 0x00, 0x04, 0x1e, 0x01, 0x00, 0x02, 0x00, 0x00, 0x10,
        0x00, 0x00, 0xe0, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0xff, 0xff,
        0xff, 0x7f, 0xfe, 0x03, 0x00, 0x00, 0x70, 0x1f, 0xfc, 0x1c, 0xec, 0xae,
        0xa0, 0x65,
    };
    uint8_t image[kLittleFsRootPair];
    memset(image, 0xff, sizeof(image));
    memcpy(image + kLittleFsBlock, root, sizeof(root));
    TEST_ASSERT_TRUE(littleFsImageMatches(image, sizeof(image), 917504));
    TEST_ASSERT_FALSE(littleFsImageMatches(image, kLittleFsBlock, 917504));
    TEST_ASSERT_FALSE(littleFsImageMatches(image, sizeof(image), 1048576));
    image[kLittleFsBlock + sizeof(root) - 1] ^= 0x01;
    TEST_ASSERT_FALSE(littleFsImageMatches(image, sizeof(image), 917504));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(probe_requires_a_complete_nonempty_success_response);
    RUN_TEST(last_pass_and_journal_faults_restart_the_stable_window);
    RUN_TEST(fresh_candidate_needs_sixty_continuous_seconds);
    RUN_TEST(short_heap_dips_pause_but_never_confirm_a_trial);
    RUN_TEST(uptime_wrap_and_interruptions_do_not_extend_deadline);
    RUN_TEST(normal_boot_and_unreadable_state_are_distinct);
    RUN_TEST(ui_selection_rejects_torn_record_and_orders_across_wrap);
    RUN_TEST(ui_manifest_rejects_wrong_platform_duplicate_and_oversized_asset);
    RUN_TEST(recovery_reads_relocated_superblock_and_checks_its_commit);
    return UNITY_END();
}
