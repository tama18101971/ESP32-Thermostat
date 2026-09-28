/**
 * test_algorithm_equivalence — ДОКАЗАТЕЛЬСТВО, что новая реализация
 * математически эквивалентна оригинальному Arduino-скетчу.
 *
 * Что сравнивается и с чем:
 *
 *   ЭТАЛОН (оригинал, из E:\PlatformIO\Projects\Thermostat):
 *     ref/GyverRelay.h  + ref/GyverRelay.cpp   — библиотека GyverRelay 2.1
 *     ref/median3.h                             — GyverFilters GMedian3
 *     ref/kalman.h                              — GyverFilters GKalman
 *     Файлы скопированы ДОСЛОВНО и не редактировались.
 *
 *   РЕАЛИЗАЦИЯ (этот проект):
 *     src/thermostat/thermostat.h  -> class th::GyverRelayPort
 *     src/filters/filters.h        -> class th::Median3, class th::Kalman
 *
 * Сравнение побитовое: float сравнивается по битам (memcmp), а не «примерно».
 * Это гарантирует, что не изменились ни порядок операций, ни точность.
 *
 * Запуск:  pio test -e native
 */

#include <unity.h>

// --- Эталон (оригинальные библиотеки) ---
#include "ref/GyverRelay.h"
#include "ref/median3.h"
#include "ref/kalman.h"

// --- Реализация в этом проекте ---
#include "filters/filters.h"
#include "thermostat/thermostat.h"
// Чистая логика часового агрегата графика: тест вызывает тот же код,
// что работает в прошивке (см. graph_agg.h).
#include "history/graph_agg.h"

#include <string.h>

// Управляемое время для millis() в заглушке Arduino.h
uint32_t g_fakeMillis = 0;

// Детерминированный ГПСЧ, чтобы тесты были воспроизводимы.
static uint32_t rngState = 0x12345678u;
static uint32_t nextRand() {
    rngState ^= rngState << 13;
    rngState ^= rngState >> 17;
    rngState ^= rngState << 5;
    return rngState;
}
static float nextTemp() {
    // Температура 15..30 °C с небольшим шумом — реалистичный диапазон.
    return 15.0f + (float)(nextRand() % 15000) / 1000.0f;
}

static bool bitsEqual(float a, float b) {
    uint32_t ua, ub;
    memcpy(&ua, &a, 4);
    memcpy(&ub, &b, 4);
    return ua == ub;
}

// ===========================================================================
//  1. GMedian3
// ===========================================================================
static void test_median3_bit_exact(void) {
    // ЭТАЛОН объявлен static: в оригинальном скетче medianFilter0/1 —
    // глобальные объекты, то есть при старте ОЗУ обнулено.
    // Локальный объект имел бы неинициализированный буфер, и первые два
    // ответа зависели бы от мусора в стеке — это не алгоритм, а UB.
    static GMedian3<float> ref;
    th::Median3<float> mine;

    // Крайние и вырожденные случаи
    const float edge[] = { 0.0f, -40.0f, 125.0f, 85.0f, 21.5f, 21.5f, 21.5f };
    for (int i = 0; i < (int)(sizeof(edge) / sizeof(edge[0])); i++) {
        const float a = ref.filtered(edge[i]);
        const float b = mine.filtered(edge[i]);
        TEST_ASSERT_TRUE_MESSAGE(bitsEqual(a, b), "GMedian3 mismatch on edge value");
    }

    // Длинная псевдослучайная последовательность с выбросами
    for (int i = 0; i < 20000; i++) {
        float v = nextTemp();
        if (nextRand() % 50 == 0) v += 5.0f;   // грубый выброс
        if (nextRand() % 50 == 0) v -= 5.0f;

        const float a = ref.filtered(v);
        const float b = mine.filtered(v);
        if (!bitsEqual(a, b)) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "GMedian3 mismatch at i=%d: ref=%.9g mine=%.9g", i, (double)a, (double)b);
            TEST_FAIL_MESSAGE(msg);
        }
    }
}

