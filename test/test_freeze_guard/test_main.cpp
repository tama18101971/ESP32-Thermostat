/**
 * test_freeze_guard — нативная проверка чистой арифметики антизаморозки
 * [FREEZE] (src/thermostat/freeze_guard.h).
 *
 * Что проверяется:
 *   1. Копилка Offset: валидность после TH_FREEZE_K_MIN_SAMPLES, медиана,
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
#include "thermostat/freeze_guard.h"

void setUp(void) {}
void tearDown(void) {}

// --- Offset: валидность и медиана -----------------------------------------

// ВАЖНО: TH_FREEZE_K_SAMPLES / TH_FREEZE_K_MIN_SAMPLES — ОБЫЧНЫЕ #define из
// freeze_guard.h, а не члены namespace: препроцессор заменяет их везде,
// поэтому через th::fz:: их квалифицировать нельзя.

void test_offset_not_valid_below_min_samples(void) {
    th::fz::Offset k;
    for (int i = 0; i < TH_FREEZE_K_MIN_SAMPLES - 1; i++) k.add(3900);
    TEST_ASSERT_FALSE(k.valid());
}

void test_offset_valid_at_min_samples(void) {
    th::fz::Offset k;
    for (int i = 0; i < TH_FREEZE_K_MIN_SAMPLES; i++) k.add(3900);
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
    // Кольцо на TH_FREEZE_K_SAMPLES выборок: после 40 добавок остались
    // последние 32 (значения 1008..1039), и медиана отражает их, а не
    // первоначальные 1000..1007.
    th::fz::Offset k;
    for (int i = 0; i < 40; i++) k.add((int16_t)(1000 + i)); // 1000..1039
    TEST_ASSERT_TRUE(k.valid());
    TEST_ASSERT_EQUAL_INT32(1023, k.median()); // (32-1)/2-я из 1008..1039
}

void test_offset_reset_requires_new_samples(void) {
    th::fz::Offset k;
    for (int i = 0; i < TH_FREEZE_K_MIN_SAMPLES; i++) k.add(3900);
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
    for (int i = 0; i < TH_FREEZE_K_MIN_SAMPLES; i++) k.add(3935);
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

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_offset_not_valid_below_min_samples);
    RUN_TEST(test_offset_valid_at_min_samples);
    RUN_TEST(test_offset_median_ignores_single_outlier);
    RUN_TEST(test_offset_ring_evicts_oldest);
    RUN_TEST(test_offset_reset_requires_new_samples);
    RUN_TEST(test_trigger_below_threshold);
    RUN_TEST(test_trigger_at_and_above_threshold);
    RUN_TEST(test_release_requires_full_margin);
    RUN_TEST(test_end_to_end_calibrate_trigger_release);
    return UNITY_END();
}
