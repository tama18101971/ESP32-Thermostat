/**
 * test_ble_names — MAC, UTF-8/имя и таблица имён BLE-датчиков.
 * Те же функции, что проверяют PUT /api/ble/name и применяют команду.
 */
#include <unity.h>
#include <string.h>

#include "ble/ble_names.h"

using namespace th::ble;

static const uint8_t MAC[6] = {0xA4, 0xC1, 0x38, 0x5F, 0x23, 0x34};

static void test_parse_mac_ok(void) {
    uint8_t out[6];
    TEST_ASSERT_TRUE(parseMac("A4:C1:38:5F:23:34", out));
    TEST_ASSERT_TRUE(macEqual(out, MAC));
    TEST_ASSERT_TRUE(parseMac("a4:c1:38:5f:23:34", out));
    TEST_ASSERT_TRUE(macEqual(out, MAC));
}

static void test_parse_mac_rejects_bad_forms(void) {
    uint8_t out[6];
    TEST_ASSERT_FALSE(parseMac("A4-C1-38-5F-23-34", out));
    TEST_ASSERT_FALSE(parseMac("A4:C1:38:5F:23", out));
    TEST_ASSERT_FALSE(parseMac("A4:C1:38:5F:23:34:00", out));
    TEST_ASSERT_FALSE(parseMac("A4:C1:38:5F:23:3G", out));
    TEST_ASSERT_FALSE(parseMac("A4:C1:38:5F:23:3", out));
    TEST_ASSERT_FALSE(parseMac("", out));
    TEST_ASSERT_FALSE(parseMac(nullptr, out));
}

static void test_format_mac(void) {
    char s[18];
    formatMac(s, sizeof(s), MAC);
    TEST_ASSERT_EQUAL_STRING("A4:C1:38:5F:23:34", s);
}

static void test_default_name_uses_last_octets(void) {
    char s[32];
    NameTable::defaultName(MAC, s, sizeof(s));
    TEST_ASSERT_EQUAL_STRING("LYWSD03MMC 5F:23:34", s);
}

static void test_name_trim_and_utf8(void) {
    char out[TH_BLE_MAX_NAME_BYTES + 1];
    const char* utf = "  Кухня  ";
    const uint8_t n = normalizeName(utf, strlen(utf), out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT8(10, n);              // 5 букв кириллицы = 10 байт
    TEST_ASSERT_EQUAL_STRING("Кухня", out);
}

static void test_name_rejects_bad(void) {
    char out[TH_BLE_MAX_NAME_BYTES + 1];
    TEST_ASSERT_EQUAL_UINT8(0, normalizeName("", 0, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8(0, normalizeName("   ", 3, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8(0, normalizeName("a\"b", 3, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8(0, normalizeName("a\\b", 3, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8(0, normalizeName("a\x01" "b", 3, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8(0, normalizeName("1234567890123456789012345", 25,
                                             out, sizeof(out)));
    // Обрезанная UTF-8 последовательность (0xD0 без второго байта).
    const char broken[1] = {(char)0xD0};
    TEST_ASSERT_EQUAL_UINT8(0, normalizeName(broken, 1, out, sizeof(out)));
}

static void test_name_exactly_max(void) {
    char out[TH_BLE_MAX_NAME_BYTES + 1];
    const char* s = "123456789012345678901234";   // 24
    TEST_ASSERT_EQUAL_UINT8(TH_BLE_MAX_NAME_BYTES,
                            normalizeName(s, 24, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING(s, out);
}

static void test_table_set_find_and_name_of(void) {
    NameTable t;
    t.reset();
    TEST_ASSERT_TRUE(t.set(MAC, "Кухня", 10));

    const NameEntry* e = t.find(MAC);
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_EQUAL_UINT8(10, e->len);

    char s[TH_BLE_MAX_NAME_BYTES + 1];
    bool custom = false;
    t.nameOf(MAC, s, sizeof(s), &custom);
    TEST_ASSERT_TRUE(custom);
    TEST_ASSERT_EQUAL_STRING("Кухня", s);

    uint8_t other[6] = {0, 0, 0, 0, 0, 1};
    t.nameOf(other, s, sizeof(s), &custom);
    TEST_ASSERT_FALSE(custom);
    TEST_ASSERT_EQUAL_STRING("LYWSD03MMC 00:00:01", s);
    TEST_ASSERT_EQUAL_INT8(0, t.indexOf(MAC));
    TEST_ASSERT_EQUAL_INT8(-1, t.indexOf(other));
}

static void test_table_update_existing_does_not_grow(void) {
    NameTable t;
    t.reset();
    TEST_ASSERT_TRUE(t.set(MAC, "one", 3));
    TEST_ASSERT_TRUE(t.set(MAC, "two", 3));
    TEST_ASSERT_EQUAL_UINT8(1, t.count());
    TEST_ASSERT_EQUAL_STRING("two", t.find(MAC)->name);
}

static void test_table_full_and_remove(void) {
    NameTable t;
    t.reset();
    for (uint8_t i = 0; i < TH_BLE_MAX_NAMES; i++) {
        uint8_t mac[6] = {0, 0, 0, 0, 0, i};
        TEST_ASSERT_TRUE(t.set(mac, "n", 1));
    }
    uint8_t extra[6] = {0, 0, 0, 0, 0, 0xEE};
    TEST_ASSERT_FALSE(t.set(extra, "n", 1));

    uint8_t first[6] = {0, 0, 0, 0, 0, 0};
    t.remove(first);
    TEST_ASSERT_EQUAL_UINT8(TH_BLE_MAX_NAMES - 1, t.count());
    TEST_ASSERT_TRUE(t.set(extra, "n", 1));
    TEST_ASSERT_EQUAL_UINT8(TH_BLE_MAX_NAMES, t.count());
}

void setUp(void) {}
void tearDown(void) {}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_parse_mac_ok);
    RUN_TEST(test_parse_mac_rejects_bad_forms);
    RUN_TEST(test_format_mac);
    RUN_TEST(test_default_name_uses_last_octets);
    RUN_TEST(test_name_trim_and_utf8);
    RUN_TEST(test_name_rejects_bad);
    RUN_TEST(test_name_exactly_max);
    RUN_TEST(test_table_set_find_and_name_of);
    RUN_TEST(test_table_update_existing_does_not_grow);
    RUN_TEST(test_table_full_and_remove);
    return UNITY_END();
}