// ===========================================================================
//  2. GKalman  (GKalman(1, 1, 0.5) — как в оригинале)
// ===========================================================================
static void test_kalman_bit_exact(void) {
    static GKalman    ref(1.0f, 1.0f, 0.5f);
    th::Kalman        mine(1.0f, 1.0f, 0.5f);

    // Первые значения — критичны: проверяется сходимость от нуля,
    // именно её оригинал использует при skip_filters.
    const float warmup[] = { 23.10f, 23.22f, 23.31f, 23.35f, 23.40f, 23.38f, 23.44f, 23.47f };
    for (int i = 0; i < (int)(sizeof(warmup) / sizeof(warmup[0])); i++) {
        const float a = ref.filtered(warmup[i]);
        const float b = mine.filtered(warmup[i]);
        if (!bitsEqual(a, b)) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "GKalman warmup mismatch at i=%d: ref=%.9g mine=%.9g", i, (double)a, (double)b);
            TEST_FAIL_MESSAGE(msg);
        }
    }

    for (int i = 0; i < 20000; i++) {
        const float v = nextTemp();
        const float a = ref.filtered(v);
        const float b = mine.filtered(v);
        if (!bitsEqual(a, b)) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "GKalman mismatch at i=%d: ref=%.9g mine=%.9g", i, (double)a, (double)b);
            TEST_FAIL_MESSAGE(msg);
        }
    }

    // Сходимость: после длинной серии постоянного значения фильтр обязан
    // ДОЙТИ до этого значения. Это не «красота», а рабочее требование
    // оригинала: условие skip_filters (tempC <= tempC0f) снимается только
    // когда отфильтрованное значение догоняет и сравнивается с сырым.
    // Если бы фильтр не сходился, термостат навсегда остался бы на сырых
    // данных и не смог бы выйти в NORMAL.
    th::Kalman conv(1.0f, 1.0f, 0.5f);
    float last = 0.0f;
    for (int i = 0; i < 400; i++) last = conv.filtered(25.0f);

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 25.0f, last);
    TEST_ASSERT_TRUE_MESSAGE((25.0f - last) <= 0.001f,
                             "Kalman must converge to the input, otherwise "
                             "skip_filters would never clear");
}

// ===========================================================================
//  3. GyverRelay.compute() — ядро регулятора
// ===========================================================================
static void test_relay_compute_bit_exact(void) {
    // Перебор параметров: разные setpoint / hysteresis / k.
    const float setpoints[]   = { 10.0f, 18.5f, 25.0f, 30.0f };
    const float hystereses[]  = { 0.10f, 0.50f, 2.00f, 10.0f };
    const float ks[]          = { 0.0f, 0.25f, 0.5f, 1.0f };
    const float dts[]         = { 0.0f, 1.0f, 10.0f, 20.0f };

    for (size_t si = 0; si < sizeof(setpoints) / sizeof(float); si++)
    for (size_t hi = 0; hi < sizeof(hystereses) / sizeof(float); hi++)
    for (size_t ki = 0; ki < sizeof(ks) / sizeof(float); ki++)
    for (size_t di = 0; di < sizeof(dts) / sizeof(float); di++) {

        GyverRelay        ref(REVERSE);
        th::GyverRelayPort mine((bool)GYVER_RELAY_REVERSE);

        ref.setpoint = setpoints[si];  ref.hysteresis = hystereses[hi];  ref.k = ks[ki];
        mine.setpoint = setpoints[si]; mine.hysteresis = hystereses[hi]; mine.k = ks[ki];

        for (int i = 0; i < 500; i++) {
            const float v = nextTemp();
            ref.input = v;
            mine.input = v;

            const bool a = ref.compute(dts[di]);
            const bool b = mine.compute(dts[di]);

            if (a != b || ref.output != mine.output) {
                char msg[200];
                snprintf(msg, sizeof(msg),
                         "compute mismatch sp=%.2f hy=%.2f k=%.2f dt=%.1f i=%d ref=%d mine=%d",
                         (double)setpoints[si], (double)hystereses[hi], (double)ks[ki],
                         (double)dts[di], i, (int)a, (int)b);
                TEST_FAIL_MESSAGE(msg);
            }
        }
    }
}

// ===========================================================================
//  4. GyverRelay.getResult() — полный путь, включая память производной
// ===========================================================================
static void test_relay_getresult_bit_exact(void) {
    GyverRelay        ref(REVERSE);
    th::GyverRelayPort mine((bool)GYVER_RELAY_REVERSE);

    g_fakeMillis = 0;

    // Именно та последовательность, что в оригинале:
    // чтение температуры раз в 1 с, регулятор — раз в 10 с (dt = 10).
    uint32_t t = 0;
    float    temp = 22.0f;

    for (int step = 0; step < 3000; step++) {
        // нагрев: температура растёт, затем остывает
        const int phase = (step / 400) % 2;
        temp += (phase == 0) ? 0.004f : -0.004f;

        ref.input = temp;
        mine.input = temp;

        t += 10000u;                    // timer10000
        g_fakeMillis = t;

        const bool a = ref.getResult();
        const bool b = mine.getResultAt(g_fakeMillis);

        if (a != b) {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "getResult mismatch at step=%d t=%u ref=%d mine=%d",
                     step, (unsigned)t, (int)a, (int)b);
            TEST_FAIL_MESSAGE(msg);
        }
    }
}

// ===========================================================================
//  5. Физическое поведение реле (REVERSE = нагрев)
// ===========================================================================
static void test_relay_physical_behaviour(void) {
    GyverRelay        ref(REVERSE);
    th::GyverRelayPort mine((bool)GYVER_RELAY_REVERSE);

    ref.setpoint = 25.0f;  ref.hysteresis = 0.5f;  ref.k = 0.0f;
    mine.setpoint = 25.0f; mine.hysteresis = 0.5f; mine.k = 0.0f;

    // При старте реле выключено (это делает конструктор оригинала).
    TEST_ASSERT_FALSE(mine.output);

    // Холодно: реле должно включиться.
    ref.input = 20.0f;  mine.input = 20.0f;
    TEST_ASSERT_TRUE(ref.compute(0.0f));
    TEST_ASSERT_TRUE(mine.compute(0.0f));

    // Внутри окна гистерезиса (24.80..25.20) состояние НЕ меняется.
    ref.input = 24.90f;  mine.input = 24.90f;
    TEST_ASSERT_EQUAL(ref.compute(0.0f), mine.compute(0.0f));
    TEST_ASSERT_TRUE_MESSAGE(mine.output, "relay must stay ON inside the hysteresis band");

    ref.input = 25.10f;  mine.input = 25.10f;
    TEST_ASSERT_EQUAL(ref.compute(0.0f), mine.compute(0.0f));
    TEST_ASSERT_TRUE_MESSAGE(mine.output, "relay must stay ON inside the hysteresis band");

    // Горячо: реле должно выключиться.
    ref.input = 26.0f;  mine.input = 26.0f;
    TEST_ASSERT_FALSE(ref.compute(0.0f));
    TEST_ASSERT_FALSE(mine.compute(0.0f));

    // Границы окна: setpoint ± hysteresis/2 = 25 ± 0.25
    GyverRelay        r2(REVERSE);
    th::GyverRelayPort m2((bool)GYVER_RELAY_REVERSE);
    r2.setpoint = 25.0f; r2.hysteresis = 0.5f; r2.k = 0.0f; r2.input = 25.0f;
    m2.setpoint = 25.0f; m2.hysteresis = 0.5f; m2.k = 0.0f; m2.input = 25.0f;
    r2.compute(0.0f);
    m2.compute(0.0f);
    TEST_ASSERT_EQUAL(r2.output, m2.output);
    TEST_ASSERT_FALSE_MESSAGE(m2.output, "at exactly the setpoint the relay must be OFF (REVERSE)");
}

// ===========================================================================
//  6. Направление регулирования
// ===========================================================================
static void test_relay_direction(void) {
    th::GyverRelayPort rev((bool)GYVER_RELAY_REVERSE);
    th::GyverRelayPort nor((bool)GYVER_RELAY_NORMAL);

    rev.setpoint = 25.0f; rev.hysteresis = 0.5f; rev.k = 0.0f; rev.input = 20.0f;
    nor.setpoint = 25.0f; nor.hysteresis = 0.5f; nor.k = 0.0f; nor.input = 20.0f;

    TEST_ASSERT_TRUE(rev.compute(0.0f));     // нагрев: включаем
    TEST_ASSERT_FALSE(nor.compute(0.0f));    // охлаждение: выключаем
}

// ===========================================================================
//  7. Усреднение двух датчиков (поведение оригинала)
// ===========================================================================
static void test_two_sensor_average(void) {
    float out = 0.0f;

    // Оба работают: среднее арифметическое.
    TEST_ASSERT_TRUE(th::flt::averageSensors(true, 23.45f, true, 23.49f, &out));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 23.47f, out);

    // Только первый: значение берётся БЕЗ деления на 2.
    TEST_ASSERT_TRUE(th::flt::averageSensors(true, 23.45f, false, 0.0f, &out));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 23.45f, out);

    // Только второй.
    TEST_ASSERT_TRUE(th::flt::averageSensors(false, 0.0f, true, 19.10f, &out));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 19.10f, out);

    // Ни одного: результат недействителен (реле обязано быть выключено).
    out = 123.0f;
    TEST_ASSERT_FALSE(th::flt::averageSensors(false, 0.0f, false, 0.0f, &out));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 123.0f, out);
}

// ===========================================================================
//  8. Инициализация реле: реле выключено сразу после создания
// ===========================================================================
static void test_relay_starts_off(void) {
    GyverRelay        ref(REVERSE);
    th::GyverRelayPort mine((bool)GYVER_RELAY_REVERSE);
    TEST_ASSERT_EQUAL(ref.output, mine.output);
    TEST_ASSERT_FALSE(mine.output);
    TEST_ASSERT_EQUAL(ref.hysteresis, mine.hysteresis);
    TEST_ASSERT_EQUAL(ref.k, mine.k);
    TEST_ASSERT_EQUAL(ref.input, mine.input);
}

// ===========================================================================
//  9. Часовые агрегаты графика [SPEC §13]
// ===========================================================================
//
// Тест вызывает НАСТОЯЩИЙ код из src/history/graph_agg.h — тот же, что
// работает в прошивке. Это принципиально: первая версия теста содержала
// копию логики, и баг с hourIdx (= 0 у всех агрегатов, из-за которого
// график вырождался в пустую сетку) проходил её как «зелёный».
// Теперь правка реального кода обязана ломать и тест.

using th::gagg::Accum;

static void test_graph_hour_min_max_avg(void) {
    Accum a;
    th::gagg::accumulate(a, true, 20.0f, true,  600);
    th::gagg::accumulate(a, true, 22.5f, false, 600);
    th::gagg::accumulate(a, true, 19.0f, true,  600);
    th::gagg::accumulate(a, true, 21.0f, false, 600);

    int16_t mn, mx, avg;
    th::gagg::close(a, mn, mx, avg);
    TEST_ASSERT_EQUAL(1900, mn);
    TEST_ASSERT_EQUAL(2250, mx);
    TEST_ASSERT_EQUAL(2062, avg);      // (2000+2250+1900+2100)/4
    TEST_ASSERT_EQUAL(1200, a.relaySec); // реле работало в 2 интервалах по 600 с
}

// Невалидные измерения не должны попадать в агрегат: иначе после обрыва
// датчика график рисовал бы выбросы по удержанному значению.
static void test_graph_hour_skips_invalid_samples(void) {
    Accum a;
    th::gagg::accumulate(a, true,  20.0f, true,  300);
    th::gagg::accumulate(a, false, -127.0f, false, 300);   // обрыв датчика
    th::gagg::accumulate(a, false,   0.0f, false, 300);
    th::gagg::accumulate(a, true,  22.0f, false, 300);

    int16_t mn, mx, avg;
    th::gagg::close(a, mn, mx, avg);
    TEST_ASSERT_EQUAL(2000, mn);
    TEST_ASSERT_EQUAL(2200, mx);
    TEST_ASSERT_EQUAL(2100, avg);
    TEST_ASSERT_EQUAL(2, a.samples);
}

static void test_graph_hour_empty_marks_no_data(void) {
    Accum a;                            // ни одного достоверного измерения
    int16_t mn, mx, avg;
    th::gagg::close(a, mn, mx, avg);
    TEST_ASSERT_EQUAL(th::gagg::NO_DATA, mn);
    TEST_ASSERT_EQUAL(th::gagg::NO_DATA, mx);
    TEST_ASSERT_EQUAL(th::gagg::NO_DATA, avg);

    // При этом реле могло работать: сам факт работы реле ценен и без
    // температуры, поэтому relaySec не обнуляется.
    th::gagg::accumulate(a, false, 0.0f, true, 1800);
    th::gagg::close(a, mn, mx, avg);
    TEST_ASSERT_EQUAL(th::gagg::NO_DATA, mn);
    TEST_ASSERT_EQUAL(1800, a.relaySec);
}

static void test_graph_hour_relay_time_accumulates(void) {
    // Регресссия: время реле считается по реальному dt, а не по числу
    // вызовов accumulate() (он зовётся раз в секунду). При сложении по
    // вызовам накапливалась бы ошибка округления.
    Accum a;
    th::gagg::accumulate(a, true, 21.0f, true, 300);
    th::gagg::accumulate(a, true, 21.1f, true, 300);
    th::gagg::accumulate(a, true, 21.2f, true, 300);
    TEST_ASSERT_EQUAL(900, a.relaySec);

    // Насыщение не должно переполняться и заворачиваться.
    Accum b;
    th::gagg::accumulate(b, true, 21.0f, true, 100000);
    TEST_ASSERT_EQUAL(0xFFFF, b.relaySec);
}

// Регрессия на hourIndex. Именно здесь стоял литерал 0 — все точки
// попадали на один X, и график был пустым.
static void test_graph_hour_idx_is_monotonic(void) {
    const uint16_t base = 0;
    uint16_t prev = th::gagg::hourIndex(base, 0);
    for (uint16_t fill = 1; fill < TH_GRAPH_PAGE_HOURS; fill++) {
        const uint16_t idx = th::gagg::hourIndex(base, fill);
        TEST_ASSERT_TRUE_MESSAGE(idx > prev, "hourIdx must strictly increase");
        prev = idx;
    }
    TEST_ASSERT_EQUAL(TH_GRAPH_PAGE_HOURS - 1, prev);
}

// hourIdx обязан продолжать расти через границу страницы: 8 страниц по
// 18 часов дают 144 часа истории без разрыва по оси времени.
static void test_graph_hour_idx_across_pages(void) {
    uint16_t prev = 0;
    const uint16_t total = (uint16_t)(TH_GRAPH_PAGE_HOURS * TH_GRAPH_PAGE_COUNT);
    for (uint16_t i = 0; i < total; i++) {
        // Имитируем flushPage(): страница заполнена -> переход к следующей.
        const uint16_t base = (uint16_t)((i / TH_GRAPH_PAGE_HOURS) * TH_GRAPH_PAGE_HOURS);
        const uint16_t fill = (uint16_t)(i % TH_GRAPH_PAGE_HOURS);
        const uint16_t idx  = th::gagg::hourIndex(base, fill);
        TEST_ASSERT_TRUE_MESSAGE(idx == i, "hourIdx must be gapless across pages");
        prev = idx;
    }
    TEST_ASSERT_EQUAL(total - 1, prev);
    TEST_ASSERT_EQUAL(144, total);
}

void setUp(void) {
    g_fakeMillis = 0;
    rngState = 0x12345678u;
}

void tearDown(void) {
    g_fakeMillis = 0;
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_median3_bit_exact);
    RUN_TEST(test_kalman_bit_exact);
    RUN_TEST(test_relay_compute_bit_exact);
    RUN_TEST(test_relay_getresult_bit_exact);
    RUN_TEST(test_relay_physical_behaviour);
    RUN_TEST(test_relay_direction);
    RUN_TEST(test_two_sensor_average);
    RUN_TEST(test_relay_starts_off);
    RUN_TEST(test_graph_hour_min_max_avg);
    RUN_TEST(test_graph_hour_skips_invalid_samples);
    RUN_TEST(test_graph_hour_empty_marks_no_data);
    RUN_TEST(test_graph_hour_relay_time_accumulates);
    RUN_TEST(test_graph_hour_idx_is_monotonic);
    RUN_TEST(test_graph_hour_idx_across_pages);
    return UNITY_END();
}
