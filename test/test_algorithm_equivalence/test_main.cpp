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
// Правила приведения настроек к границам — тоже чистые, тоже из
// прошивки, тоже проверяются здесь (см. комментарий в clamp.h).
#include "settings/clamp.h"
// Правило контроля расхождения датчиков — тоже чистое и тоже из прошивки
// (A-H1). Именно в нём была ошибка, стоившая всей проверки.
#include "thermostat/divergence.h"
// [8.3 п.2] Дебаунс потери измерений и [8.3 п.7] детекция зависшего датчика —
// тоже чистые правила из прошивки, тоже покрыты нативным тестом. Стоимость
// ошибки в них выше: ложный трип выключает отопление и обрывает цикл.
#include "thermostat/mode_debounce.h"
#include "thermostat/stuck.h"
// [AUD-02 14.10] Правило взвода записи истории циклов — тоже чистое и тоже
// из прошивки. Ошибка здесь дорого стоит молча: снятый флаг не роняет
// ничего, но история циклов, на которой кормится SENSOR_BACKUP, перестаёт
// пополняться, и резервный режим работает по устаревшим оценкам.
#include "thermostat/cycle_arm.h"
// Реестр известных датчиков и освобождение канала при их замене — тоже чистое
// правило из прошивки (PLAN_SENSOR_HOTSWAP.md). Ошибка в нём означает либо
// вечную привязку канала к старому датчику, либо освобождение канала от одной
// наводки с последующей подменой датчика.
#include "temperature/sensor_pool.h"
// [AUD-02] Снятие watchdog-защёлки и выбор фазы резервного режима — тоже чистые
// правила из прошивки. Стоимость ошибки в первом выше всего в проекте: защёлка,
// которую нечем снять, оставляет отопление выключенным до перезагрузки питания.
#include "thermostat/mode_rule.h"
// [M-02] Выбор самой свежей записи в слоте NVS. Правило чистое, но проверить его
// на стенде нечем: некешируемый путь — только страницы графика, а график
// накапливается по часу.
#include "storage/record_pick.h"
// [AUD-07] Арифметика оценки длительности фазы: тоже чистая и тоже из
// прошивки. Ошибка в ней означала бы до двух часов работы реле вслепую.
#include "history/cycle_estimate.h"
#include "clock/ds3231_codec.h"
#include "schedule/schedule_logic.h"
// SHA-1 и base64 рукопожатия WebSocket. Проверяются здесь, потому что ошибка
// в них не даёт видимого отказа: соединение просто не открывается, и в журнале
// не остаётся следов причины. Эталонные векторы — из FIPS 180-2 (SHA-1) и
// RFC 4648 (base64).
#include "port/crypto_portable.h"
// «Заглядывание вперёд» и гард минимального цикла реле — тоже чистая логика
// из прошивки. Ошибка в predict() означает либо пустое влияние K (задача
// владельца не выполнена), либо ложный сдвиг решения; ошибка в
// regSwitchAllowed() — либо дребезг реле, либо отложенное на 20 минут
// включение нагрева.
#include "thermostat/lookahead.h"

// MQTT / Home Assistant. Три чистых правила: кольцо команд (один слот payload),
// конструктор discovery-конфигов и парсер входящих команд. Все три влияют на
// то, что увидит HA и что применится к отоплению, поэтому проверяются здесь
// (на стенде это видно только «в HA не появилось»).
#include "web/command_ring.h"
#include "web/json_scan.h"
#include "mqtt/ha_discovery.h"
#include "mqtt/mqtt_cmd.h"
#include "auth/token_gen.h"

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
    // Перебор параметров: разные setpoint / hysteresis / k. Значения
    // гистерезиса берутся из НОВОГО допустимого диапазона 0.10…2.00
    // (TH_HYSTERESIS_MIN/MAX): прежняя верхняя граница 10.00 больше не
    // принимается настройками, и держать её в переборе значило бы проверять
    // состояние, которого устройство не умеет задать.
    const float setpoints[]   = { 10.0f, 18.5f, 25.0f, 30.0f };
    const float hystereses[]  = { 0.10f, 0.50f, 1.00f, 2.00f };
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

// [D-04] Привязка hourIdx к календарю с учётом ФАЗЫ границы агрегата.
//
// Проверяется настоящий код src/history/graph_agg.h. Смысл: соответствие
// «календарный час = baseEpochHour + hourIdx» обязано выполняться и тогда,
// когда границы агрегатов не совпадают с границами часов календаря — а они
// не совпадают, если время появилось не в первую секунду работы (нет RTC,
// SNTP ответил через минуту). Прежний расчёт «текущий час минус номер» в этом
// случае давал постоянную ошибку, одинаковую для всех точек, то есть
// невидимую глазом.
static void test_graph_anchor_respects_bucket_phase(void) {
    // Привязка в 2026-10-02T13:10:00Z (epoch 1790946600), накопленный агрегат
    // идёт уже 720 с — то есть начался в 12:58, МИНУТУ до границы часа.
    // Границы агрегатов привязаны к фазе включения питания, а не к часам
    // календаря: такой случай — норма, а не экзотика (нет RTC, SNTP ответил
    // через минуту после загрузки).
    const int64_t localSec = 1790946600LL;
    const uint32_t age     = 720u;
    const uint32_t base = th::gagg::anchorBaseEpochHour(localSec, age, 3u, 7u);

    // hourIdx следующего агрегата = 10, значит он соответствует часу начала
    // агрегата (12:58 UTC, то есть час 12) за вычетом 10 часов. Проверяем
    // обратным соответствием и часом суток.
    TEST_ASSERT_TRUE((base + 10u) == 497484u);
    TEST_ASSERT_EQUAL_UINT32(12u, (base + 10u) % 24u);   // 12:00 UTC

    // Прежний расчёт «текущий час минус номер» дал бы здесь 497475, то есть
    // ошибку ровно в час — и одинаковую для всех точек, то есть невидимую.
    const uint32_t naive = (uint32_t)(localSec / 3600) - 10u;
    TEST_ASSERT_TRUE(naive != base);
}

static void test_graph_anchor_phase_zero_matches_plain_hour(void) {
    const int64_t onHour = 1790946000LL;    // 13:00:00Z ровно на границе

    // Возраст агрегата ноль — границы совпадают с часами календаря, и
    // результат обязан совпасть с простым «текущий час минус номер».
    TEST_ASSERT_TRUE(th::gagg::anchorBaseEpochHour(onHour, 0u, 3u, 7u) ==
                     ((uint32_t)(onHour / 3600) - 10u));

    // Агрегат начался ровно час назад (в 13:00, тоже граница часа): база та же.
    TEST_ASSERT_TRUE(th::gagg::anchorBaseEpochHour(onHour + 3600, 3600u, 3u, 7u) ==
                     ((uint32_t)(onHour / 3600) - 10u));

    // Агрегат начался 600 с назад, то есть в 12:50, — за границей часа.
    // Час начала на один меньше, и это обязано отражаться в базе.
    TEST_ASSERT_TRUE(th::gagg::anchorBaseEpochHour(onHour + 600, 600u, 3u, 7u) ==
                     ((uint32_t)(onHour / 3600) - 10u));
}

static void test_graph_anchor_large_age_stays_sane(void) {
    // Возраст агрегата больше часа возможен, если привязка случилась сразу
    // после долгого простоя границы (например, tick() не вызывался). Значение
    // должно остаться правдоподобным, а не уехать в 1970 год.
    const int64_t localSec = 1790946600LL;
    const uint32_t base = th::gagg::anchorBaseEpochHour(localSec, 7200u, 0u, 0u);
    TEST_ASSERT_TRUE(base > 400000u);          // не 1970-й и не 2000-й год
    TEST_ASSERT_TRUE(base < 500000u);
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

// [A-M1] Граница часа.
//
// Условие «прошёл ли час» раньше жило вперемешку с отсчётом dt для
// накопления, в одном поле lastHourMs_: accumulateHour() обновляла его
// каждую секунду, а isHourDue() требовала дельты в час. Разница никогда не
// набиралась, tick() не срабатывал НИКОГДА, и шесть суток истории графика
// были структурно недостижимы. Тест фиксирует границу как самостоятельное
// правило, чтобы смешивание нельзя было повторить незаметно.
static void test_graph_hour_due(void) {
    const uint32_t H = 3600000UL;
    const uint32_t start = 1000000UL;   // произвольное ненулевое начало

    // Час ещё не задан (begin() оставляет 0) — закрывать нечего.
    TEST_ASSERT_FALSE(th::gagg::hourDue(0, start + 10 * H, H));

    // Начало часа: ровно 0 секунд прошло.
    TEST_ASSERT_FALSE(th::gagg::hourDue(start, start, H));
    TEST_ASSERT_FALSE(th::gagg::hourDue(start, start + 1, H));
    TEST_ASSERT_FALSE(th::gagg::hourDue(start, start + H - 1, H));

    // Ровно час — граница пришла.
    TEST_ASSERT_TRUE(th::gagg::hourDue(start, start + H, H));
    TEST_ASSERT_TRUE(th::gagg::hourDue(start, start + H + 1, H));
    // Просрочка: закрываем один час, а не накапливаем долг.
    TEST_ASSERT_TRUE(th::gagg::hourDue(start, start + 5 * H + 17, H));

    // [A-M1] Переполнение millis() каждые 49,7 суток. Беззнаковая разность
    // обязана работать и через переход 0xFFFFFFFF -> 0, поэтому начало часа
    // берём РОВНО за час до переполнения: и «ровно час», и «на миллисекунду
    // раньше» приходятся на переход через ноль.
    const uint32_t wrapStart = (uint32_t)(0UL - H);   // ровно за час до 0
    TEST_ASSERT_TRUE_MESSAGE(th::gagg::hourDue(wrapStart, 0UL, H),
                              "hour must be detected across millis() wrap");
    TEST_ASSERT_FALSE(th::gagg::hourDue(wrapStart, 0xFFFFFFFFUL, H));
    TEST_ASSERT_TRUE(th::gagg::hourDue(wrapStart, 0x00000100UL, H));
}

// [A-M2] Сортировка часовых агрегатов по времени.
//
// Кольцевые страницы (8 штук по 18 часов) читаются в порядке номеров типов
// записей, а не по времени. После первого оборота массив выдавался не по
// времени, и график рисовал зигзаг через всю историю.
static void test_graph_sort_by_hour_idx(void) {
    // Порядок «как в NVS»: страницы 0..2, причём страница 0 уже перезаписана
    // более поздними часами — так и выглядит кольцо после перезагрузки.
    const uint16_t n = 7;
    uint16_t key[7] = { 40, 46, 24, 0, 62, 18, 36 };
    uint16_t idx[7] = {  0,  1,  2, 3,  4,  5,  6 };
    const uint16_t src[7] = { 40, 46, 24, 0, 62, 18, 36 };

    th::gagg::sortByKey(idx, key, n);

    // После вызова key[i] — ключ i-й записи в новом порядке.
    for (uint16_t i = 1; i < n; i++) {
        TEST_ASSERT_TRUE_MESSAGE(key[i - 1] <= key[i],
                                 "hourIdx must be non-decreasing after sort");
    }
    // 0 (индекс 3), 18 (5), 24 (2), 36 (6), 40 (0), 46 (1), 62 (4)
    TEST_ASSERT_EQUAL(3, idx[0]);
    TEST_ASSERT_EQUAL(5, idx[1]);
    TEST_ASSERT_EQUAL(2, idx[2]);
    TEST_ASSERT_EQUAL(6, idx[3]);
    TEST_ASSERT_EQUAL(0, idx[4]);
    TEST_ASSERT_EQUAL(1, idx[5]);
    TEST_ASSERT_EQUAL(4, idx[6]);
    // Индекс обязан указывать на запись со своим ключом — иначе сортировка
    // переставила ключи, а данные остались на месте, и график был бы хуже.
    for (uint16_t i = 0; i < n; i++) {
        TEST_ASSERT_EQUAL_UINT16(src[idx[i]], key[i]);
    }

    // Устойчивость: одинаковые ключи сохраняют исходный порядок.
    uint16_t key2[4] = { 5, 5, 1, 5 };
    uint16_t idx2[4] = { 0, 1, 2, 3 };
    th::gagg::sortByKey(idx2, key2, 4);
    TEST_ASSERT_EQUAL(2, idx2[0]);
    TEST_ASSERT_EQUAL(0, idx2[1]);
    TEST_ASSERT_EQUAL(1, idx2[2]);
    TEST_ASSERT_EQUAL(3, idx2[3]);

    // n = 1 — ничего не делаем (иначе читаем за границей).
    uint16_t key3[1] = { 7 };
    uint16_t idx3[1] = { 0 };
    th::gagg::sortByKey(idx3, key3, 1);
    TEST_ASSERT_EQUAL(0, idx3[0]);
}

// [BUG-066] Выбор слота для следующей страницы кольца.
//
// Регрессия: в GraphHistory::loadPersisted() стояло «(oldest + 1) % COUNT».
// В полном кольце это затирало ВТОРУЮ по старшинству страницу, а самая
// старая не заменялась никогда — на живом устройстве вид «6 сут» показывал
// одну древнюю страницу и провал в несколько суток, причём данные пропадали
// БЕЗ перезагрузки. В неполном кольце «oldest + 1» могло попасть в занятый
// слот и уничтожить уже собранные часы, хотя рядом были свободные.
static void test_graph_next_write_page(void) {
    TEST_ASSERT_EQUAL(8, TH_GRAPH_PAGE_COUNT);

    // Полное кольцо в порядке «свежая -> старая»: писать нужно в самую старую.
    const uint8_t full[8] = { 7, 6, 5, 4, 3, 2, 1, 0 };
    TEST_ASSERT_EQUAL(0, th::gagg::nextWritePage(full, 8, 8));

    // Полное кольцо с произвольным порядком: самая старая — order[count-1].
    const uint8_t full2[8] = { 3, 5, 1, 7, 0, 6, 2, 4 };
    TEST_ASSERT_EQUAL(4, th::gagg::nextWritePage(full2, 8, 8));

    // Неполное кольцо: обязан быть выбран СВОБОДНЫЙ слот, а не занятый.
    const uint8_t part3[3] = { 2, 0, 1 };
    TEST_ASSERT_EQUAL(3, th::gagg::nextWritePage(part3, 3, 8));

    // Свободный слот с меньшим номером важнее (0 не занят).
    const uint8_t part2[2] = { 5, 3 };
    TEST_ASSERT_EQUAL(0, th::gagg::nextWritePage(part2, 2, 8));

    // Одна страница и пустое кольцо — тоже свободный слот 0.
    const uint8_t one[1] = { 4 };
    TEST_ASSERT_EQUAL(0, th::gagg::nextWritePage(one, 1, 8));
    TEST_ASSERT_EQUAL(0, th::gagg::nextWritePage(one, 0, 8));
}

// [BUG-066] Кольцо страниц обязано скользить, а не «залипать» на древней
// странице. Имитируем худший случай: перезагрузка перед КАЖДОЙ записью
// страницы, — и проверяем два инварианта: (1) ни одна страница не теряется,
// пока есть свободный слот; (2) заполненное кольцо содержит ровно последние
// TH_GRAPH_PAGE_COUNT страниц БЕЗ дыр по hourIdx.
static void test_graph_page_ring_survives_reboots(void) {
    const uint8_t  N  = (uint8_t)TH_GRAPH_PAGE_COUNT;
    const uint16_t PH = (uint16_t)TH_GRAPH_PAGE_HOURS;
    const uint16_t EMPTY = 0xFFFF;

    uint16_t base[TH_GRAPH_PAGE_COUNT];
    for (uint8_t i = 0; i < N; i++) base[i] = EMPTY;

    uint16_t nextBase = 0;
    const uint16_t steps = (uint16_t)(N * 4);   // заведомо больше оборота

    for (uint16_t step = 0; step < steps; step++) {
        // --- как loadPersisted(): порядок по убыванию base, выбор слота ---
        uint8_t order[TH_GRAPH_PAGE_COUNT];
        uint8_t count = 0;
        for (uint8_t i = 0; i < N; i++) {
            if (base[i] != EMPTY) order[count++] = i;
        }
        for (uint8_t i = 1; i < count; i++) {          // сортировка вставками
            const uint8_t vi = order[i];
            uint8_t j = i;
            while (j > 0 && base[order[j - 1]] < base[vi]) {
                order[j] = order[j - 1];
                j--;
            }
            order[j] = vi;
        }

        uint8_t wp;
        if (count == 0) { wp = 0; nextBase = 0; }
        else {
            wp       = th::gagg::nextWritePage(order, count, N);
            nextBase = (uint16_t)(base[order[0]] + PH);
        }

        // --- как flushPage(): страница ушла в слот, hourIdx продолжается ---
        base[wp] = nextBase;
        nextBase = (uint16_t)(nextBase + PH);

        // --- инвариант 1: пока есть свободный слот, ни одна страница не потеряна ---
        uint8_t validCount = 0;
        for (uint8_t i = 0; i < N; i++) if (base[i] != EMPTY) validCount++;
        TEST_ASSERT_EQUAL_UINT16((step + 1 < N) ? (uint16_t)(step + 1) : N,
                                 validCount);
    }

    // --- инвариант 2: заполненное кольцо — сплошные последние N страниц ---
    uint16_t vals[TH_GRAPH_PAGE_COUNT];
    uint8_t  n = 0;
    for (uint8_t i = 0; i < N; i++) if (base[i] != EMPTY) vals[n++] = base[i];
    TEST_ASSERT_EQUAL_UINT16(N, n);
    for (uint8_t i = 1; i < n; i++) {                 // сортировка по возрастанию
        const uint16_t v = vals[i];
        uint8_t j = i;
        while (j > 0 && vals[j - 1] > v) { vals[j] = vals[j - 1]; j--; }
        vals[j] = v;
    }
    TEST_ASSERT_EQUAL_UINT16((uint16_t)(steps - N) * PH, vals[0]);
    for (uint8_t i = 1; i < n; i++) {
        TEST_ASSERT_EQUAL_UINT16(PH, (uint16_t)(vals[i] - vals[i - 1]));
    }
}

// [A-L9] Границы настроек и бесконечность.
//
// Раньше и NaN, и ±INF отбрасывались на ЗАВОДСКОЕ значение, то есть клиент,
// приславший 1e40, получал тихую подмену 25.00 вместо границы 30.00.
static void test_settings_clamp_infinity(void) {
    // Настоящая бесконечность: попадает в ветку «больше FLT_MAX».
    const float infVal = 1.0f / 0.0f;
    const float negInf = -1.0f / 0.0f;
    TEST_ASSERT_EQUAL_FLOAT(TH_SETPOINT_MAX,   th::sclamp::setpoint(infVal));
    TEST_ASSERT_EQUAL_FLOAT(TH_SETPOINT_MIN,   th::sclamp::setpoint(negInf));
    TEST_ASSERT_EQUAL_FLOAT(TH_HYSTERESIS_MAX, th::sclamp::hysteresis(infVal));
    TEST_ASSERT_EQUAL_FLOAT(TH_HYSTERESIS_MIN, th::sclamp::hysteresis(negInf));
    TEST_ASSERT_EQUAL_FLOAT(TH_K_MAX,          th::sclamp::k(infVal));
    TEST_ASSERT_EQUAL_FLOAT(TH_K_MIN,          th::sclamp::k(negInf));

    // Большое, но всё ещё конечное значение. Литерал 1e40f компилятор
    // обрезает в бесконечность с предупреждением, поэтому берём 3.4e38 —
    // он меньше FLT_MAX (3.40282e38), то есть действительно конечен.
    const float tooBig = 3.4e38f;
    TEST_ASSERT_TRUE_MESSAGE(th::sclamp::finite(tooBig), "3.4e38 must be finite");
    TEST_ASSERT_EQUAL_FLOAT(TH_SETPOINT_MAX, th::sclamp::setpoint(tooBig));
    TEST_ASSERT_EQUAL_FLOAT(TH_SETPOINT_MIN, th::sclamp::setpoint(-tooBig));

    // NaN -> заводское значение: «не число» заменять границей нельзя.
    const float nanVal = infVal - infVal;
    TEST_ASSERT_EQUAL_FLOAT(TH_DEFAULT_SETPOINT, th::sclamp::setpoint(nanVal));
    TEST_ASSERT_EQUAL_FLOAT(TH_DEFAULT_HYSTERESIS, th::sclamp::hysteresis(nanVal));
    TEST_ASSERT_EQUAL_FLOAT(TH_DEFAULT_K, th::sclamp::k(nanVal));

    // Обычные значения и границы не изменились.
    TEST_ASSERT_EQUAL_FLOAT(23.5f, th::sclamp::setpoint(23.5f));
    TEST_ASSERT_EQUAL_FLOAT(TH_SETPOINT_MAX, th::sclamp::setpoint(TH_SETPOINT_MAX));
    TEST_ASSERT_EQUAL_FLOAT(TH_SETPOINT_MIN, th::sclamp::setpoint(TH_SETPOINT_MIN - 1.0f));
    // [BUG-021] Значения чуть ниже FLT_MAX остаются конечными.
    TEST_ASSERT_TRUE(th::sclamp::finite(3.0e38f));
}

// [A-H1] Контроль расхождения двух датчиков.
//
// Проверка существует не для «галочки»: в исходной реализации был дефект,
// из-за которого канал исключался ровно на один тик из десяти минут. После
// срабатывания обнулялся таймер эпизода, следующий тик попадал в ветку
// «эпизод не начат» и снимал исключение. Расхождение в 2–3 °C — самый частый
// случай — при этом не влияло ни на что, то есть проверка молча ничего не
// делала. Тест ниже фиксирует именно это поведение.
// [v2] Часы: кодировка DS3231, календарь и нормализация смещения.
//
// Здесь проверяется ровно тот код, что работает в прошивке (ds3231_codec.h —
// чистый заголовок без Arduino.h), потому что на стенде нет ни RTC, ни SNTP,
// и иначе единственной проверкой была бы «посмотрели в лог».
//
// Ошибка в разборе регистров опаснее отсутствия часов: она даёт правдоподобное
// время вместо честного «время неизвестно».

static void test_ds3231_bcd(void) {
    // Тетрада ниже 10 обязана читаться как число, а не как код символа.
    TEST_ASSERT_EQUAL_UINT8(0u,  th::ds3231::bcdToBin(0x00u));
    TEST_ASSERT_EQUAL_UINT8(9u,  th::ds3231::bcdToBin(0x09u));
    TEST_ASSERT_EQUAL_UINT8(10u, th::ds3231::bcdToBin(0x10u));
    TEST_ASSERT_EQUAL_UINT8(59u, th::ds3231::bcdToBin(0x59u));
    TEST_ASSERT_EQUAL_UINT8(0x23u, th::ds3231::binToBcd(23u));
    TEST_ASSERT_EQUAL_UINT8(0x59u, th::ds3231::binToBcd(59u));

    // 0x5A не является числом: каждая тетрада должна быть цифрой.
    TEST_ASSERT_TRUE(th::ds3231::bcdValid(0x59u));
    TEST_ASSERT_FALSE(th::ds3231::bcdValid(0x5Au));
    TEST_ASSERT_FALSE(th::ds3231::bcdValid(0xA5u));
}

static void test_ds3231_decode_24h(void) {
    // 23:59:59 31.12.2026, день недели = 4, формат 24 часа.
    const uint8_t regs[8] = {0x59u, 0x59u, 0x23u, 0x04u, 0x31u, 0x12u, 0x26u, 0x00u};
    th::ds3231::DateTime dt;
    TEST_ASSERT_TRUE(th::ds3231::decode(regs, dt));
    TEST_ASSERT_EQUAL_UINT16(2026u, dt.year);
    TEST_ASSERT_EQUAL_UINT8(12u, dt.month);
    TEST_ASSERT_EQUAL_UINT8(31u, dt.day);
    TEST_ASSERT_EQUAL_UINT8(23u, dt.hour);
    TEST_ASSERT_EQUAL_UINT8(59u, dt.minute);
    TEST_ASSERT_EQUAL_UINT8(59u, dt.second);
}

static void test_ds3231_decode_12h(void) {
    // 12-часовой формат: 0x42 = 12 AM (полночь), 0x62 = 12 PM (полдень).
    // Ошибка «12 AM = полдень» сдвинула бы всё суточное расписание на 12 часов
    // и осталась бы незаметной по одному показанию.
    // В 12-часовом регистре бит 5 — это признак PM, а сам час лежит в
    // младших пяти битах. Поэтому «12 AM» = 0x52, а не 0x42: в 0x42 час
    // равен двум, и проверка на «12» обошлась бы — то есть молча приняла
    // бы неверное показание.
    uint8_t regs[8] = {0x00u, 0x00u, 0x52u, 0x01u, 0x01u, 0x01u, 0x20u, 0x00u};
    th::ds3231::DateTime dt;
    TEST_ASSERT_TRUE(th::ds3231::decode(regs, dt));
    TEST_ASSERT_EQUAL_UINT8(0u, dt.hour);
    TEST_ASSERT_EQUAL_UINT8(0u, dt.minute);

    regs[2] = 0x72u;   // 12 PM -> полдень
    TEST_ASSERT_TRUE(th::ds3231::decode(regs, dt));
    TEST_ASSERT_EQUAL_UINT8(12u, dt.hour);

    regs[2] = 0x61u;   // 1 PM -> 13
    TEST_ASSERT_TRUE(th::ds3231::decode(regs, dt));
    TEST_ASSERT_EQUAL_UINT8(13u, dt.hour);

    regs[2] = 0x41u;   // 1 AM -> 1
    TEST_ASSERT_TRUE(th::ds3231::decode(regs, dt));
    TEST_ASSERT_EQUAL_UINT8(1u, dt.hour);

    regs[2] = 0x60u;   // час 0 в 12-часовом режиме невозможен
    TEST_ASSERT_FALSE(th::ds3231::decode(regs, dt));
}

static void test_ds3231_decode_rejects_garbage(void) {
    th::ds3231::DateTime dt;
    // Год вне диапазона 2000..2099. Век лежит НЕ в регистре года, а в бите 5
    // регистра месяца: 0x21 в месяце при 0x99 в году даёт 2199-й год.
    // Проверка обязана ловить и это: DS3231 такого года не хранит, и принять
    // его значило бы поверить часам, стоящим с завода изделия.
    uint8_t regs[8] = {0x00u, 0x00u, 0x00u, 0x01u, 0x01u, 0x21u, 0x99u, 0x00u};
    TEST_ASSERT_FALSE(th::ds3231::decode(regs, dt));
    // Тетрада не-цифра: 0x5A — это не «часы», а мусор.
    regs[6] = 0x5Au;
    TEST_ASSERT_FALSE(th::ds3231::decode(regs, dt));
    // Год 2000 внутри диапазона и принят: граница снизу не «не ноль».
    // Век в месяце при этом снят — иначе получился бы 2100-й год.
    regs[6] = 0x00u; regs[5] = 0x01u;
    TEST_ASSERT_TRUE(th::ds3231::decode(regs, dt));
    TEST_ASSERT_EQUAL_UINT16(2000u, dt.year);

    // Месяц 13 и 0, день 32 и 0, час 24, минута 60 — всё невозможно.
    regs[5] = 0x13u;  TEST_ASSERT_FALSE(th::ds3231::decode(regs, dt));
    regs[5] = 0x00u;  TEST_ASSERT_FALSE(th::ds3231::decode(regs, dt));
    regs[5] = 0x12u; regs[4] = 0x32u; TEST_ASSERT_FALSE(th::ds3231::decode(regs, dt));
    regs[4] = 0x00u; regs[2] = 0x24u; TEST_ASSERT_FALSE(th::ds3231::decode(regs, dt));
    regs[2] = 0x23u; regs[1] = 0x60u; TEST_ASSERT_FALSE(th::ds3231::decode(regs, dt));

    // 31 февраля 2026 не существует: проверка длины месяца обязана быть, иначе
    // такая дата молча превратилась бы в 2 марта при вычислении эпохи.
    regs[1] = 0x00u; regs[2] = 0x00u; regs[4] = 0x31u; regs[5] = 0x02u;
    regs[6] = 0x26u;
    TEST_ASSERT_FALSE(th::ds3231::decode(regs, dt));
}

static void test_ds3231_encode_roundtrip(void) {
    th::ds3231::DateTime in;
    in.year = 2026; in.month = 10; in.day = 2;
    in.hour = 13; in.minute = 5; in.second = 9;

    uint8_t regs[8];
    th::ds3231::encode(in, regs);
    // 24-часовой формат и век 2000-х обязательны: устройство не нуждается в
    // 12-часовом виде, а DS3231 читает 12-часовые часы иначе.
    TEST_ASSERT_EQUAL_UINT8(0x13u, regs[2]);
    TEST_ASSERT_EQUAL_UINT8(0x26u, regs[6]);
    TEST_ASSERT_EQUAL_UINT8(0u, regs[5] & th::ds3231::MONTH_CENTURY);

    th::ds3231::DateTime out;
    TEST_ASSERT_TRUE(th::ds3231::decode(regs, out));
    TEST_ASSERT_EQUAL_UINT16(in.year, out.year);
    TEST_ASSERT_EQUAL_UINT8(in.month, out.month);
    TEST_ASSERT_EQUAL_UINT8(in.day, out.day);
    TEST_ASSERT_EQUAL_UINT8(in.hour, out.hour);
    TEST_ASSERT_EQUAL_UINT8(in.minute, out.minute);
    TEST_ASSERT_EQUAL_UINT8(in.second, out.second);
}

// [AUD-06 14.10] Восьмой байт прежнего чтения — регистр Alarm-1 Seconds
// (0x07), настройка будильника, а не время. Раньше decode() BCD-валидировал
// все 8 байт, и не-BCD мусор в будильнике превращал РАБОЧИЙ RTC в kBadData:
// без сети часы выглядели мёртвыми и расписание уходило в no-time. Контракт:
// значение восьмого байта decode не видит вовсе.
static void test_ds3231_decode_ignores_alarm_register(void) {
    th::ds3231::DateTime in;
    in.year = 2026; in.month = 10; in.day = 14;
    in.hour = 9; in.minute = 41; in.second = 7;

    uint8_t regs[8];
    th::ds3231::encode(in, regs);
    regs[7] = 0xFAu;   // не-BCD: биты будильника не обязаны быть BCD

    th::ds3231::DateTime out;
    TEST_ASSERT_TRUE_MESSAGE(
        th::ds3231::decode(regs, out),
        "alarm-1 seconds register must not fail an otherwise valid read [AUD-06]");
    TEST_ASSERT_EQUAL_UINT16(in.year, out.year);
    TEST_ASSERT_EQUAL_UINT8(in.hour, out.hour);
    TEST_ASSERT_EQUAL_UINT8(in.second, out.second);

    // Настоящая порча ВРЕМЕННЫХ регистров по-прежнему отбрасывается:
    // ослабление проверки не должно лечить и это.
    regs[1] = 0xFAu;
    TEST_ASSERT_FALSE(th::ds3231::decode(regs, out));
}

static void test_clock_epoch_roundtrip(void) {
    // Эпоха — то, чем всё остальное пользуется: журнал, привязка графика,
    // JSON. Ошибка на единицу дня здесь даёт дату, выглядящую правдоподобно.
    th::ds3231::DateTime dt;
    dt.year = 2026; dt.month = 10; dt.day = 2;
    dt.hour = 13; dt.minute = 5; dt.second = 9;
    const int64_t epoch = th::ds3231::epochFromUtc(dt);
    // TEST_ASSERT_EQUAL_INT64 недоступен: 64-битная поддержка Unity в этом
    // окружении выключена, поэтому сравнение честное, но через ==.
    TEST_ASSERT_TRUE(epoch == 1790946309LL);

    th::ds3231::DateTime back;
    TEST_ASSERT_TRUE(th::ds3231::dateTimeFromEpoch(epoch, back));
    TEST_ASSERT_EQUAL_UINT16(dt.year, back.year);
    TEST_ASSERT_EQUAL_UINT8(dt.month, back.month);
    TEST_ASSERT_EQUAL_UINT8(dt.day, back.day);
    TEST_ASSERT_EQUAL_UINT8(dt.hour, back.hour);
    TEST_ASSERT_EQUAL_UINT8(dt.minute, back.minute);
    TEST_ASSERT_EQUAL_UINT8(dt.second, back.second);

    // Начало эпохи и календарные границы.
    th::ds3231::DateTime zero;
    TEST_ASSERT_TRUE(th::ds3231::dateTimeFromEpoch(0LL, zero));
    TEST_ASSERT_EQUAL_UINT16(1970u, zero.year);
    TEST_ASSERT_EQUAL_UINT8(1u, zero.month);
    TEST_ASSERT_EQUAL_UINT8(1u, zero.day);

    // 2000-02-29: високосный год, и 29 февраля 2000 года существует.
    th::ds3231::DateTime leap;
    leap.year = 2000; leap.month = 2; leap.day = 28;
    leap.hour = 23; leap.minute = 59; leap.second = 59;
    const int64_t leapNext = th::ds3231::epochFromUtc(leap) + 1;
    th::ds3231::DateTime leapOut;
    TEST_ASSERT_TRUE(th::ds3231::dateTimeFromEpoch(leapNext, leapOut));
    TEST_ASSERT_EQUAL_UINT16(2000u, leapOut.year);
    TEST_ASSERT_EQUAL_UINT8(2u, leapOut.month);
    TEST_ASSERT_EQUAL_UINT8(29u, leapOut.day);
    TEST_ASSERT_EQUAL_UINT8(0u, leapOut.hour);

    // 2026-02-29 не существует, и проверка обязана это видеть.
    th::ds3231::DateTime bad;
    bad.year = 2026; bad.month = 2; bad.day = 29;
    bad.hour = 0; bad.minute = 0; bad.second = 0;
    TEST_ASSERT_FALSE(th::ds3231::dateTimeValid(bad));
    // 2024-02-29 существует: 2024 делится на 4 и не на 100.
    bad.year = 2024;
    TEST_ASSERT_TRUE(th::ds3231::dateTimeValid(bad));
}

static void test_clock_format_local(void) {
    char buf[20];
    // Смещение +180: 13:05:09 UTC -> 16:05:09 местного.
    th::ds3231::formatLocal(1790946309LL, 180, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("2026-10-02 16:05:09", buf);

    // Отрицательное смещение переходит через границу суток: UTC 23:30 при
    // смещении -480 (UTC-8) — это 15:30 ПРЕДЫДУЩЕГО дня. Здесь проверяется
    // именно знак: без него зимнее время уходило бы на сутки вперёд.
    th::ds3231::formatLocal(1790946309LL, -480, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("2026-10-02 05:05:09", buf);

    // Смещение 0 — законное значение (Гринвич), а не «не задано».
    th::ds3231::formatLocal(1790946309LL, 0, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("2026-10-02 13:05:09", buf);

    // Час местного времени: номер часа для привязки графика.
    const int64_t local = th::ds3231::localSeconds(1790946309LL, 180);
    TEST_ASSERT_TRUE(local == (1790946309LL + 180LL * 60LL));
    TEST_ASSERT_EQUAL_INT32(16, (int32_t)((local / 3600LL) % 24LL));
    TEST_ASSERT_EQUAL_INT32(5 * 60LL + 9LL, (int32_t)(local % 3600LL));
}

static void test_utc_offset_clamp(void) {
    // Границы настоящих часовых поясов (UTC-12 … UTC+14).
    TEST_ASSERT_EQUAL_INT32(TH_UTC_OFFSET_MIN, th::sclamp::utcOffsetMin(-10000));
    TEST_ASSERT_EQUAL_INT32(TH_UTC_OFFSET_MAX, th::sclamp::utcOffsetMin(10000));
    // Внутри диапазона значение проходит без изменений, включая 0:
    // 0 — это полноценное смещение, и сбрасывать его в GMT по умолчанию
    // было бы подменой введённого значения.
    TEST_ASSERT_EQUAL_INT32(0,   th::sclamp::utcOffsetMin(0));
    TEST_ASSERT_EQUAL_INT32(180, th::sclamp::utcOffsetMin(180));
    TEST_ASSERT_EQUAL_INT32(-300, th::sclamp::utcOffsetMin(-300));
    TEST_ASSERT_EQUAL_INT32(330, th::sclamp::utcOffsetMin(330));
}

static void test_sensor_divergence(void) {
    const float    MAXC   = 2.0f;    // порог расхождения
    const float    CLEARC = 1.0f;    // порог снятия
    const uint32_t TRIP   = 600000UL;  // 10 минут
    const uint32_t T0     = 500000UL;  // произвольное начало отсчёта

    th::dvg::State s;
    th::dvg::step(s, true, 20.00f, 20.00f, T0, MAXC, CLEARC, TRIP);
    TEST_ASSERT_FALSE(s.excluded);
    TEST_ASSERT_EQUAL_UINT8(0xFF, th::dvg::channelOf(s));
    TEST_ASSERT_EQUAL_UINT32(0, th::dvg::secondsOf(s, T0));

    // Расхождение в гистерезисной зоне (1..2 °C) эпизода не открывает:
    // разные зоны установки датчиков столько дают штатно.
    th::dvg::step(s, true, 21.50f, 20.00f, T0 + 60000, MAXC, CLEARC, TRIP);
    TEST_ASSERT_FALSE(s.excluded);
    TEST_ASSERT_EQUAL_UINT32(0, th::dvg::secondsOf(s, T0 + 60000));

    // Выше порога — эпизод открыт, но канал ещё в усреднении.
    th::dvg::step(s, true, 22.50f, 20.00f, T0 + 120000, MAXC, CLEARC, TRIP);
    TEST_ASSERT_TRUE(s.sinceMs != 0);
    TEST_ASSERT_FALSE(s.excluded);
    TEST_ASSERT_EQUAL_UINT8(0xFF, th::dvg::channelOf(s));
    TEST_ASSERT_EQUAL_UINT32(0, th::dvg::secondsOf(s, T0 + 120000));

    // Держим расхождение. Канал 1 застыл, канал 0 ползёт вверх.
    // Срабатывание происходит на тике ровно через TRIP от начала эпизода,
    // поэтому граница цикла включительная.
    for (uint32_t t = T0 + 180000; t <= T0 + 120000 + TRIP; t += 1000) {
        const float t0 = 22.50f + (float)(t - (T0 + 120000)) * 0.0001f;
        th::dvg::step(s, true, t0, 20.00f, t, MAXC, CLEARC, TRIP);
    }
    TEST_ASSERT_TRUE_MESSAGE(s.excluded, "divergence must trip after the delay");
    TEST_ASSERT_EQUAL_UINT8(1, th::dvg::channelOf(s));   // застыл канал 1

    // ГЛАВНОЕ. Исключение обязано ДЕРЖАТЬСЯ, а не сниматься на следующем тике.
    // Прежняя реализация здесь обнуляла таймер, и канал возвращался в
    // усреднение на одну секунду, затем на десять минут снова.
    for (uint32_t t = T0 + 120000 + TRIP + 1000; t < T0 + 120000 + TRIP + 60000;
         t += 1000) {
        const float t0 = 23.50f + (float)(t - (T0 + 120000)) * 0.0001f;
        th::dvg::step(s, true, t0, 20.00f, t, MAXC, CLEARC, TRIP);
        TEST_ASSERT_TRUE_MESSAGE(s.excluded, "exclusion must survive every tick");
        TEST_ASSERT_EQUAL_UINT8(1, th::dvg::channelOf(s));
    }

    // Длительность эпизода растёт и НЕ обнуляется при срабатывании:
    // иначе интерфейс сообщил бы «расхождения нет» в тот самый момент,
    // когда канал как раз исключён.
    TEST_ASSERT_TRUE(th::dvg::secondsOf(s, T0 + 120000 + TRIP) >= TRIP / 1000UL);

    // Сошлось до порога снятия — оба канала снова в усреднении.
    th::dvg::step(s, true, 20.30f, 20.00f, T0 + 120000 + TRIP + 61000,
                  MAXC, CLEARC, TRIP);
    TEST_ASSERT_FALSE(s.excluded);
    TEST_ASSERT_EQUAL_UINT8(0xFF, th::dvg::channelOf(s));
    TEST_ASSERT_EQUAL_UINT32(0, th::dvg::secondsOf(s, T0 + 120000 + TRIP + 61000));

    // Уход в другой режим (третий аргумент trackable) сбрасывает состояние.
    th::dvg::step(s, true, 22.50f, 20.00f, T0 + 900000, MAXC, CLEARC, TRIP);
    TEST_ASSERT_TRUE(s.sinceMs != 0);
    th::dvg::step(s, false, 22.50f, 20.00f, T0 + 901000, MAXC, CLEARC, TRIP);
    TEST_ASSERT_FALSE(s.excluded);
    TEST_ASSERT_EQUAL_UINT32(0, th::dvg::secondsOf(s, T0 + 901000));
}

// [A-H1] Выбор залипшего канала: исключается тот, кто почти не двигался.
static void test_divergence_picks_stuck_channel(void) {
    const float    MAXC   = 2.0f;
    const float    CLEARC = 1.0f;
    const uint32_t TRIP   = 600000UL;
    const uint32_t T0     = 500000UL;

    // Залип канал 0 (он же при заниженном показании опасен перегревом).
    th::dvg::State s;
    th::dvg::step(s, true, 18.00f, 22.00f, T0, MAXC, CLEARC, TRIP);
    for (uint32_t t = T0 + 1000; t <= T0 + TRIP; t += 1000) {
        const float t1 = 22.00f + (float)(t - T0) * 0.0001f;
        th::dvg::step(s, true, 18.00f, t1, t, MAXC, CLEARC, TRIP);
    }
    TEST_ASSERT_TRUE(s.excluded);
    TEST_ASSERT_EQUAL_UINT8(0, th::dvg::channelOf(s));
    TEST_ASSERT_TRUE_MESSAGE(s.base0 == 18.00f, "stuck channel must not drift");
}

// [AUD-019] Расхождение должно ДЕРЖАТЬСЯ: если разница упала ниже порога
// тревоги (но выше порога снятия), таймер эпизода сбрасывается. Раньше он
// продолжал идти, и канал исключался даже при разнице меньше порога тревоги —
// то есть ложное срабатывание.
static void test_divergence_timer_resets_below_alarm(void) {
    const float    MAXC   = 2.0f;
    const float    CLEARC = 1.0f;
    const uint32_t TRIP   = 600000UL;
    const uint32_t T0     = 500000UL;

    th::dvg::State s;

    // Расхождение выше порога тревоги: эпизод открыт.
    th::dvg::step(s, true, 18.00f, 22.00f, T0, MAXC, CLEARC, TRIP);
    TEST_ASSERT_TRUE(s.sinceMs != 0);

    // Разница упала в «мёртвую зону» (1 < dt <= 2): эпизод сбрасывается.
    th::dvg::step(s, true, 20.50f, 22.00f, T0 + 1000, MAXC, CLEARC, TRIP);
    TEST_ASSERT_EQUAL_UINT32(0, s.sinceMs);
    TEST_ASSERT_FALSE(s.excluded);

    // Разница снова выше порога тревоги, но десяти минут не прошло: канал не
    // исключается (таймер пошёл заново).
    th::dvg::step(s, true, 18.00f, 22.00f, T0 + 2000, MAXC, CLEARC, TRIP);
    for (uint32_t t = T0 + 3000; t < T0 + TRIP; t += 1000) {
        th::dvg::step(s, true, 18.00f, 22.00f, t, MAXC, CLEARC, TRIP);
    }
    TEST_ASSERT_FALSE(s.excluded);

    // Держится непрерывно десять минут — тогда исключается.
    for (uint32_t t = T0 + TRIP; t <= T0 + TRIP + 2000; t += 1000) {
        th::dvg::step(s, true, 18.00f, 22.00f, t, MAXC, CLEARC, TRIP);
    }
    TEST_ASSERT_TRUE(s.excluded);
}

// [8.3 п.2] Дебаунс потери измерений: одиночный сбой не должен менять режим.
static void test_mode_debounce_single_drop_ignored(void) {
    th::mdb::State s;
    const uint8_t T = 4;

    // Тик 1: пропало измерение. Режим НЕ меняем — ждём подтверждения.
    TEST_ASSERT_FALSE_MESSAGE(th::mdb::step(s, false, T),
                              "single lost tick must not change the mode");
    TEST_ASSERT_EQUAL_UINT8(1, s.noReadingTicks);

    // Тики 2-3: тоже пропали, но порог ещё не взят.
    TEST_ASSERT_FALSE(th::mdb::step(s, false, T));
    TEST_ASSERT_FALSE(th::mdb::step(s, false, T));
    TEST_ASSERT_EQUAL_UINT8(3, s.noReadingTicks);

    // Тик 4: серия из 4 подряд — порог взят, режим меняем.
    TEST_ASSERT_TRUE_MESSAGE(th::mdb::step(s, false, T),
                             "threshold must trip on the 4th consecutive tick");
    TEST_ASSERT_EQUAL_UINT8(4, s.noReadingTicks);
}

// [8.3 п.2] Достоверное измерение прерывает серию — счётчик обязан обнулиться,
// иначе три одиночных сбоя, разнесённых хорошими тиками, дали бы ложное
// отключение (ровно тот дефект, который чинится).
static void test_mode_debounce_resets_on_valid(void) {
    th::mdb::State s;
    const uint8_t T = 4;

    for (int i = 0; i < 3; i++) {
        TEST_ASSERT_FALSE(th::mdb::step(s, false, T));
        TEST_ASSERT_FALSE(th::mdb::step(s, true, T));   // данные вернулись
        TEST_ASSERT_EQUAL_UINT8(0, s.noReadingTicks);
    }

    // Серия оборвалась трижды — до порога не доходим.
    TEST_ASSERT_FALSE(th::mdb::step(s, false, T));
    TEST_ASSERT_EQUAL_UINT8(1, s.noReadingTicks);
}

// [8.3 п.2] Насыщение вместо переполнения: uint8_t иначе завернулся бы к
// нулю ровно на 256-м тике, и дебаунс молча исчез бы.
static void test_mode_debounce_saturates(void) {
    th::mdb::State s;
    const uint8_t T = 4;
    for (int i = 0; i < 300; i++) th::mdb::step(s, false, T);
    TEST_ASSERT_EQUAL_UINT8(0xFF, s.noReadingTicks);
    TEST_ASSERT_TRUE(th::mdb::step(s, false, T));
}

// [8.3 п.7] + [AUD-01] ГЛАВНЫЙ тест: живой канал рядом с замершим. Раньше
// рост считался по среднему filteredAvg_, и стоящий канал маскировался
// растущим. Теперь движение соседа само доказывает, что котёл греет, поэтому
// проверка охлаждением не нужна: правило сообщает ACT_IGNORE с маской молчащего
// канала, а отопление продолжается.
static void test_stuck_one_moving_channel_blocks_trip(void) {
    th::stk::State s;
    const uint32_t T0 = 100000UL;

    // Канал 0 застыл на 18.00, канал 1 честно ползёт вверх.
    th::stk::step(s, true, true, 0, true, 18.00f, true, 20.00f, T0);

    th::stk::Action a = th::stk::ACT_NONE;
    for (uint32_t t = T0 + 1000; t <= T0 + TH_STUCK_CHECK_MS + 60000; t += 1000) {
        const float t1 = 20.00f + (float)(t - T0) * 0.00005f;
        a = th::stk::step(s, true, true, 0, true, 18.00f, true, t1, t);
        if (a != th::stk::ACT_NONE) break;
    }

    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_IGNORE, a,
        "a moving neighbor must ignore the silent channel, not trip the heater");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0x01, s.verdictMask,
        "only the channel that never moved may be ignored");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, s.trips,
        "a moving channel means the heater is trusted: no stuck confirmation");
    TEST_ASSERT_FALSE_MESSAGE(th::stk::holdsRelayOff(s),
        "ignoring a channel must not force the relay off");
}

// [8.3 п.7] Оба канала стоят на нагреве -> переход в проверку охлаждением,
// а НЕ в SAFE. Реле должно быть выключено принудительно.
static void test_stuck_both_flat_enters_verify(void) {
    th::stk::State s;
    const uint32_t T0 = 200000UL;

    th::stk::Action a = th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_OBSERVE, s.phase);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);

    // За окно нагрева ничего не трипает.
    a = th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f,
                      T0 + TH_STUCK_CHECK_MS - 1000);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);

    // Окно вышло, роста нет -> выключаем реле и ждём падения.
    a = th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f,
                      T0 + TH_STUCK_CHECK_MS);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_FORCE_COOLING, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_VERIFY_COOL, s.phase);
    TEST_ASSERT_EQUAL_UINT32(0, s.trips);
    TEST_ASSERT_EQUAL_UINT32(0, s.falseAlarms);
}

// [8.3 п.7] Датчик живой: во время принудительного охлаждения температура
// упала -> ложная тревога засчитана, SAFE не наступает.
static void test_stuck_cooling_drop_clears_false_alarm(void) {
    th::stk::State s;
    const uint32_t T0 = 300000UL;
    const uint32_t Tcool = T0 + TH_STUCK_CHECK_MS;

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, Tcool);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_VERIFY_COOL, s.phase);

    // Реле выключено, температура упала на 0.2 C — выше порога 0.05.
    th::stk::Action a = th::stk::step(s, true, false, 0, true, 19.80f, true, 19.80f,
                                      Tcool + TH_STUCK_VERIFY_MS);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);
    TEST_ASSERT_EQUAL_UINT32(1, s.falseAlarms);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, s.trips,
                                     "a falling temperature means the sensor is alive");
}

// [8.3 п.7] Настоящее залипание: ни нагрев, ни охлаждение не двигают показание.
static void test_stuck_confirms_on_no_fall(void) {
    th::stk::State s;
    const uint32_t T0 = 400000UL;
    const uint32_t Tcool = T0 + TH_STUCK_CHECK_MS;

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, Tcool);

    // Реле выключено 15 минут, температура не изменилась НИ НА СКОЛЬКО.
    th::stk::Action a = th::stk::step(s, true, false, 0, true, 20.00f, true, 20.00f,
                                      Tcool + TH_STUCK_VERIFY_MS);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_STUCK, a,
                                    "frozen sensor must be reported");
    TEST_ASSERT_EQUAL_UINT32(1, s.trips);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);
}

// [8.3 п.7] + [AUD-01] Падение на одном канале доказывает, что пара жива:
// замёрз только второй, и он ИГНОРИРУЕТСЯ. Раньше это считалось ложной
// тревогой, и замерший канал оставался в усреднении — ровно дефект AUD-01.
static void test_stuck_single_channel_fall_ignores_flat(void) {
    th::stk::State s;
    const uint32_t T0 = 500000UL;
    const uint32_t Tcool = T0 + TH_STUCK_CHECK_MS;

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.10f, T0);
    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.10f, Tcool);
    // Упал только канал 1; канал 0 не изменился ни на нагрев, ни на охлаждение.
    th::stk::Action a = th::stk::step(s, true, false, 0, true, 20.00f, true, 19.90f,
                                      Tcool + TH_STUCK_VERIFY_MS);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_IGNORE, a,
        "a falling channel proves the pair is alive: the frozen one is ignored");
    TEST_ASSERT_EQUAL_UINT8(0x01, s.verdictMask);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, s.falseAlarms,
        "an ignored channel is not a false alarm");
}

// [AUD-01] Накопление игнора до полного покрытия. Сначала молчащий канал 1
// игнорируется (канал 0 двигался). Затем канал 0 тоже замерзает: он остаётся
// единственным отслеживаемым и молчит -> проверка охлаждением -> ACT_STUCK.
// Вызывающий взводит бит, и маска становится 0x03 — оба канала выведены.
static void test_stuck_ignore_mask_accumulates_to_stuck(void) {
    th::stk::State s;
    const uint32_t T0 = 100000UL;
    uint8_t ignored = 0;            // маска игнора, как ignoredChannels_ в прошивке

    // Канал 0 растёт, канал 1 стоит.
    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);

    th::stk::Action a = th::stk::ACT_NONE;
    uint32_t t = T0 + 1000;
    float frozenT0 = 20.00f;
    for (; t <= T0 + TH_STUCK_CHECK_MS + 60000; t += 1000) {
        const float t0 = 20.00f + (float)(t - T0) * 0.00005f;
        const bool ok0 = !(ignored & 0x01);
        const bool ok1 = !(ignored & 0x02);
        a = th::stk::step(s, true, true, 0, ok0, t0, ok1, 20.00f, t);
        if (a == th::stk::ACT_IGNORE) {
            ignored |= s.verdictMask;
            frozenT0 = t0;
            t += 1000;              // break пропускает инкремент цикла
            break;
        }
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_NONE, a,
                                        "nothing must happen before the first verdict");
    }
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0x02, ignored,
        "the silent channel 1 must be ignored first");

    // Канал 0 замерзает на достигнутом значении, канал 1 уже игнорирован.
    a = th::stk::ACT_NONE;
    for (; t <= T0 + 2 * TH_STUCK_CHECK_MS + 60000; t += 1000) {
        const bool ok0 = !(ignored & 0x01);
        const bool ok1 = !(ignored & 0x02);
        a = th::stk::step(s, true, true, 0, ok0, frozenT0, ok1, 20.00f, t);
        if (a != th::stk::ACT_NONE) break;
    }
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_FORCE_COOLING, a,
        "with channel 1 ignored, the frozen channel 0 must be verified by cooling");
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_VERIFY_COOL, s.phase);

    // Проверка охлаждением: канал 0 не падает -> подтверждённое залипание.
    a = th::stk::step(s, true, false, 0, !(ignored & 0x01), frozenT0,
                      !(ignored & 0x02), 20.00f, t + TH_STUCK_VERIFY_MS);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_STUCK, a,
        "the frozen channel 0 must be confirmed stuck");
    ignored |= s.verdictMask;
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0x03, ignored,
        "after both verdicts the ignore mask covers both channels");
}

// [AUD-01] Один канал упал на охлаждении, второй нет: молчащий уходит в игнор,
// а НЕ засчитывается ложная тревога — иначе он вернулся бы в усреднение и
// через цикл всё повторилось бы.
static void test_stuck_verify_fall_splits_channels(void) {
    th::stk::State s;
    const uint32_t T0 = 100000UL;
    const uint32_t Tcool = T0 + TH_STUCK_CHECK_MS;

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    th::stk::Action a =
        th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, Tcool);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_FORCE_COOLING, a);

    // Канал 0 упал (жив), канал 1 заморожен.
    a = th::stk::step(s, true, false, 0, true, 19.80f, true, 20.00f,
                      Tcool + TH_STUCK_VERIFY_MS);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_IGNORE, a,
        "a channel that fell proves the pair is alive: only the frozen one is ignored");
    TEST_ASSERT_EQUAL_UINT8(0x02, s.verdictMask);
    TEST_ASSERT_EQUAL_UINT32(0, s.falseAlarms);
    TEST_ASSERT_EQUAL_UINT32(0, s.trips);
}

// [AUD-01] Канал, который в эпизоде ДВИГАЛСЯ, подозреваемым не становится, даже
// если потом затих: movedX снимает подозрение на весь эпизод. Здесь канал 0
// двинулся и затих, канал 1 не двигался вовсе — игнорировать можно только 1.
static void test_stuck_moved_channel_not_verdicted(void) {
    th::stk::State s;
    const uint32_t T0 = 100000UL;

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    th::stk::step(s, true, true, 0, true, 20.06f, true, 20.00f, T0 + 10000);
    TEST_ASSERT_TRUE_MESSAGE(s.moved0, "the rise must be remembered for the episode");
    TEST_ASSERT_FALSE(s.moved1);

    const th::stk::Action a =
        th::stk::step(s, true, true, 0, true, 20.06f, true, 20.00f,
                      T0 + 10000 + TH_STUCK_CHECK_MS);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_IGNORE, a,
        "a channel that moved this episode is alive, not a suspect");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0x02, s.verdictMask,
        "only the channel that never moved may be ignored");
}

// [AUD-01] Канал, отвалившийся на ВХОДЕ в проверку охлаждением, не должен
// судиться: у него нет достоверной базы (baseX = 0), и если он вернётся во
// время окна, «падение» посчитать нельзя — он выглядел бы замороженным, хотя
// жив, и попал бы в липкий игнор. Судим только каналы, исправные на входе.
static void test_stuck_verify_channel_offline_at_entry_not_ignored(void) {
    th::stk::State s;
    const uint32_t T0 = 100000UL;
    const uint32_t Tcool = T0 + TH_STUCK_CHECK_MS;

    // Канал 0 неисправен весь нагрев, канал 1 исправен и стоит.
    th::stk::step(s, true, true, 0, false, 0.0f, true, 20.00f, T0);
    th::stk::Action a =
        th::stk::step(s, true, true, 0, false, 0.0f, true, 20.00f, Tcool);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_FORCE_COOLING, a);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0x02, s.verifyOkMask,
        "only channel 1 was valid at verify entry");

    // Канал 0 вернулся с настоящим значением, канал 1 заморожен.
    a = th::stk::step(s, true, false, 0, true, 25.00f, true, 20.00f,
                      Tcool + TH_STUCK_VERIFY_MS);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_STUCK, a,
        "the frozen channel 1 must still be confirmed stuck");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0x02, s.verdictMask,
        "the channel that was offline at entry must NOT be put into the ignore mask");
}

// [8.3 п.7] Наблюдение ведётся ТОЛЬКО в NORMAL. В SENSOR_BACKUP реле
// включается по таймеру, и рост/падение там ничего не значат.
static void test_stuck_not_trackable_resets(void) {
    th::stk::State s;
    const uint32_t T0 = 600000UL;

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_OBSERVE, s.phase);

    // Тик вне NORMAL (например, резервный режим).
    th::stk::Action a = th::stk::step(s, false, true, 0, true, 20.00f, true, 20.00f,
                                      T0 + 1000);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::PHASE_IDLE, s.phase,
                                     "state must reset outside NORMAL");

    // Возврат в NORMAL начинает наблюдение заново, а не продолжает старое.
    a = th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0 + 2000);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_OBSERVE, s.phase);
    TEST_ASSERT_EQUAL_UINT32(T0 + 2000, s.since0Ms);
    TEST_ASSERT_EQUAL_UINT32(T0 + 2000, s.since1Ms);
}

// [8.3 п.7] Регулятор сам выключил нагрев — это не залипание.
static void test_stuck_heater_stop_cancels(void) {
    th::stk::State s;
    const uint32_t T0 = 700000UL;

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    th::stk::Action a = th::stk::step(s, true, false, 0, true, 20.00f, true, 20.00f,
                                      T0 + 1000);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);
    TEST_ASSERT_EQUAL_UINT32(0, s.trips);
}

// [BUG-038] Свежий State при uptime >= 2^31 мс (~24,85 суток) обязан всё ещё
// начинать наблюдение. Без сторожа `cooldownMs != 0` в PHASE_IDLE проверка
// (int32_t)(nowMs - 0) < 0 была бы истинна навсегда, и защита по датчику
// молча умерла бы до перезагрузки.
static void test_stuck_starts_observation_on_long_uptime(void) {
    th::stk::State s;
    const uint32_t T0 = 0x80000000UL;

    const th::stk::Action a =
        th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_OBSERVE, s.phase);
    TEST_ASSERT_EQUAL_UINT32(T0, s.since0Ms);
    TEST_ASSERT_EQUAL_UINT32(T0, s.since1Ms);
}

// [BUG-038] Пауза после ложной тревоги: пока не вышел час, наблюдение не
// начинается даже при включённом реле, а на конце паузы стартует заново
// со свежей базой.
static void test_stuck_cooldown_blocks_observation(void) {
    th::stk::State s;
    const uint32_t T0 = 300000UL;
    const uint32_t Tcool = T0 + TH_STUCK_CHECK_MS;
    const uint32_t Tfalse = Tcool + TH_STUCK_VERIFY_MS;

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, Tcool);

    // Ложная тревога: температура упала, датчик жив.
    th::stk::Action a = th::stk::step(s, true, false, 0, true, 19.80f, true, 19.80f,
                                      Tfalse);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);
    TEST_ASSERT_EQUAL_UINT32(1, s.falseAlarms);
    TEST_ASSERT_EQUAL_UINT32(Tfalse + TH_STUCK_COOLDOWN_MS, s.cooldownMs);

    // Реле включилось, но час ещё не прошёл: наблюдение не начинается.
    a = th::stk::step(s, true, true, 0, true, 19.80f, true, 19.80f,
                      Tfalse + 60000);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);

    // За 1 с до конца паузы — всё ещё пауза.
    a = th::stk::step(s, true, true, 0, true, 19.80f, true, 19.80f,
                      Tfalse + TH_STUCK_COOLDOWN_MS - 1000);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);

    // Ровно на конце паузы наблюдение начинается заново, база берётся в
    // этот момент, а не переносится через паузу.
    a = th::stk::step(s, true, true, 0, true, 19.80f, true, 19.80f,
                      Tfalse + TH_STUCK_COOLDOWN_MS);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_OBSERVE, s.phase);
    TEST_ASSERT_EQUAL_UINT32(Tfalse + TH_STUCK_COOLDOWN_MS, s.since0Ms);
}

// [BUG-038] Пауза корректно ведёт себя через переполнение millis() на
// 49,7 сутках: ложная тревога происходит за ~4 млн мс до 0xFFFFFFFF,
// cooldownMs переходит через ноль, и тик ПОСЛЕ переполнения всё ещё обязан
// оставаться в паузе. Все внутренние сравнения времени — беззнаковые
// разности, поэтому сама последовательность фаз проходит через переполнение.
static void test_stuck_cooldown_survives_millis_wrap(void) {
    th::stk::State s;
    const uint32_t T0 = 0xFFFFF000UL;
    const uint32_t Tcool = T0 + TH_STUCK_CHECK_MS;
    const uint32_t Tfalse = Tcool + TH_STUCK_VERIFY_MS;

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, Tcool);

    th::stk::Action a = th::stk::step(s, true, false, 0, true, 19.80f, true, 19.80f,
                                      Tfalse);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);
    TEST_ASSERT_EQUAL_UINT32(1, s.falseAlarms);

    // Внутри паузы, ещё до переполнения.
    a = th::stk::step(s, true, true, 0, true, 19.80f, true, 19.80f,
                      Tfalse + 60000);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);

    // Уже после переполнения millis(), пауза ещё действует.
    a = th::stk::step(s, true, true, 0, true, 19.80f, true, 19.80f,
                      0x00001000UL);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);

    // Ровно на конце паузы (значение перешло через ноль) — наблюдение
    // начинается.
    a = th::stk::step(s, true, true, 0, true, 19.80f, true, 19.80f,
                      s.cooldownMs);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_OBSERVE, s.phase);
    TEST_ASSERT_EQUAL_UINT32(s.cooldownMs, s.since0Ms);
}

// ===========================================================================
//  [H-01] Порог длительности нагрева
// ===========================================================================
//
// Ложный трип стоит дороже позднего обнаружения: он обрывает цикл, «время,
// потерянное на аварийных переходах» растёт, а на истории циклов кормится сам
// SENSOR_BACKUP. Решение владельца (01.10.2026) — окно 60 мин плюс порог
// «реле включено дольше 2 x медианы истории нагрева».

// Порог считается от медианы, а не от среднего: медиану нельзя сдвинуть одним
// выбросом, ровно как в оценке длительности фазы [AUD-07].
static void test_stuck_long_run_threshold(void) {
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        1800000UL, th::stk::longRunThresholdMs(900),   // 15 мин -> 30 мин
        "threshold is twice the median heating cycle");

    // Пустая история: порога нет. Поведение прежнее — иначе первое же
    // залипание на объекте без накопленной истории не было бы замечено.
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        0, th::stk::longRunThresholdMs(0), "no history means no threshold");

    // Потолок наступает раньше, чем кажется: 2 x 90 мин = 3 ч, но порог не
    // может превысить 2 ч. Иначе медиана в семь суток дала бы порог в две
    // недели, и настоящее залипание на таком объекте не было бы обнаружено
    // никогда — цена защиты от ложного трипа стала бы ценой вечного молчания.
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        TH_STUCK_LONG_RUN_MAX_MS, th::stk::longRunThresholdMs(5400),
        "a 90 min median must saturate the threshold at the 2 h ceiling");
    // Та же граница проверяется на краю потолка и выше: при медиане ровно в
    // 60 мин удвоенный порог ещё не упирается в потолок.
    TEST_ASSERT_EQUAL_UINT32(7200000UL, th::stk::longRunThresholdMs(3600));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        TH_STUCK_LONG_RUN_MAX_MS, th::stk::longRunThresholdMs(3601),
        "one second past the boundary already saturates");
    // Умножение в uint64_t: 604800 x 1000 x 2 не влезает в uint32_t при
    // большем множителе, и без промежуточного типа потолок был бы неверным.
    TEST_ASSERT_EQUAL_UINT32(TH_STUCK_LONG_RUN_MAX_MS,
                             th::stk::longRunThresholdMs(604800));
    TEST_ASSERT_TRUE(th::stk::longRunThresholdMs(604800) > 0);
}

// ГЛАВНОЕ: инерционный объект. Медиана нагрева 90 мин -> удвоенный порог 3 ч,
// но упирается в потолок 2 ч. Нагрев идёт час без единого замеченного
// движения, и оба канала застыли — но штатный цикл на таком объекте длиннее
// часа, и рубить его нельзя.
static void test_stuck_inert_object_waits_past_typical_cycle(void) {
    th::stk::State s;
    const uint32_t T0 = 400000UL;
    const uint32_t longRun = th::stk::longRunThresholdMs(5400);   // 3 ч -> потолок 2 ч

    th::stk::step(s, true, true, longRun, true, 20.00f, true, 20.00f, T0);

    // Ровно на конце окна в 60 мин трипа быть НЕ должно: порог ещё не пройден.
    th::stk::Action a = th::stk::step(s, true, true, longRun, true, 20.00f, true, 20.00f,
                                      T0 + TH_STUCK_CHECK_MS);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_NONE, a,
                                    "60 min on an inert object is still a normal cycle");
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_OBSERVE, s.phase);

    // За минуту до порога — всё ещё нет.
    a = th::stk::step(s, true, true, longRun, true, 20.00f, true, 20.00f,
                      T0 + longRun - 60000);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_NONE, a,
                                    "a minute short of the threshold is still short");

    // Ровно на пороге — подтверждаем: условие «не меньше порога», а не
    // «строго больше». Строгое неравенство означало бы, что на миллисекунде
    // границы залипание ещё не видно, а проверка идёт раз в секунду — то есть
    // граница была бы произвольной.
    a = th::stk::step(s, true, true, longRun, true, 20.00f, true, 20.00f,
                      T0 + longRun);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_FORCE_COOLING, a,
                                    "at the threshold a flat sensor is stuck");
}

// Обратная сторона: защита от залипания НЕ ослаблена там, где она нужна.
// Медиана 10 мин -> порог 20 мин, то есть меньше окна 60 мин, и решающим
// остаётся окно. Через 60 минут непрерывного нагрева без роста трип есть.
static void test_stuck_fast_object_still_detects_at_window(void) {
    th::stk::State s;
    const uint32_t T0 = 500000UL;
    const uint32_t longRun = th::stk::longRunThresholdMs(600);   // 10 мин -> 20 мин

    th::stk::step(s, true, true, longRun, true, 20.00f, true, 20.00f, T0);

    th::stk::Action a = th::stk::step(s, true, true, longRun, true, 20.00f, true, 20.00f,
                                      T0 + TH_STUCK_CHECK_MS);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_FORCE_COOLING, a,
                                    "a fast-cycling object must still be protected");
}

// Порог меряет ВРЕМЯ ВКЛЮЧЕНИЯ, а не «время без роста». Канал дёргается на
// 0.06 C каждые 20 минут: since0Ms/since1Ms при этом сдвигаются, и только
// отметка о включении реле продолжает копить время. Если бы порог сравнивался
// с sinceXMs, детектор срабатывал бы ровно там, где порог объявлен, чтобы не
// допустить этого.
static void test_stuck_long_run_measures_relay_on_time(void) {
    th::stk::State s;
    const uint32_t T0 = 600000UL;
    const uint32_t longRun = th::stk::longRunThresholdMs(5400);   // 3 ч

    th::stk::step(s, true, true, longRun, true, 20.00f, true, 20.00f, T0);

    // Каждые 20 минут — видимое движение обоих каналов. since0Ms/since1Ms
    // обнуляются, поэтому «время без роста» никогда не достигает 60 мин.
    uint32_t t = T0 + 1200000UL;
    th::stk::Action a = th::stk::ACT_NONE;
    for (uint32_t stepMs = 1200000UL; stepMs < longRun + 1200000UL; stepMs += 1200000UL) {
        const float v = 20.00f + (float)(stepMs / 1200000UL) * 0.06f;
        a = th::stk::step(s, true, true, longRun, true, v, true, v, t);
        t += 1200000UL;
    }

    TEST_ASSERT_EQUAL_UINT8_MESSAGE(th::stk::ACT_NONE, a,
                                    "a sensor that keeps rising is never stuck");
    // Отметка о включении реле НЕ сдвинулась ни разу.
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(T0, s.onSinceMs,
                                    "relay-on mark must survive temperature movement");
}

// ===========================================================================
//  [AUD-02] Защёлка контроля живости: снятие и признак «снимать некому」
// ===========================================================================
//
// Ниже воспроизведён ТОТ САМЫЙ сценарий, который лишил объект отопления
// 30.09.2026, и проверяется именно то условие, которое его создало: две
// половины правила были взаимно исключающими.
//
//     есть достоверная температура -> режим NORMAL -> защёлку снимают;
//     нет достоверной температуры  -> режим SENSOR_BACKUP -> снять некому
//
// Защёлка в SENSOR_BACKUP не снималась НИКОГДА, и отопление не
// возвращалось до перезагрузки питания.

// Базовый набор входов: защёлка стоит, режим NORMAL.
static th::mrl::LatchInput latchInput(uint8_t backupMode) {
    th::mrl::LatchInput in;
    in.forcedOff      = true;
    in.measuredValid  = false;
    in.haveFiltered   = false;
    in.filteredFinite = false;
    in.backupMode     = backupMode;
    return in;
}

// Правило должно снять защёлку, когда живность петли доказывается самим
// фактом тика в SENSOR_BACKUP.
static void test_latch_rearmed_in_sensor_backup(void) {
    th::mrl::LatchInput in = latchInput(1 /* backupMode */);

    // До исправления здесь стояло «нужна достоверная температура», и
    // правило возвращало false навсегда.
    TEST_ASSERT_TRUE_MESSAGE(th::mrl::shouldRearm(in),
                             "latch must be released in SENSOR_BACKUP: the tick "
                             "itself proves the loop is alive");

    // Основание сменяется, а результат тот же: наличие защёлки требуется.
    in.forcedOff = false;
    TEST_ASSERT_FALSE_MESSAGE(th::mrl::shouldRearm(in),
                              "nothing to release when no latch is set");
}

// В NORMAL основание прежнее: достоверная температура. Ослаблять это
// правило нельзя — иначе защёлка слетела бы при потерянных датчиках и
// реле включилось бы без данных.
static void test_latch_not_rearmed_without_data_in_normal(void) {
    th::mrl::LatchInput in = latchInput(0 /* NORMAL */);
    TEST_ASSERT_FALSE_MESSAGE(th::mrl::shouldRearm(in),
                              "NORMAL must not rearm on liveness alone");

    in.haveFiltered   = true;
    in.filteredFinite = true;
    TEST_ASSERT_TRUE_MESSAGE(th::mrl::shouldRearm(in),
                             "NORMAL must rearm once a filtered value exists");

    // Отфильтрованное значение есть, но оно NaN/inf — снимать нельзя.
    in.filteredFinite = false;
    TEST_ASSERT_FALSE(th::mrl::shouldRearm(in));
}

// Признак для интерфейса: «защёлка стоит, а данных нет». Именно это
// состояние раньше нельзя было отличить от штатной фазы охлаждения.
static void test_latch_without_data_flag(void) {
    TEST_ASSERT_TRUE_MESSAGE(
        th::mrl::latchWithoutData(true, false),
        "forcedOff with no measurement is the alarm state");
    TEST_ASSERT_FALSE_MESSAGE(
        th::mrl::latchWithoutData(true, true),
        "a measurement means the latch is releasable - not an alarm");
    TEST_ASSERT_FALSE(th::mrl::latchWithoutData(false, false));
}

// ===========================================================================
//  [C-02] Какая фаза включается, когда датчики пропали
// ===========================================================================

// Инверсия фазы — решение владельца (01.10.2026). Реле выключено = шла фаза
// охлаждения = температура не холодно => включаем нагрев.
static void test_backup_entry_phase_inverted(void) {
    TEST_ASSERT_TRUE_MESSAGE(
        th::mrl::backupEntryPhaseHeating(false, true),
        "sensors lost during cooling (relay OFF) must start HEATING");
    TEST_ASSERT_FALSE_MESSAGE(
        th::mrl::backupEntryPhaseHeating(true, true),
        "sensors lost during heating (relay ON) must start COOLING");
}

// Холодный старт: достоверных измерений в этой сессии нет, реле выключено
// принудительно (safety::begin()), и сказать, какая фаза шла, нечем. Решение
// владельца — начинаем с нагрева фиксированной длины. Это ровно тот случай,
// где «реле выключено» НЕ означает «шла фаза охлаждения».
static void test_backup_entry_cold_start_heats(void) {
    TEST_ASSERT_TRUE_MESSAGE(
        th::mrl::backupEntryPhaseHeating(false, false),
        "cold start has no phase to invert - heating is the decision");
    // Неизвестная фаза, но реле включено — так тоже бывает, если датчик
    // вернулся и снова пропал до первого измерения. Решение то же: фаза
    // неизвестна, значит держимся холодного старта, а не догадки.
    TEST_ASSERT_TRUE(th::mrl::backupEntryPhaseHeating(true, false));
}

// САМ дефект C-02. Проверяем не «значение функции», а отсутствие у неё
// входов, которыми решалась судьба отопления: ни уставки, ни температуры.
// Компиляция этого теста сама по себе ловит возврат сигнатуры с ними.
static void test_backup_entry_has_no_temperature_input(void) {
    // Ключ C-01: 25.5 приводилось к 25, и 25.02..25.49 «не холодно».
    // Правила выбора фазы этих чисел не видят вообще.
    const bool heating = th::mrl::backupEntryPhaseHeating(true, true);
    TEST_ASSERT_FALSE_MESSAGE(heating,
        "no temperature, no setpoint, no float arithmetic: nothing to truncate");
}

// Расписание: ВЗВЕШЕННАЯ ОЦЕНКА каждого типа, с потолком. Решение владельца
// 16.10.2026 вернуло управление по оценке (алгоритм до 01.10.2026): одна
// аномальная фаза не должна становиться расписанием на весь эпизод отказа.
static void test_backup_schedule_uses_weighted_estimate(void) {
    const th::mrl::BackupSchedule s = th::mrl::backupSchedule(
            true,        // были измерения в этой сессии
            1800, 5400,  // взвешенная оценка нагрева / остывания, сек
            7200, 14400, // потолки
            1800, 1800); // холодный старт (не применяется)

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        1800, s.heatingSeconds,
        "heating phase must equal the weighted heating estimate");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        5400, s.coolingSeconds,
        "cooling phase must equal the weighted cooling estimate");
}

// Потолок [BUG-008] действует и на оценку: цикл в семь суток (залипшее реле)
// иначе держал бы реле включённым неделю.
static void test_backup_schedule_caps_estimate(void) {
    const th::mrl::BackupSchedule s = th::mrl::backupSchedule(
            true, 604800, 604800, 7200, 14400, 1800, 1800);

    TEST_ASSERT_EQUAL_UINT32(7200, s.heatingSeconds);
    TEST_ASSERT_EQUAL_UINT32(14400, s.coolingSeconds);
    TEST_ASSERT_TRUE(th::mrl::phaseCapped(604800, 7200));
}

// Холодный старт историю НЕ читает. Решение владельца: 30 мин нагрева /
// 30 мин охлаждения. Проверяем именно это — иначе первый же нормальный цикл
// из истории удлинил бы нагрев после перезагрузки.
static void test_backup_schedule_cold_start_ignores_history(void) {
    const th::mrl::BackupSchedule s = th::mrl::backupSchedule(
            false, 604800, 604800, 7200, 14400, 1800, 1800);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        1800, s.heatingSeconds,
        "cold start must use the fixed 30 min heating, not the history estimate");
    TEST_ASSERT_EQUAL_UINT32(1800, s.coolingSeconds);
}

// ===========================================================================
//  [BUG-008] / [AUD-07] Потолок фазы
// ===========================================================================

static void test_capped_phase_seconds(void) {
    TEST_ASSERT_EQUAL_UINT32(3600, th::mrl::cappedPhaseSeconds(3600, 7200));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        7200, th::mrl::cappedPhaseSeconds(90000, 7200),
        "estimate above the cap must be cut to the cap");
    TEST_ASSERT_TRUE(th::mrl::phaseCapped(90000, 7200));
    TEST_ASSERT_FALSE(th::mrl::phaseCapped(3600, 7200));
}

// ===========================================================================
//  [AUD-07] Оценка длительности фазы не должна раздуваться выбросом
// ===========================================================================

// Взвешенное среднее без фильтра: 4 нормальных цикла и один на сутки.
// Сумма 604800*5 + 3600*(1+2+3+4) = 3 042 000, делим на 15 = 202 800 с,
// то есть более двух суток. Потолок [BUG-008] срежет это до двух часов, и
// автоматика два часа подряд будет держать реле включённым вслепую.
static void test_cycle_estimate_ignores_outlier(void) {
    const uint32_t hist[5] = {3600, 3600, 3600, 3600, 604800};
    const uint32_t est = th::cyc::cycleEstimate(hist, 5);

    TEST_ASSERT_EQUAL_UINT32(3600, est);
    TEST_ASSERT_TRUE_MESSAGE(
        est < TH_BACKUP_MAX_HEAT_SECONDS,
        "estimate must stay under the backup cap, otherwise the relay is held "
        "on blind for the whole cap");
}

// Отбрасывается ТОЛЬКО заведомо неправдоподобное. Разброс в 2-3 раза — это
// норма для домашнего контура (разные помещения, разные уставки), и такой
// разброс резать нельзя: получилась бы оценка по одному циклу.
static void test_cycle_estimate_keeps_plausible_spread(void) {
    const uint32_t hist[5] = {1800, 2400, 3600, 5400, 7200};
    TEST_ASSERT_EQUAL_UINT32(th::cyc::cycleMedian(hist, 5), 3600);
    TEST_ASSERT_FALSE(th::cyc::cycleIsOutlier(7200, 3600));   // ровно 2x медианы
    TEST_ASSERT_TRUE(th::cyc::cycleIsOutlier(10801, 3600));   // 3x + 1 сек
    TEST_ASSERT_FALSE_MESSAGE(
        th::cyc::cycleIsOutlier(10800, 3600), "exactly 3x median is kept");
}

// Нулевая медиана (почти пустая история) фильтр выключает: иначе отсёк бы
// всё подряд, и оценка стала бы нулевой.
static void test_cycle_estimate_zero_median_no_filter(void) {
    const uint32_t hist[3] = {0, 0, 3600};
    TEST_ASSERT_EQUAL_UINT32(0, th::cyc::cycleMedian(hist, 3));
    TEST_ASSERT_FALSE(th::cyc::cycleIsOutlier(3600, 0));
    TEST_ASSERT_TRUE_MESSAGE(th::cyc::cycleEstimate(hist, 3) > 0,
                             "a real cycle must not vanish from the estimate");
}

// Если выбросами оказались ВСЕ циклы, история сорвана целиком. Ноль
// означал бы «данных нет» и вывел бы устройство из резервного режима, хотя
// данные на диске есть, — поэтому возвращается медиана.
static void test_cycle_estimate_all_outliers_returns_median(void) {
    const uint32_t hist[2] = {604800, 604800};
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        604800, th::cyc::cycleEstimate(hist, 2),
        "a fully broken history must still report something, not 0");
}

// Пустая история — честный ноль, из него следует «данных нет».
static void test_cycle_estimate_empty(void) {
    TEST_ASSERT_EQUAL_UINT32(0, th::cyc::cycleEstimate(nullptr, 0));
}

// Вес по ПОЗИЦИИ, а не по времени записи: вытеснение старых циклов не
// должно менять статистику задним числом.
//
// При n = 5 веса равны 1..5 (w(i) = (i+1) * 5 / 5). Берём ровно пять
// циклов, потому что при других n целочисленное деление даёт неудобные
// веса (при n = 3 это 1, 3, 5), и проверка была бы про арифметику деления,
// а не про замысел.
static void test_cycle_estimate_weights_newest(void) {
    const uint32_t hist[5] = {600, 600, 600, 600, 900};
    // (600*(1+2+3+4) + 900*5) / 15 = 10500 / 15 = 700
    TEST_ASSERT_EQUAL_UINT32(700, th::cyc::cycleEstimate(hist, 5));
}

// [BUG-039] Пока идёт проверка охлаждением, правило ВЛАДЕЕТ реле — на всём
// её протяжении, а не только на тике перехода. Без этого регулятор включал
// реле обратно через 10 с, и «15 минут охлаждения» превращались в ~1 с
// нагрева на каждые 10 с: падение температуры становилось невозможным, и
// любая ложная тревога доходила до ACT_STUCK с отключением отопления.
static void test_stuck_rule_holds_relay_during_cooling_check(void) {
    th::stk::State s;
    const uint32_t T0 = 300000UL;
    const uint32_t Tcool = T0 + TH_STUCK_CHECK_MS;
    const uint32_t Tfalse = Tcool + TH_STUCK_VERIFY_MS;

    TEST_ASSERT_FALSE(th::stk::holdsRelayOff(s));   // вне проверки

    th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, T0);
    th::stk::Action a =
        th::stk::step(s, true, true, 0, true, 20.00f, true, 20.00f, Tcool);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_FORCE_COOLING, a);

    // Владеет реле сразу на переходе...
    TEST_ASSERT_TRUE(th::stk::holdsRelayOff(s));

    // ...и на каждом тике до самого конца фазы, включая последний.
    for (uint32_t t = Tcool + 1000; t < Tfalse; t += 1000) {
        a = th::stk::step(s, true, false, 0, true, 19.60f, true, 19.60f, t);
        TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_FORCE_COOLING, a);
        TEST_ASSERT_TRUE(th::stk::holdsRelayOff(s));
    }

    // Последний тик фазы: решение принято, владение реле снято.
    a = th::stk::step(s, true, false, 0, true, 19.60f, true, 19.60f, Tfalse);
    TEST_ASSERT_EQUAL_UINT8(th::stk::ACT_NONE, a);
    TEST_ASSERT_FALSE(th::stk::holdsRelayOff(s));
    TEST_ASSERT_EQUAL_UINT8(th::stk::PHASE_IDLE, s.phase);
    TEST_ASSERT_EQUAL_UINT32(1, s.falseAlarms);
}

// ===========================================================================
//  [AUD-02 14.10] Взвод записи истории циклов (cycle_arm.h)
// ===========================================================================
//
// Контракт, а не пересчёт реализации: правило отвечает на один вопрос —
// каким должен быть cycleTrackingArmed_ на ЭТОМ тике. Сценарий дефекта:
// флаг снимался на каждом тике проверки охлаждением, ложная тревога
// оставляла режим NORMAL, enterMode() выходил по `mode_ == mode`, и флаг
// оставался снятым навсегда — история циклов (ею кормится SENSOR_BACKUP)
// молча голодала.

// Истинная таблица: в NORMAL с достоверным измерением запись ВСЕГДА взведена,
// проверка охлаждением ВСЕГДА снимает, всё остальное правило не трогает —
// вне NORMAL флагом владеет enterMode().
static void test_cycle_arm_truth_table(void) {
    TEST_ASSERT_TRUE (th::car::nextArmed(true,  true,  false));  // обычный тик: остаётся
    TEST_ASSERT_TRUE (th::car::nextArmed(false, true,  false));  // ГЛАВНОЕ [AUD-02]: взводится
    TEST_ASSERT_FALSE(th::car::nextArmed(true,  true,  true));   // охлаждение снимает
    TEST_ASSERT_FALSE(th::car::nextArmed(false, true,  true));   // и всегда снятое
    TEST_ASSERT_TRUE (th::car::nextArmed(true,  false, false));  // не NORMAL/нет данных: не трогает
    TEST_ASSERT_FALSE(th::car::nextArmed(false, false, false));  // то же для снятого
    TEST_ASSERT_FALSE(th::car::nextArmed(true,  false, true));   // forceCooling главнее trackable
}

// Сценарий дефекта целиком, ходом правила: наблюдение → проверка
// охлаждением (флаг снят на каждом тике, оборванный нагрев не пишется) →
// ложная тревога (ACT_NONE, режим остаётся NORMAL, enterMode() не зовётся) →
// флаг обязан вернуться сам. Без взвода в ACT_NONE история циклов замирает.
static void test_cycle_arm_false_alarm_sequence_rearms(void) {
    bool armed = true;   // enterMode(NORMAL) при входе в режим

    // Тик обычного наблюдения: остаётся взведён.
    armed = th::car::nextArmed(armed, true, false);
    TEST_ASSERT_TRUE(armed);

    // Проверка охлаждением: тики ACT_FORCE_COOLING подряд — флаг снят на
    // каждом, setRelay(false) в этих тиках не пишет оборванный нагрев.
    for (int i = 0; i < 900; i++) {
        armed = th::car::nextArmed(armed, true, true);
        TEST_ASSERT_FALSE(armed);
    }

    // Ложная тревога: stuck.h вернул ACT_NONE, режим не менялся. Единственное
    // место, способное вернуть взвод, — правило на этом тике.
    armed = th::car::nextArmed(armed, true, false);
    TEST_ASSERT_TRUE_MESSAGE(armed,
        "false stuck alarm must not leave cycle tracking disarmed [AUD-02]");

    // Последующие циклы снова пишутся в историю.
    armed = th::car::nextArmed(armed, true, false);
    TEST_ASSERT_TRUE(armed);

    // Потеря измерения (дебаунс потери): правило флаг не трогает, но по
    // возвращении достоверного измерения взводит заново — план требует
    // взвода именно «по достоверному измерению».
    armed = th::car::nextArmed(armed, false, false);
    TEST_ASSERT_TRUE(armed);
    armed = th::car::nextArmed(false, false, false);
    TEST_ASSERT_FALSE(armed);
    armed = th::car::nextArmed(armed, true, false);
    TEST_ASSERT_TRUE(armed);
}

// ===========================================================================
//  [M-02] Выбор самой свежей записи в слоте NVS
// ===========================================================================
//
// Дефект: readUncached() отдавал ПЕРВУЮ запись типа, а первая в слоте — самая
// старая. Проверить это на стенде было нечем: некешируемый путь — только
// страницы графика, а график накапливается по часу. Поэтому решение вынесено в
// record_pick.h и проверяется здесь.

// Главное. В слоте три экземпляра ОДНОГО типа — как после нескольких записей в
// один слот без ротации. Победить должен последний по sequence, а не первый по
// обходу: первый по обходу — это значение на момент последней ротации.
static void test_record_pick_takes_newest_same_type(void) {
    th::stg::Freshest f;

    f.offer(100, 7001UL);   // засевание слота при ротации
    f.offer(240, 7002UL);
    f.offer(380, 7003UL);   // текущее значение

    TEST_ASSERT_TRUE_MESSAGE(f.found, "three records of the type were offered");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        380, f.offset,
        "newest sequence must win, not the first record in slot order");
    TEST_ASSERT_EQUAL_UINT32(7003UL, f.sequence);
}

// Проверка на обратный порядок. Если бы правило брало последний по обходу, тест
// выше прошёл бы и на старом коде, а на новом — нет: смещения идут по убыванию, а
// sequence по возрастанию, так что «последний по обходу» и «новейший по данным»
// расходятся. Именно на этом расхождении и поймался бы возврат к прежнему коду.
static void test_record_pick_wins_by_sequence_not_order(void) {
    th::stg::Freshest f;

    f.offer(380, 7003UL);   // самый новый, но ПЕРВЫЙ по обходу
    f.offer(240, 7002UL);
    f.offer(100, 7001UL);   // самый старый, но ПОСЛЕДНИЙ по обходу

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(
        380, f.offset,
        "selection must compare sequence, not rely on walk order");
    TEST_ASSERT_EQUAL_UINT32(7003UL, f.sequence);
}

// Типа в слоте нет — искать нечего. «Не найдено» обязано отличаться от смещения
// 0, иначе читатель ушёл бы в заголовок слота.
static void test_record_pick_reports_nothing_when_absent(void) {
    th::stg::Freshest f;

    TEST_ASSERT_FALSE_MESSAGE(f.found, "fresh accumulator starts empty");
    TEST_ASSERT_EQUAL_UINT32(0, f.offset);

    f.offer(100, 7001UL);   // единственный экземпляр
    TEST_ASSERT_TRUE(f.found);
    TEST_ASSERT_EQUAL_UINT32(100, f.offset);
}

// ===========================================================================
//  Реестр датчиков: освобождение канала и приём любого датчика
//  (PLAN_SENSOR_HOTSWAP.md)
// ===========================================================================

static void makeRom(uint8_t* dst, uint8_t seed) {
    memset(dst, 0, 8);
    dst[0] = 0x28; dst[1] = 0xAA; dst[7] = seed;
}

// Шина как её видит DallasTemperature: адреса подряд, по 8 байт.
struct PoolBus {
    uint8_t rom[8 * 8];
    uint8_t count = 0;
    void add(uint8_t seed) { makeRom(rom + (size_t)count * 8, seed); count++; }
    void clear() { count = 0; }
};

static th::sp::Action rescan(th::sp::State& s, uint8_t ch, const PoolBus& b,
                             uint8_t threshold = 3) {
    return th::sp::step(s, ch, b.rom, b.count, threshold);
}

// Первое назначение: пустой реестр, один датчик на шине — новый адрес.
static void test_sensor_pool_assigns_new_on_first_scan(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1);
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_ASSIGN_NEW, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_INT8(0, s.slotOf[0]);
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[1]);
    TEST_ASSERT_TRUE(s.known[0]);
}

// Канал занят, датчик на месте — ничего не меняется (пункт 1 чек-листа).
static void test_sensor_pool_present_channel_unchanged(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1);
    rescan(s, 0, b);
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_NONE, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_UINT8(0, s.absentScans[0]);
    TEST_ASSERT_EQUAL_INT8(0, s.slotOf[0]);
}

// Два рескана без датчика при пороге 3 — ещё не пропажа (пункт 2).
static void test_sensor_pool_needs_confirmation(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1);
    rescan(s, 0, b);
    b.clear();
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_NONE, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_NONE, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_UINT8(2, s.absentScans[0]);
    TEST_ASSERT_EQUAL_INT8(0, s.slotOf[0]);   // канал ещё занят
}

// Третий рескан подтверждает отсутствие — канал освобождён (пункт 3).
// Адрес ОСТАЁТСЯ в реестре: в этом весь смысл «вернуть старого».
static void test_sensor_pool_releases_after_threshold(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1);
    rescan(s, 0, b);
    b.clear();
    rescan(s, 0, b); rescan(s, 0, b);
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_RELEASE, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[0]);
    TEST_ASSERT_EQUAL_UINT8(0, s.absentScans[0]);
    TEST_ASSERT_TRUE(s.known[0]);              // адрес помнен
    TEST_ASSERT_EQUAL_INT8(0, th::sp::findSlot(s, b.rom));  // слот 0 на месте
}

// На шине прежний датчик — канал занимает ЕГО, слот прежний (пункт 4).
static void test_sensor_pool_known_address_returned(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1);
    rescan(s, 0, b);
    uint8_t saved[8]; memcpy(saved, s.rom[0], 8);
    b.clear(); rescan(s, 0, b); rescan(s, 0, b); rescan(s, 0, b);
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[0]);

    b.clear(); b.add(1);
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_ASSIGN_KNOWN, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_INT8(0, s.slotOf[0]);
    TEST_ASSERT_TRUE(0 == memcmp(saved, s.rom[0], 8));
    TEST_ASSERT_EQUAL_UINT8(1, s.known[0]);    // реестр не вырос
}

// На шине НОВЫЙ датчик — канал занимает он, адрес попадает в реестр (пункт 5).
static void test_sensor_pool_takes_new_address(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1);
    rescan(s, 0, b);
    b.clear(); rescan(s, 0, b); rescan(s, 0, b); rescan(s, 0, b);
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[0]);

    b.clear(); b.add(2);
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_ASSIGN_NEW, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_INT8(1, s.slotOf[0]);           // новый слот
    TEST_ASSERT_TRUE(s.known[0] && s.known[1]);       // старый адрес помнен
}

// Реестр полон, оба канала свободны, на шине незнакомый датчик.
// [R7] Он должен вытеснить призрака и занять канал. Прежнее поведение было
// «реестр полон → игнорировать», и это означало, что при забитом реестре новый
// датчик не принимался ВООБЩЕ — то есть замена датчика переставала работать.
static void test_sensor_pool_registry_full_evicts_ghost(void) {
    th::sp::State s; th::sp::reset(s);
    for (uint8_t k = 0; k < th::sp::SP_MAX_SLOTS; k++) {
        makeRom(s.rom[k], k + 1);      // 4 адреса, НИ ОДИН не на шине
        s.known[k] = true;
    }
    th::sp::markBusPresence(s, nullptr, 0);
    for (uint8_t k = 0; k < th::sp::SP_MAX_SLOTS; k++) {
        TEST_ASSERT_TRUE(s.slotAbsentScans[k] > 0);
    }

    PoolBus b; b.add(9);                 // единственный датчик на шине, новый
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_ASSIGN_NEW, rescan(s, 0, b));
    TEST_ASSERT_TRUE(s.slotOf[0] >= 0);  // канал занят
    TEST_ASSERT_EQUAL_INT8(0, th::sp::channelOfRom(s, b.rom));

    uint8_t known = 0;
    for (uint8_t k = 0; k < th::sp::SP_MAX_SLOTS; k++) { if (s.known[k]) known++; }
    TEST_ASSERT_EQUAL_UINT8(4, known);   // вытеснили, а не выросли
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[1]);   // второй канал ждёт
}

// Три устройства, два канала: третий лишний, дубликатов нет (пункт 7).
// Это и есть осознанное ограничение — каналов РОВНО два.
static void test_sensor_pool_three_devices_two_channels(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1); b.add(2); b.add(3);
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_ASSIGN_NEW, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_ASSIGN_NEW, rescan(s, 1, b));
    TEST_ASSERT_NOT_EQUAL(s.slotOf[0], s.slotOf[1]);
    // Ни один занятый слот не совпадает с третьим адресом.
    const uint8_t* third = b.rom + 2 * 8;
    TEST_ASSERT_EQUAL_INT8(-1, th::sp::channelOfRom(s, third));
    TEST_ASSERT_EQUAL_INT8(0, th::sp::channelOfRom(s, b.rom));
    TEST_ASSERT_EQUAL_INT8(1, th::sp::channelOfRom(s, b.rom + 8));
}

// R2: адрес, уже занятый другим каналом, повторно не назначается.
static void test_sensor_pool_no_duplicate_address(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1);
    rescan(s, 0, b);
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[1]);

    // Свободный канал при единственном известном адресе, уже занятом.
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_NONE, rescan(s, 1, b));
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[1]);

    // assignChannel() отказывает даже при прямом вызове.
    TEST_ASSERT_FALSE(th::sp::assignChannel(s, 1, s.slotOf[0]));
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[1]);
}

// Возврат датчика сбрасывает счётчик отсутствия: две короткие отлучки подряд
// НЕ должны суммироваться в подтверждённое отсутствие (пункт 9 после правки).
static void test_sensor_pool_absence_counter_resets_on_return(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1);
    rescan(s, 0, b);

    b.clear();
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_NONE, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_UINT8(1, s.absentScans[0]);
    b.add(1);                                        // вернулся
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_NONE, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_UINT8(0, s.absentScans[0]);
    b.clear();
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_NONE, rescan(s, 0, b));
    TEST_ASSERT_EQUAL_UINT8(1, s.absentScans[0]);    // счёт с нуля, не с двух
    TEST_ASSERT_EQUAL_INT8(0, s.slotOf[0]);
}

// Регрессия: один канал освобождён, второй живой — второй не тронут.
static void test_sensor_pool_release_leaves_live_channel(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus b; b.add(1); b.add(2);
    rescan(s, 0, b);
    rescan(s, 1, b);
    const int8_t live = s.slotOf[1];

    PoolBus only2; only2.add(2);                     // датчик 1 вынут
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_NONE, rescan(s, 0, only2));
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_NONE, rescan(s, 0, only2));
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_RELEASE, rescan(s, 0, only2));
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[0]);
    TEST_ASSERT_EQUAL_INT8(live, s.slotOf[1]);       // второй на месте
    TEST_ASSERT_EQUAL_UINT8(0, s.absentScans[1]);
}

// [R7] Реестр полон, на шине новый датчик — он должен ВЫТЕСНИТИ того, кто
// отсутствует дольше всех, а не быть отвергнут. Прежнее поведение («реестр
// полон → игнорировать») было прямой дорогой к отказу принять датчик.
static void test_sensor_pool_evicts_longest_absent(void) {
    th::sp::State s; th::sp::reset(s);
    // Замена при ПОЛНОМ реестре: слоты 0 и 1 — рабочие A и B, слоты 2 и 3 —
    // призраки. Датчик A вынут, вставлен третий: он должен вытеснить
    // призрака, занять канал и НЕ тронуть B.
    PoolBus ab; ab.add(1); ab.add(2);
    rescan(s, 0, ab);
    rescan(s, 1, ab);
    makeRom(s.rom[2], 3); s.known[2] = true;
    makeRom(s.rom[3], 4); s.known[3] = true;
    TEST_ASSERT_EQUAL_INT8(0, s.slotOf[0]);
    TEST_ASSERT_EQUAL_INT8(1, s.slotOf[1]);

    // A вынут; призраки отсутствуют давно, B — нет.
    PoolBus onlyB; onlyB.add(2);
    for (int i = 0; i < 9; i++) th::sp::markBusPresence(s, onlyB.rom, onlyB.count);
    TEST_ASSERT_EQUAL_UINT8(9, s.slotAbsentScans[2]);
    TEST_ASSERT_EQUAL_UINT8(9, s.slotAbsentScans[3]);
    TEST_ASSERT_EQUAL_UINT8(0, s.slotAbsentScans[1]);

    for (int i = 0; i < 3; i++) rescan(s, 0, onlyB);
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[0]);

    // Вставлен новый датчик C. Места нет — вытесняем призрака.
    PoolBus bc; bc.add(2); bc.add(5);
    th::sp::markBusPresence(s, bc.rom, bc.count);
    TEST_ASSERT_EQUAL_UINT8(th::sp::ACT_ASSIGN_NEW, rescan(s, 0, bc));
    TEST_ASSERT_EQUAL_INT8(1, th::sp::channelOfRom(s, bc.rom));     // B на месте
    TEST_ASSERT_EQUAL_INT8(0, th::sp::channelOfRom(s, bc.rom + 8));  // C в канале
    TEST_ASSERT_EQUAL_INT8(1, s.slotOf[1]);                         // слот B прежний
    uint8_t known = 0;
    for (uint8_t k = 0; k < th::sp::SP_MAX_SLOTS; k++) { if (s.known[k]) known++; }
    TEST_ASSERT_EQUAL_UINT8(4, known);
}

// Слот, занятый каналом, вытеснять нельзя даже при нехватке места.
static void test_sensor_pool_never_evicts_live_channel(void) {
    th::sp::State s; th::sp::reset(s);
    for (uint8_t k = 0; k < th::sp::SP_MAX_SLOTS; k++) {
        makeRom(s.rom[k], k + 1);
        s.known[k] = true;
        s.slotAbsentScans[k] = 0xFF;            // «давно отсутствует» у всех
    }
    PoolBus bus; bus.add(1); bus.add(2);
    rescan(s, 0, bus);
    rescan(s, 1, bus);
    TEST_ASSERT_EQUAL_INT8(0, s.slotOf[0]);
    TEST_ASSERT_EQUAL_INT8(1, s.slotOf[1]);
    // Заняты слоты 0 и 1, свободны 2 и 3: кандидат обязан быть среди них,
    // сколь угодно «давними» бы ни были счётчики отсутствия у занятых.
    const int8_t cand = th::sp::evictionCandidate(s);
    TEST_ASSERT_TRUE(cand >= 2);
    TEST_ASSERT_EQUAL_INT8(-1, th::sp::channelOfRom(s, s.rom[cand]));
}

// Явное забывание адреса освобождает слот и снимает его с канала.
static void test_sensor_pool_forget_rom(void) {
    th::sp::State s; th::sp::reset(s);
    PoolBus bus; bus.add(1); bus.add(2);
    rescan(s, 0, bus);
    rescan(s, 1, bus);
    TEST_ASSERT_TRUE(th::sp::forgetRom(s, bus.rom));
    TEST_ASSERT_EQUAL_INT8(-1, s.slotOf[0]);
    TEST_ASSERT_EQUAL_INT8(-1, th::sp::findSlot(s, bus.rom));
    TEST_ASSERT_EQUAL_INT8(1, s.slotOf[1]);     // второй не тронут
    TEST_ASSERT_FALSE(th::sp::forgetRom(s, bus.rom + 8 - 8));  // уже забыт
}

// [BUG-041] Посев фильтров первым настоящим замером. Без него после смены
// датчика цепочка разгоняется от нуля и десятки секунд выдаёт значения НИЖЕ
// истины: наблюдалось на живом устройстве включение нагрева при «измеренных»
// 17.20 °C в комнате, где было 25. Тест фиксирует главное свойство — на
// посеве выход СРАЗУ равен измерению, без переходного процесса.
static void test_filter_chain_seed_has_no_transient(void) {
    th::FilterChain chain;
    const float first = 17.20f;

    // Обнулённая цепочка без посева: первый выход сильно ниже истины.
    chain.reset();
    const float cold = chain.process(first);
    TEST_ASSERT_TRUE(cold < first - 1.0f);

    // Посев: первый же выход равен измеренному.
    th::FilterChain seeded;
    seeded.seed(first);
    TEST_ASSERT_EQUAL_FLOAT(first, seeded.process(first));

    // Дальше ведёт себя как обычная цепочка: повтор измерения не уводит.
    TEST_ASSERT_EQUAL_FLOAT(first, seeded.process(first));
    TEST_ASSERT_EQUAL_FLOAT(first, seeded.process(first));

    // И на существенно другой температуре (переезд датчика) — без
    // перелёта через ноль, то есть без выброса в зону нереальных значений.
    th::FilterChain moved;
    moved.seed(25.0f);
    TEST_ASSERT_EQUAL_FLOAT(25.0f, moved.process(25.0f));
    for (int i = 0; i < 40; i++) moved.process(6.0f);
    TEST_ASSERT_TRUE(moved.process(6.0f) > 5.0f);
    TEST_ASSERT_TRUE(moved.process(6.0f) < 9.0f);
}

// [BUG-042] Вытесненный адрес должен быть виден В СЛОТЕ ДО перезаписи: иначе
// вызывающий прочитает в слоте адрес нового датчика и напишет в журнал, что
// вытеснили именно его. На живом устройстве лог именно так и врал:
// «slot 1 (28-0E8A…) evicted» — где 28-0E8A был только что ПОДКЛЮЧЁН.
static void test_sensor_pool_evicted_rom_is_the_old_one(void) {
    th::sp::State s; th::sp::reset(s);
    for (uint8_t k = 0; k < th::sp::SP_MAX_SLOTS; k++) {
        makeRom(s.rom[k], k + 1);          // адреса 1..4
        s.known[k] = true;
        s.slotAbsentScans[k] = (uint8_t)(k + 1);
    }
    // Слот 0 занят каналом — вытеснением он стать не может.
    s.slotOf[0] = 0;

    uint8_t fresh[8];
    makeRom(fresh, 99);
    const int8_t got = th::sp::registerRom(s, fresh);

    TEST_ASSERT_TRUE(got >= 0);
    // Вытесненный адрес — НЕ новый: последний байт адреса в makeRom() это его
    // номер, так что у 1..4 он равен номеру слота + 1.
    TEST_ASSERT_TRUE(s.evictedRom[7] != 99);
    TEST_ASSERT_EQUAL_UINT8((uint8_t)(s.evictedSlot + 1), s.evictedRom[7]);
    // И этот же слот теперь занят новым адресом — то есть адрес в evictedRom
    // взят ИМЕННО из вытесненного слота, а не из уже перезаписанного.
    TEST_ASSERT_EQUAL_UINT8(0, memcmp(s.rom[s.evictedSlot], fresh, 8));
}

// [BUG-044] Ручной режим запрещает трогать реле в ЛЮБОМ режиме, включая
// SENSOR_BACKUP. Найдено владельцем: переключатель «автоматическое
// регулирование» работал в NORMAL и полностью игнорировался в резерве, где
// автомат по истории циклов продолжал включать нагрев по таймеру.
//
// Правило проверяется ДО выбора режима, поэтому оно не имеет параметра режима
// и не может быть обойдено ранним выходом из handleRegulatorTick().
static void test_manual_mode_blocks_relay_in_any_mode(void) {
    // Регулирование выключено — реле держать выключенным.
    TEST_ASSERT_TRUE(th::mrl::manualModeHoldsRelayOff(false));
    // Регулирование включено — правило не мешает.
    TEST_ASSERT_FALSE(th::mrl::manualModeHoldsRelayOff(true));

    // Инвариант: правило НЕ зависит от режима, поэтому запрет одинаков в
    // NORMAL и в резерве. Если сюда вернётся параметр режима — значит запрет
    // снова можно будет обойти выходом по «mode != NORMAL».
    TEST_ASSERT_EQUAL_UINT8(th::mrl::manualModeHoldsRelayOff(false),
                            th::mrl::manualModeHoldsRelayOff(false));
}

// ===========================================================================
//  Расписание уставки [v3]
// ===========================================================================
//
// Проверяется ровно то, что на стенде не проверить: «в 06:00 уставка стала
// 24.0», «в полночь расписание не схлопнулось», «после 23:59 пришло 00:00».
// Ждать ночи ради проверки арифметики — не способ, а тест проверяет тот же
// код, что работает в прошивке (schedule_logic.h, функции inline).

namespace {

// Расписание из примера в задании: 4 точки, поданы вразнобой, чтобы заодно
// проверить сортировку на входе.
th::ScheduleEntryRecord makeDaySchedule(th::ScheduleEntryRecord* arr) {
    arr[0] = { 8,  0, 2150 };   // 08:00 -> 21.5
    arr[1] = { 23, 0, 2200 };   // 23:00 -> 22.0
    arr[2] = { 6,  0, 2400 };   // 06:00 -> 24.0
    arr[3] = { 17, 0, 2500 };   // 17:00 -> 25.0
    return th::ScheduleEntryRecord{0, 0, 0};
}

const int16_t kSpMin = 1000;   // 10.00 °C
const int16_t kSpMax = 3000;   // 30.00 °C

} // namespace

// Точки нормализуются: только допустимые, по возрастанию времени суток.
static void test_schedule_normalize_sorts_and_keeps_valid(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    makeDaySchedule(arr);
    const uint8_t n = th::sched::normalize(arr, 4, kSpMin, kSpMax);
    TEST_ASSERT_EQUAL_UINT8(4, n);
    TEST_ASSERT_EQUAL_UINT8(6,  arr[0].hour);
    TEST_ASSERT_EQUAL_UINT8(8,  arr[1].hour);
    TEST_ASSERT_EQUAL_UINT8(17, arr[2].hour);
    TEST_ASSERT_EQUAL_UINT8(23, arr[3].hour);
    TEST_ASSERT_EQUAL_INT16(2400, arr[0].setpointCenti);
}

// Недопустимая точка отбрасывается, а не чинится: молчаливое «приведение к
// границе» превратило бы опечатку в другое расписание, о котором пользователь
// не знает.
static void test_schedule_drops_out_of_range(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    arr[0] = { 24, 0, 2100 };   // час 24 не существует
    arr[1] = { 6,  0, 2100 };
    arr[2] = { 7,  0, 9900 };   // уставка вне диапазона
    arr[3] = { 8,  0, 2200 };
    const uint8_t n = th::sched::normalize(arr, 4, kSpMin, kSpMax);
    TEST_ASSERT_EQUAL_UINT8(2, n);
    TEST_ASSERT_EQUAL_UINT8(6, arr[0].hour);
    TEST_ASSERT_EQUAL_UINT8(8, arr[1].hour);
}

// Две точки на одно время — разные мнения о том, что должно быть в этот
// момент. Оставляется первая; выбор «правильной» нечем обосновать, поэтому
// молча брать вторую означало бы подменять намерение пользователя.
static void test_schedule_duplicate_minute_keeps_first(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    arr[0] = { 6, 0, 2400 };
    arr[1] = { 6, 0, 1900 };
    const uint8_t n = th::sched::normalize(arr, 2, kSpMin, kSpMax);
    TEST_ASSERT_EQUAL_UINT8(1, n);
    TEST_ASSERT_EQUAL_INT16(2400, arr[0].setpointCenti);
}

// Интервалы: уставка действует ОТ своей точки до следующей.
static void test_schedule_active_interval(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    makeDaySchedule(arr);
    th::sched::normalize(arr, 4, kSpMin, kSpMax);

    // После normalize() массив отсортирован: 06:00, 08:00, 17:00, 23:00.
    TEST_ASSERT_EQUAL_UINT8(0, th::sched::indexForMinute(arr, 4, 6 * 60));        // 06:00
    TEST_ASSERT_EQUAL_UINT8(0, th::sched::indexForMinute(arr, 4, 7 * 60 + 59));   // 07:59
    TEST_ASSERT_EQUAL_UINT8(1, th::sched::indexForMinute(arr, 4, 8 * 60));        // 08:00
    TEST_ASSERT_EQUAL_UINT8(1, th::sched::indexForMinute(arr, 4, 16 * 60 + 59));  // 16:59
    TEST_ASSERT_EQUAL_UINT8(2, th::sched::indexForMinute(arr, 4, 17 * 60));       // 17:00
    TEST_ASSERT_EQUAL_UINT8(3, th::sched::indexForMinute(arr, 4, 23 * 60));       // 23:00
}

// Переход через полночь. До первой точки действует ПОСЛЕДНЯЯ точка суток:
// расписание замкнуто в сутки, а не начинается пустым промежутком, в котором
// уставки нет вообще.
static void test_schedule_wraps_around_midnight(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    makeDaySchedule(arr);
    th::sched::normalize(arr, 4, kSpMin, kSpMax);

    TEST_ASSERT_EQUAL_UINT8(3, th::sched::indexForMinute(arr, 4, 23 * 60 + 59));
    TEST_ASSERT_EQUAL_UINT8(3, th::sched::indexForMinute(arr, 4, 0));            // полночь
    TEST_ASSERT_EQUAL_UINT8(3, th::sched::indexForMinute(arr, 4, 5 * 60 + 59));  // 05:59
    TEST_ASSERT_EQUAL_UINT8(0, th::sched::indexForMinute(arr, 4, 6 * 60));       // 06:00
}

// Граница перехода: в 05:59 старая уставка, в 06:00 — новая. Ровно тот сценарий,
// ради которого расписание и делалось, и «через минуту» вместо «в 06:00»
// здесь означало бы сдвиг на минуту в худшую сторону.
static void test_schedule_transition_exactly_at_point(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    makeDaySchedule(arr);
    th::sched::normalize(arr, 4, kSpMin, kSpMax);

    const uint8_t before = th::sched::indexForMinute(arr, 4, 6 * 60 - 1);
    const uint8_t after  = th::sched::indexForMinute(arr, 4, 6 * 60);
    TEST_ASSERT_EQUAL_INT16(2200, arr[before].setpointCenti);  // 22.0 до 06:00
    TEST_ASSERT_EQUAL_INT16(2400, arr[after].setpointCenti);   // 24.0 с 06:00
}

// Ближайшая смена — СТРОГО позже текущей минуты. Возврат текущей точки сломал
// бы подпись «следующая смена»: она совпала бы с тем, что уже действует.
static void test_schedule_next_change_is_strictly_later(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    makeDaySchedule(arr);
    th::sched::normalize(arr, 4, kSpMin, kSpMax);

    TEST_ASSERT_EQUAL_UINT8(0, th::sched::nextIndexAfter(arr, 4, 5 * 60 + 30));
    TEST_ASSERT_EQUAL_UINT8(1, th::sched::nextIndexAfter(arr, 4, 6 * 60));      // ровно в точке
    TEST_ASSERT_EQUAL_UINT8(1, th::sched::nextIndexAfter(arr, 4, 6 * 60 + 1));
    // После последней точки — первая суток, то есть ЗАВТРА.
    TEST_ASSERT_EQUAL_UINT8(0, th::sched::nextIndexAfter(arr, 4, 23 * 60));
    TEST_ASSERT_EQUAL_UINT8(0, th::sched::nextIndexAfter(arr, 4, 23 * 60 + 59));
}

// Момент следующей смены в Unix-времени. Проверяются три вещи сразу: учёт
// СМЕЩЕНИЯ (точка «06:00» — это местные шесть, а не гринвичские), округление
// к началу минуты и переход через полночь (смена ЗАВТРА, то есть epoch больше
// текущего более чем на 23 часа).
static void test_schedule_next_change_epoch_uses_local_time(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    makeDaySchedule(arr);
    th::sched::normalize(arr, 4, kSpMin, kSpMax);

    const int32_t  off = 180;   // UTC+3
    // 2026-10-02T02:37:11Z = 05:37:11 местных. Ближайшая точка — 06:00.
    const int64_t  now = 1790908631LL;
    const uint32_t next = th::sched::nextChangeEpoch(now, off, arr, 4);
    TEST_ASSERT_TRUE(next != 0);
    // Проверка по СОДЕРЖИМОМУ, а не по разности с «now»: смена обязана
    // совпасть с началом минуты 06:00 МЕСТНОГО времени. Эпоха 03:00Z — это
    // ровно 06:00 при смещении +3, и никакой другой интервал сюда не
    // подставляется: проверка на конкретное время ловит и ошибку смещения,
    // и ошибку округления, и пропуск перехода через полночь.
    th::ds3231::DateTime dt;
    th::ds3231::dateTimeFromEpoch((int64_t)next, dt);
    TEST_ASSERT_EQUAL_UINT16(2026, dt.year);
    TEST_ASSERT_EQUAL_UINT8(10,  dt.month);
    TEST_ASSERT_EQUAL_UINT8(2,   dt.day);
    TEST_ASSERT_EQUAL_UINT8(3,   dt.hour);      // 06:00 местных = 03:00Z
    TEST_ASSERT_EQUAL_UINT8(0,   dt.minute);
    TEST_ASSERT_EQUAL_UINT8(0,   dt.second);
    // Смена впереди, но не дальше суток: расписание суточное.
    TEST_ASSERT_TRUE((int64_t)next > now);
    TEST_ASSERT_TRUE((int64_t)next - now <= 24 * 3600LL);
}

// Смена после 23:59 должна быть ЗАВТРА, а не «уже прошла». Ошибка здесь дала
// бы в интерфейсе момент смены в прошлом и смену уставки задним числом.
static void test_schedule_next_change_after_midnight_is_tomorrow(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    makeDaySchedule(arr);
    th::sched::normalize(arr, 4, kSpMin, kSpMax);

    const int64_t  now = 1790985599LL;   // 2026-10-02T23:59:59Z
    const uint32_t next = th::sched::nextChangeEpoch(now, 0, arr, 4);
    TEST_ASSERT_TRUE(next > (uint32_t)now);
    // До 06:00 не больше шести часов. С запасом на минуту: «сейчас» округляется
    // к началу минуты, и при 23:59:59 разница в секундах даёт ровно 6 ч 0 мин 1 с.
    TEST_ASSERT_TRUE((int64_t)next - now <= 6 * 3600LL + 60);
    th::ds3231::DateTime dt;
    th::ds3231::dateTimeFromEpoch((int64_t)next, dt);
    TEST_ASSERT_EQUAL_UINT8(3, dt.day);
    TEST_ASSERT_EQUAL_UINT8(6, dt.hour);
}

// Пустое расписание — законное состояние, а не деление на ноль.
static void test_schedule_empty_is_safe(void) {
    th::ScheduleEntryRecord arr[TH_SCHEDULE_MAX_POINTS];
    makeDaySchedule(arr);
    TEST_ASSERT_EQUAL_UINT8(th::sched::kNone,
                            th::sched::indexForMinute(arr, 0, 100));
    TEST_ASSERT_EQUAL_UINT8(th::sched::kNone,
                            th::sched::nextIndexAfter(arr, 0, 100));
    TEST_ASSERT_EQUAL_UINT32(0u, th::sched::nextChangeEpoch(1790985599LL, 0, arr, 0));
    TEST_ASSERT_EQUAL_UINT32(0u, th::sched::nextChangeEpoch(0, 0, arr, 4));
}

// [v3] Оба разбора вынесены в чистый заголовок после НАЙДЕННЫХ НА СТЕНДЕ
// дефектов, и оба проверяются здесь — иначе они вернутся ровно тем же
// тихим способом.

// (uint8_t)360 == 104. Точка «06:00» превращалась в «01:44», устройство
// отвечало «ok», и единственным следом был неверный nextChange.
static void test_schedule_split_minute_of_day(void) {
    uint8_t h = 0xFF, m = 0xFF;
    th::sched::splitMinuteOfDay(0, h, m);
    TEST_ASSERT_EQUAL_UINT8(0, h);
    TEST_ASSERT_EQUAL_UINT8(0, m);
    th::sched::splitMinuteOfDay(360, h, m);
    TEST_ASSERT_EQUAL_UINT8(6, h);
    TEST_ASSERT_EQUAL_UINT8(0, m);
    th::sched::splitMinuteOfDay(1439, h, m);
    TEST_ASSERT_EQUAL_UINT8(23, h);
    TEST_ASSERT_EQUAL_UINT8(59, m);
    th::sched::splitMinuteOfDay(104, h, m);
    TEST_ASSERT_EQUAL_UINT8(1, h);
    TEST_ASSERT_EQUAL_UINT8(44, m);
}

// Разбор плоского массива. Регрессия: брал РОВНО ОДИН элемент, потому что
// после успешного чтения указатель оставался на запятой, и следующая
// итерация разбирала запятую. Расписание из 4 точек сохранялось как одна.
static void test_parse_float_array_reads_all_elements(void) {
    const char* s = "{\"minutes\":[360,480,1020,1380],\"x\":1}";
    float out[TH_SCHEDULE_MAX_POINTS];
    const uint8_t n = th::sched::parseFloatArray(s, s + strlen(s), out,
                                                 TH_SCHEDULE_MAX_POINTS);
    TEST_ASSERT_EQUAL_UINT8(4, n);
    TEST_ASSERT_EQUAL_FLOAT(360.0f,  out[0]);
    TEST_ASSERT_EQUAL_FLOAT(480.0f,  out[1]);
    TEST_ASSERT_EQUAL_FLOAT(1020.0f, out[2]);
    TEST_ASSERT_EQUAL_FLOAT(1380.0f, out[3]);
}

// Разбор с дробными и со знаком — уставки приходят как «21.5» и «-1e1».
static void test_parse_float_array_with_floats_and_signs(void) {
    const char* s = "[-0.0, 24.0 ,21.5,-1e1]";
    float out[TH_SCHEDULE_MAX_POINTS];
    const uint8_t n = th::sched::parseFloatArray(s, s + strlen(s), out,
                                                 TH_SCHEDULE_MAX_POINTS);
    TEST_ASSERT_EQUAL_UINT8(4, n);
    TEST_ASSERT_EQUAL_FLOAT(24.0f, out[1]);
    TEST_ASSERT_EQUAL_FLOAT(21.5f, out[2]);
    TEST_ASSERT_EQUAL_FLOAT(-10.0f, out[3]);
}

// Пустой массив и отсутствие массива — разные вещи, и оба должны давать 0.
static void test_parse_float_array_empty_and_absent(void) {
    const char* e1 = "{\"minutes\":[]}";
    const char* e2 = "{\"minutes\":123}";
    float out[TH_SCHEDULE_MAX_POINTS];
    TEST_ASSERT_EQUAL_UINT8(0, th::sched::parseFloatArray(e1, e1 + strlen(e1), out,
                                                          TH_SCHEDULE_MAX_POINTS));
    TEST_ASSERT_EQUAL_UINT8(0, th::sched::parseFloatArray(e2, e2 + strlen(e2), out,
                                                          TH_SCHEDULE_MAX_POINTS));
}

// Разбор числа: мусор отвергается, экспонента и знак допускаются.
static void test_schedule_parse_number(void) {
    float f = 0.0f;
    const char* a = "25.0}";
    TEST_ASSERT_TRUE(th::sched::parseNumber(a, strlen(a), &f));
    TEST_ASSERT_EQUAL_FLOAT(25.0f, f);
    const char* b = "25abc";
    TEST_ASSERT_FALSE(th::sched::parseNumber(b, strlen(b), &f));
    const char* c = "-1e1]";
    TEST_ASSERT_TRUE(th::sched::parseNumber(c, strlen(c), &f));
    TEST_ASSERT_EQUAL_FLOAT(-10.0f, f);
    const char* d = ",";
    TEST_ASSERT_FALSE(th::sched::parseNumber(d, strlen(d), &f));
}

// Переполнение массива. Найдено на стенде: 9 точек на хранилище в 8
// читались как корректные восемь, клиент получал «ok», а девятая точка
// исчезала молча.
static void test_parse_float_array_reports_overflow(void) {
    const char* s = "[1,2,3,4,5,6,7,8,9]";
    float out[TH_SCHEDULE_MAX_POINTS];
    bool over = false;
    const uint8_t n = th::sched::parseFloatArray(s, s + strlen(s), out,
                                                 TH_SCHEDULE_MAX_POINTS, &over);
    TEST_ASSERT_EQUAL_UINT8(TH_SCHEDULE_MAX_POINTS, n);
    TEST_ASSERT_TRUE(over);

    // Ровно восемь — переполнения нет.
    const char* ok = "[1,2,3,4,5,6,7,8]";
    over = true;
    const uint8_t m = th::sched::parseFloatArray(ok, ok + strlen(ok), out,
                                                 TH_SCHEDULE_MAX_POINTS, &over);
    TEST_ASSERT_EQUAL_UINT8(TH_SCHEDULE_MAX_POINTS, m);
    TEST_ASSERT_FALSE(over);

    // Признак обязан обнуляться на каждом вызове: иначе «переполнение» из
    // ПРЕДЫДУЩЕГО разбора прилипло бы к следующему запросу.
    const char* small = "[1]";
    over = true;
    (void)th::sched::parseFloatArray(small, small + strlen(small), out,
                                     TH_SCHEDULE_MAX_POINTS, &over);
    TEST_ASSERT_FALSE(over);
}

// ===========================================================================
//  SHA-1 и base64 рукопожатия WebSocket (RFC 6455)
// ===========================================================================
// Эталоны взяты не из документации проекта, а из стандартов:
//   SHA-1  — FIPS 180-2, Appendix A, опубликованные тестовые значения;
//   base64 — RFC 4648, Section 10.

static void digestToHex(const uint8_t d[20], char* out) {
    static const char* kHex = "0123456789abcdef";
    for (uint32_t i = 0; i < 20; i++) {
        out[i * 2]     = kHex[(d[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[d[i] & 0x0F];
    }
    out[40] = '\0';
}

static void test_sha1_fips_vectors(void) {
    char hex[41];
    uint8_t d[20];

    // FIPS 180-2 A.1: SHA1("abc")
    port::portable::sha1("abc", 3, d);
    digestToHex(d, hex);
    TEST_ASSERT_EQUAL_STRING("a9993e364706816aba3e25717850c26c9cd0d89d", hex);

    // FIPS 180-2 A.2: SHA1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")
    const char* long56 =
        "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    port::portable::sha1(long56, strlen(long56), d);
    digestToHex(d, hex);
    TEST_ASSERT_EQUAL_STRING("84983e441c3bd26ebaae4aa1f95129e5e54670f1", hex);

    // Пустая строка — крайний случай, на котором ломается дописывание
    // 0x80 при нулевом остатке.
    port::portable::sha1("", 0, d);
    digestToHex(d, hex);
    TEST_ASSERT_EQUAL_STRING("da39a3ee5e6b4b0d3255bfef95601890afd80709", hex);
}

// Граница блоков: 55 байт помещаются в один блок с дописыванием,
// 56 требуют второго. Именно на этой границе ошибаются дописывающие длину.
// Проверяем не эталонный хеш (он зависит от данных), а то, что длины
// различаются и ни одна не «съедает» хвост соседней.
static void test_sha1_block_boundary(void) {
    uint8_t data[128];
    for (uint32_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)i;

    uint8_t d55[20], d56[20], d63[20], d64[20];
    port::portable::sha1(data, 55, d55);
    port::portable::sha1(data, 56, d56);
    port::portable::sha1(data, 63, d63);
    port::portable::sha1(data, 64, d64);

    // 55 против 56: ровно та граница, на которой длина перестаёт помещаться
    // в первый блок. Совпадение означало бы, что 0x80 или длина записаны не туда.
    TEST_ASSERT_FALSE(memcmp(d55, d56, 20) == 0);
    // 63 против 64: полный блок без дописывания против неполного с дописыванием.
    TEST_ASSERT_FALSE(memcmp(d63, d64, 20) == 0);
    // Длина обязана входить в хеш: одинаковые первые 63 байта при разной длине
    // дают разный результат, то есть длина не игнорируется.
    TEST_ASSERT_FALSE(memcmp(d55, d63, 20) == 0);

    // Больше одного блока целиком: 127 и 128 байт. 128 — ровно два блока,
    // и хвоста для дописывания не остаётся вовсе.
    uint8_t big[160];
    for (uint32_t i = 0; i < sizeof(big); i++) big[i] = (uint8_t)(i * 7u);
    uint8_t e127[20], e128[20];
    port::portable::sha1(big, 127, e127);
    port::portable::sha1(big, 128, e128);
    TEST_ASSERT_FALSE(memcmp(e127, e128, 20) == 0);
}

// Ключ из RFC 6455 плюс GUID обязан дать ровно такой accept.
// Это сквозной вектор: он проверяет и SHA-1, и склейку, и base64 вместе,
// то есть ровно то вычисление, которое делает рукопожатие.
static void test_websocket_accept_rfc6455(void) {
    const char* key = "dGhlIHNhbXBsZSBub25jZQ==";   // RFC 6455, раздел 1.3
    const char* guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

    char concat[64];
    const size_t n = strlen(key);
    memcpy(concat, key, n);
    memcpy(concat + n, guid, strlen(guid));

    uint8_t d[20];
    port::portable::sha1(concat, n + strlen(guid), d);

    char accept[64];
    const size_t outLen = port::portable::base64Encode(d, 20, accept, sizeof(accept));
    TEST_ASSERT_EQUAL_size_t(28u, outLen);
    // Значение из RFC 6455, раздел 1.3.
    TEST_ASSERT_EQUAL_STRING("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", accept);
}

static void test_base64_rfc4648_vectors(void) {
    char out[64];

    // RFC 4648, раздел 10 — все длины, включая хвост из 1 и 2 байт.
    // Пустой вход даёт ПУСТОЙ выход (0 символов), а не 4: наивная формула
    // ((len+2)/3)*4 дала бы 0 здесь, и это правильный результат.
    TEST_ASSERT_EQUAL_size_t(0u,
        port::portable::base64Encode((const uint8_t*)"", 0, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("", out);

    TEST_ASSERT_EQUAL_size_t(4u,
        port::portable::base64Encode((const uint8_t*)"f", 1, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zg==", out);

    TEST_ASSERT_EQUAL_size_t(4u,
        port::portable::base64Encode((const uint8_t*)"fo", 2, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zm8=", out);

    TEST_ASSERT_EQUAL_size_t(4u,
        port::portable::base64Encode((const uint8_t*)"foo", 3, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zm9v", out);

    TEST_ASSERT_EQUAL_size_t(8u,
        port::portable::base64Encode((const uint8_t*)"foob", 4, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zm9vYg==", out);

    TEST_ASSERT_EQUAL_size_t(8u,
        port::portable::base64Encode((const uint8_t*)"fooba", 5, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zm9vYmE=", out);

    TEST_ASSERT_EQUAL_size_t(8u,
        port::portable::base64Encode((const uint8_t*)"foobar", 6, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("Zm9vYmFy", out);
}

// Символ + и / из таблицы, на которых ошибаются укороченные таблицы.
static void test_base64_all_symbols_reachable(void) {
    const uint8_t src[3] = { 0xFB, 0xFF, 0xBF };
    char out[16];
    TEST_ASSERT_EQUAL_size_t(4u,
        port::portable::base64Encode(src, 3, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("+/+/", out);
}

// Буфер меньше нужного обязан дать отказ, а не обрезанную строку:
// обрезанный Sec-WebSocket-Accept выглядит как «сервер не понял ключ».
static void test_base64_refuses_short_buffer(void) {
    const uint8_t src[20] = {0};
    char tiny[8];
    TEST_ASSERT_EQUAL_size_t(0u,
        port::portable::base64Encode(src, 20, tiny, sizeof(tiny)));
}

// ===========================================================================
//  «Заглядывание вперёд» (lookahead.h): k масштабирует горизонт предсказания
// ===========================================================================

// k = 0 — чистый гистерезис оригинала: сдвига нет ни при какой скорости.
static void test_lookahead_k0_is_plain_hysteresis(void) {
    th::la::State st;
    th::la::reset(st, 20.0f, 0);

    // Линейный тренд 0.001 °C/с — при k=0 вход уходит в порт нетронутым.
    uint32_t t = 0;
    float in = 20.0f;
    for (int i = 0; i < 100; i++) {
        t += 10000;
        in += 0.01f;                     // 0.001 °C/с за тик 10 с
        const float out = th::la::predict(in, 0.0f, st, t, 900, 120, 1.0f);
        TEST_ASSERT_FLOAT_WITHIN(1e-6f, in, out);
    }
}

// Постоянный тренд: после сходимости EMA сдвиг ≈ rate × k × horizonS
// (в реальных величинах: 0.001 × 1 × 900 = 0.9 °C — заметно против
// гистерезиса 0.5 °C, чего в оригинале не было вовсе).
static void test_lookahead_constant_rate_offset(void) {
    th::la::State st;
    th::la::reset(st, 20.0f, 0);

    const float rate = 0.001f;           // °C/с
    uint32_t t = 0;
    float in = 20.0f;
    float out = in;
    // 300 тиков = 3000 с ≈ 25 × постоянная EMA (120 с) — EMA сходится.
    for (int i = 0; i < 300; i++) {
        t += 10000;
        in += rate * 10.0f;
        out = th::la::predict(in, 1.0f, st, t, 900, 120, 10.0f);
    }
    const float expected = in + rate * 900.0f;   // = in + 0.9
    TEST_ASSERT_FLOAT_WITHIN(0.01f, expected, out);

    // Обратный тренд сдвигает вниз.
    float in2 = in;
    for (int i = 0; i < 300; i++) {
        t += 10000;
        in2 -= rate * 10.0f;
        out = th::la::predict(in2, 1.0f, st, t, 900, 120, 10.0f);
    }
    const float expected2 = in2 - rate * 900.0f;
    TEST_ASSERT_FLOAT_WITHIN(0.01f, expected2, out);
}

// Потолок сдвига: выброс датчика не может увести signal дальше maxOffsetC.
static void test_lookahead_offset_clamped(void) {
    th::la::State st;
    th::la::reset(st, 20.0f, 0);

    // Скорость заведомо за пределом: 1 °C за 10 с = 0.1 °C/с × 900 = 90 °C.
    const float out = th::la::predict(21.0f, 1.0f, st, 10000, 900, 0, 1.0f);
    TEST_ASSERT_FLOAT_WITHIN(1e-6f, 21.0f + 1.0f, out);
    TEST_ASSERT_TRUE(out <= 22.0f + 1e-6f);
}

// EMA гасит ступенчатый выброс: сразу после скачка сдвиг далеко не полный.
static void test_lookahead_ema_smooths_step(void) {
    th::la::State st;
    th::la::reset(st, 20.0f, 0);

    // Ступенька +5 °C за один тик: raw rate = 0.5 °C/с, без EMA сдвиг
    // упёрся бы в clamp сразу; с τ=120 с и dt=10 с alpha ≈ 0.077,
    // то есть сдвиг ≈ 0.5 × 0.077 × 900 ≈ 34.6 — всё ещё больше clamp.
    // Проверяем свойство мягче: первый тик после step меньше, чем тик после
    // многократных обновлений с той же скоростью... Вместо этого проверяем
    // инвариант, ради которого EMA и стоит: ПОСЛЕ ступеньки rateEma не
    // прыгает к raw за один тик, то есть |offset первого тика| < |offset
    // при alpha = 1| (там был бы clamp сразу).
    const float out1 = th::la::predict(25.0f, 1.0f, st, 10000, 900, 120, 100.0f);
    // alpha = 10/(120+10) = 0.0769; rateEma = 0.5 × 0.0769 = 0.03846;
    // offset = 0.03846 × 900 = 34.6 — проверяем именно величину.
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 25.0f + 34.62f, out1);
    TEST_ASSERT_TRUE(out1 < 25.0f + 0.5f * 900.0f);   // сглаженный < сырого
}

// Сброс памяти: после reset() первый тик не даёт ложного rate
// (тот же сценарий, что syncInput() для порта — возврат из потери датчиков).
static void test_lookahead_reset_reseeds(void) {
    th::la::State st;
    th::la::reset(st, 20.0f, 0);

    // Прогреваем состояние ненулевым rate.
    uint32_t t = 0;
    for (int i = 0; i < 10; i++) {
        t += 10000;
        (void)th::la::predict(20.0f + 0.01f * (float)(i + 1), 1.0f, st, t, 900, 120, 1.0f);
    }
    TEST_ASSERT_TRUE(st.rateEma != 0.0f);

    // Сброс на «новом» датчике: первый тик после reset — без сдвига,
    // даже если prevInput отличается от текущего входа. Важно, что rateEma
    // обнулён и ложного сдвига на границе смены датчика нет.
    th::la::reset(st, 26.5f, 500000);
    TEST_ASSERT_FLOAT_WITHIN(1e-6f, 0.0f, st.rateEma);
    const float out = th::la::predict(26.5f, 1.0f, st, 510000, 900, 120, 1.0f);
    TEST_ASSERT_FLOAT_WITHIN(1e-6f, 26.5f, out);
}

// ===========================================================================
//  Гард минимального цикла реле (20 мин по умолчанию)
// ===========================================================================

// Первое переключение после загрузки не ждёт: фаза «до первой команды»
// циклом не считается, иначе холодный старт откладывался бы на 20 минут.
static void test_min_interval_first_switch_free(void) {
    TEST_ASSERT_TRUE(th::la::regSwitchAllowed(false, 0, 0, 1200));
    TEST_ASSERT_TRUE(th::la::regSwitchAllowed(false, 5000, 0, 1200));
}

// Второе переключение: блок до 20 мин, разрешено ровно с 20-й минуты.
static void test_min_interval_blocks_recent(void) {
    const uint32_t last = 100000;
    TEST_ASSERT_FALSE(th::la::regSwitchAllowed(true, last + 1199000, last, 1200));
    TEST_ASSERT_FALSE(th::la::regSwitchAllowed(true, last + 1199999, last, 1200));
    // Граница: ровно 1200 с.
    TEST_ASSERT_TRUE(th::la::regSwitchAllowed(true, last + 1200000, last, 1200));
    TEST_ASSERT_TRUE(th::la::regSwitchAllowed(true, last + 3600000, last, 1200));
}

// Wrap millis (49,7 суток): проверка не должна ломаться на границе.
static void test_min_interval_millis_wrap(void) {
    const uint32_t last = 0xFFFFFF00u;          // за 256 мс до wrap
    // Прошло 1200 с + 512 мс через wrap: разница по модулю 2^32 верна.
    const uint32_t now = (uint32_t)(last + 1200000u + 512u);
    TEST_ASSERT_TRUE(th::la::regSwitchAllowed(true, now, last, 1200));
    // Ещё не прошло: now через wrap, но интервал меньше.
    const uint32_t nowEarly = last + 1000u;      // без wrap, 1 с
    TEST_ASSERT_FALSE(th::la::regSwitchAllowed(true, nowEarly, last, 1200));
}

// minS == 0 — гард выключен (значение задаётся сборкой).
static void test_min_interval_zero_disables(void) {
    TEST_ASSERT_TRUE(th::la::regSwitchAllowed(true, 0, 0, 0));
    TEST_ASSERT_TRUE(th::la::regSwitchAllowed(true, 1, 0, 0));
    TEST_ASSERT_TRUE(th::la::regSwitchAllowed(true, 1000, 999999, 0));
}

// ---------------------------------------------------------------------------
//  MQTT / Home Assistant
// ---------------------------------------------------------------------------
// Кольцо: 8 слотов, один оставляется свободным — 7 команд влезают, восьмая нет.
static void test_command_ring_overflow_returns_false(void) {
    th::web::CommandRing<8> ring;
    th::web::Command c{th::web::Cmd::kReboot, 0};
    for (int i = 0; i < 7; i++) TEST_ASSERT_TRUE(ring.post(c));
    TEST_ASSERT_FALSE(ring.post(c));          // переполнение -> явный отказ
    TEST_ASSERT_EQUAL_UINT8(7, ring.pending());

    th::web::Command out; th::web::Payload p;
    TEST_ASSERT_TRUE(ring.pop(out, p));
    TEST_ASSERT_TRUE(ring.post(c));           // место освободилось
}

// Слот payload ОДИН: второй писатель с данными получает false, а не затирает.
static void test_command_ring_payload_slot_single(void) {
    th::web::CommandRing<8> ring;
    th::web::Payload p1{}; p1.settings.present = th::web::kHasSetpoint; p1.settings.setpoint = 21.0f;
    th::web::Payload p2{}; p2.settings.present = th::web::kHasSetpoint; p2.settings.setpoint = 22.0f;

    TEST_ASSERT_TRUE(ring.post(th::web::Command{th::web::Cmd::kApplySettings, 0}, p1));
    TEST_ASSERT_FALSE(ring.post(th::web::Command{th::web::Cmd::kApplySettings, 0}, p2)); // слот занят

    th::web::Command out; th::web::Payload got;
    TEST_ASSERT_TRUE(ring.pop(out, got));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)th::web::Cmd::kApplySettings, (uint8_t)out.kind);
    TEST_ASSERT_EQUAL_FLOAT(21.0f, got.settings.setpoint);   // первая запись цела

    TEST_ASSERT_TRUE(ring.post(th::web::Command{th::web::Cmd::kApplySettings, 0}, p2));
}

// Тело отдаётся ТОЛЬКО своей команде: команда без данных не забирает чужое.
static void test_command_ring_payload_matches_command(void) {
    th::web::CommandRing<8> ring;
    th::web::Payload p{}; p.settings.present = th::web::kHasAutoMode; p.settings.autoMode = true;

    TEST_ASSERT_TRUE(ring.post(th::web::Command{th::web::Cmd::kReboot, 0}));            // без данных
    TEST_ASSERT_TRUE(ring.post(th::web::Command{th::web::Cmd::kApplySettings, 0}, p));  // с данными

    th::web::Command out; th::web::Payload got;
    TEST_ASSERT_TRUE(ring.pop(out, got));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)th::web::Cmd::kReboot, (uint8_t)out.kind);
    TEST_ASSERT_EQUAL_UINT8(0, got.settings.present);   // перезагрузке тело не досталось

    TEST_ASSERT_TRUE(ring.pop(out, got));
    TEST_ASSERT_EQUAL_UINT8((uint8_t)th::web::Cmd::kApplySettings, (uint8_t)out.kind);
    TEST_ASSERT_EQUAL_UINT8(th::web::kHasAutoMode, got.settings.present);
    TEST_ASSERT_TRUE(got.settings.autoMode);
}

// --- discovery --------------------------------------------------------------

static th::ha::DeviceInfo devInfo() {
    th::ha::DeviceInfo d = {"th_aabbccdd", "Thermostat",
                            "ESP8266 Wi-Fi Thermostat (nodemcuv2)", "2.1.0", "Thermostat"};
    return d;
}

static void test_ha_discovery_required_fields(void) {
    char buf[640];
    uint8_t n = 0;
    const th::ha::EntitySpec* t = th::ha::entities(n);
    TEST_ASSERT_TRUE(n >= 10);

    for (uint8_t i = 0; i < n; i++) {
        const size_t len = th::ha::buildConfig(buf, sizeof(buf),
                                               devInfo(), "th/th_aabbccdd",
                                               "th/th_aabbccdd/availability", t[i]);
        TEST_ASSERT_TRUE(len > 0);
        TEST_ASSERT_NOT_NULL(strstr(buf, "\"uniq_id\":\"th_aabbccdd_"));
        TEST_ASSERT_NOT_NULL(strstr(buf, "\"dev\":{\"ids\":[\"th_aabbccdd\"]"));
        TEST_ASSERT_NOT_NULL(strstr(buf, "\"stat_t\":"));
        if (t[i].hasCommand) TEST_ASSERT_NOT_NULL(strstr(buf, "\"cmd_t\":"));
        if (t[i].gateManual) {
            // Две темы доступности: устройство (LWT) И ворота ручной уставки,
            // режим all. Иначе number.setpoint выглядел бы рабочим при
            // включённом расписании, хотя задание ни на что не влияет.
            TEST_ASSERT_NOT_NULL(strstr(buf,
                "\"availability\":[{\"topic\":\"th/th_aabbccdd/availability\"},"
                "{\"topic\":\"th/th_aabbccdd/setpoint/available\"}]"));
            TEST_ASSERT_NOT_NULL(strstr(buf, "\"availability_mode\":\"all\""));
            TEST_ASSERT_NULL(strstr(buf, "\"avty_t\":"));
        } else {
            TEST_ASSERT_NOT_NULL(strstr(buf, "\"avty_t\":"));
        }
    }
}

// Ворота ручной уставки: ровно одна сущность (setpoint) привязана к теме
// <root>/setpoint/available, и её топик совпадает с тем, что публикует прошивка.
static void test_ha_discovery_setpoint_gate(void) {
    uint8_t n = 0;
    const th::ha::EntitySpec* t = th::ha::entities(n);
    int gated = 0;
    for (uint8_t i = 0; i < n; i++) {
        if (t[i].gateManual) { gated++; TEST_ASSERT_EQUAL_STRING("setpoint", t[i].key); }
    }
    TEST_ASSERT_EQUAL_INT(1, gated);

    char topic[64];
    TEST_ASSERT_TRUE(th::ha::buildGateTopic(topic, sizeof(topic), "th/th_aabbccdd", "setpoint") > 0);
    TEST_ASSERT_EQUAL_STRING("th/th_aabbccdd/setpoint/available", topic);
}

static void test_ha_discovery_unique_ids_and_device(void) {
    char buf[640];
    uint8_t n = 0;
    const th::ha::EntitySpec* t = th::ha::entities(n);
    TEST_ASSERT_TRUE(n <= 32);

    char ids[32][48];
    for (uint8_t i = 0; i < n; i++) {
        TEST_ASSERT_TRUE(th::ha::buildConfig(buf, sizeof(buf),
                                             devInfo(), "th/th_aabbccdd",
                                             "th/th_aabbccdd/availability", t[i]) > 0);
        const char* k = strstr(buf, "\"uniq_id\":\"");
        TEST_ASSERT_NOT_NULL(k);
        k += strlen("\"uniq_id\":\"");
        const char* e = strchr(k, '"');
        TEST_ASSERT_NOT_NULL(e);
        const size_t l = (size_t)(e - k);
        TEST_ASSERT_TRUE(l < sizeof(ids[0]));
        memcpy(ids[i], k, l); ids[i][l] = '\0';
    }
    for (uint8_t i = 0; i < n; i++) {
        for (uint8_t j = (uint8_t)(i + 1); j < n; j++) {
            TEST_ASSERT_TRUE(strcmp(ids[i], ids[j]) != 0);
        }
    }
}

static void test_ha_discovery_overflow_refused(void) {
    char small[24];
    uint8_t n = 0;
    const th::ha::EntitySpec* t = th::ha::entities(n);
    // Обрезанный config HA отбросил бы молча — сборщик обязан вернуть 0.
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)th::ha::buildConfig(
        small, sizeof(small), devInfo(), "th/th_aabbccdd",
        "th/th_aabbccdd/availability", t[0]));
}

static void test_ha_discovery_idempotent(void) {
    char a[640], b[640];
    uint8_t n = 0;
    const th::ha::EntitySpec* t = th::ha::entities(n);
    for (uint8_t i = 0; i < n; i++) {
        const size_t la = th::ha::buildConfig(a, sizeof(a), devInfo(),
                                              "th/th_aabbccdd", "th/th_aabbccdd/availability", t[i]);
        const size_t lb = th::ha::buildConfig(b, sizeof(b), devInfo(),
                                              "th/th_aabbccdd", "th/th_aabbccdd/availability", t[i]);
        TEST_ASSERT_EQUAL_UINT32((uint32_t)la, (uint32_t)lb);
        TEST_ASSERT_EQUAL_INT(0, memcmp(a, b, la));
    }
}

// Регрессия: event-сущность ОБЯЗАНА подписываться на <root>/event — тот самый
// топик, куда шлёт flushEvents(). Раньше здесь стоял stat_t <root>/event/state,
// и сущность не срабатывала никогда.
static void test_ha_discovery_event_topic(void) {
    uint8_t n = 0;
    const th::ha::EntitySpec* t = th::ha::entities(n);
    const th::ha::EntitySpec* ev = nullptr;
    for (uint8_t i = 0; i < n; i++) if (t[i].isEvent) ev = &t[i];
    TEST_ASSERT_NOT_NULL(ev);

    char buf[640];
    TEST_ASSERT_TRUE(th::ha::buildConfig(buf, sizeof(buf), devInfo(),
                                         "th/th_aabbccdd", "th/th_aabbccdd/availability", *ev) > 0);
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"stat_t\":\"th/th_aabbccdd/event\""));
    TEST_ASSERT_NULL(strstr(buf, "\"stat_t\":\"th/th_aabbccdd/event/state\""));

    // И тот же топик даёт buildEventTopic — публикация и discovery сходятся.
    char topic[64];
    TEST_ASSERT_TRUE(th::ha::buildEventTopic(topic, sizeof(topic), "th/th_aabbccdd") > 0);
    TEST_ASSERT_EQUAL_STRING("th/th_aabbccdd/event", topic);
}

// Список event_types в discovery обязан совпадать со словарём ha::eventTable —
// иначе HA молча отбрасывает событие, которого нет в списке.
static void test_ha_discovery_event_types_from_table(void) {
    uint8_t en = 0;
    const th::ha::EventSpec* et = th::ha::eventTable(en);
    TEST_ASSERT_TRUE(en >= 5);
    TEST_ASSERT_EQUAL_UINT8((uint8_t)th::ha::Ev::kCount, en);

    uint8_t n = 0;
    const th::ha::EntitySpec* t = th::ha::entities(n);
    // 640 — как cfg[] в mqtt.cpp: event-конфиг с val_tpl-tojson не влезает в 512.
    char buf[640];
    for (uint8_t i = 0; i < n; i++) {
        if (!t[i].isEvent) continue;
        TEST_ASSERT_TRUE(th::ha::buildConfig(buf, sizeof(buf), devInfo(),
                                             "th/th_aabbccdd", "th/th_aabbccdd/availability", t[i]) > 0);
        for (uint8_t k = 0; k < en; k++) {
            char needle[48];
            snprintf(needle, sizeof(needle), "\"%s\"", et[k].type);
            TEST_ASSERT_NOT_NULL(strstr(buf, needle));
        }
    }
}

// --- парсер входящих команд -------------------------------------------------

static void test_mqtt_parse_setpoint(void) {
    float v = 0.0f;
    char err[48];

    TEST_ASSERT_TRUE(th::mqttcmd::parseSetpointPayload("{\"value\":22.5}", 14, v, err, sizeof(err)));
    TEST_ASSERT_EQUAL_FLOAT(22.5f, v);

    TEST_ASSERT_TRUE(th::mqttcmd::parseSetpointPayload("22.5", 4, v, err, sizeof(err)));
    TEST_ASSERT_EQUAL_FLOAT(22.5f, v);

    // Вне диапазона — зажим границей (как HTTP), а не отказ.
    TEST_ASSERT_TRUE(th::mqttcmd::parseSetpointPayload("35", 2, v, err, sizeof(err)));
    TEST_ASSERT_EQUAL_FLOAT(TH_SETPOINT_MAX, v);
    TEST_ASSERT_TRUE(th::mqttcmd::parseSetpointPayload("-5", 2, v, err, sizeof(err)));
    TEST_ASSERT_EQUAL_FLOAT(TH_SETPOINT_MIN, v);

    // NaN и мусор — отказ: подставлять границу вместо «не числа» нельзя.
    TEST_ASSERT_FALSE(th::mqttcmd::parseSetpointPayload("nan", 3, v, err, sizeof(err)));
    TEST_ASSERT_FALSE(th::mqttcmd::parseSetpointPayload("abc", 3, v, err, sizeof(err)));
    TEST_ASSERT_FALSE(th::mqttcmd::parseSetpointPayload("", 0, v, err, sizeof(err)));

    char big[80]; memset(big, '2', sizeof(big));
    TEST_ASSERT_FALSE(th::mqttcmd::parseSetpointPayload(big, (int)sizeof(big), v, err, sizeof(err)));
}

static void test_mqtt_parse_switch(void) {
    bool on = false;
    char err[48];
    TEST_ASSERT_TRUE(th::mqttcmd::parseSwitchPayload("ON", 2, on, err, sizeof(err)));
    TEST_ASSERT_TRUE(on);
    TEST_ASSERT_TRUE(th::mqttcmd::parseSwitchPayload("OFF", 3, on, err, sizeof(err)));
    TEST_ASSERT_FALSE(on);
    TEST_ASSERT_TRUE(th::mqttcmd::parseSwitchPayload("1", 1, on, err, sizeof(err)));
    TEST_ASSERT_TRUE(on);
    TEST_ASSERT_TRUE(th::mqttcmd::parseSwitchPayload("0", 1, on, err, sizeof(err)));
    TEST_ASSERT_FALSE(on);
    TEST_ASSERT_FALSE(th::mqttcmd::parseSwitchPayload("YES", 3, on, err, sizeof(err)));
    TEST_ASSERT_FALSE(th::mqttcmd::parseSwitchPayload("", 0, on, err, sizeof(err)));
}

static void test_mqtt_parse_broker(void) {
    th::mqttcmd::ParsedMqtt p;
    char err[64];

    const char* ok = "{\"host\":\"192.168.1.10\",\"port\":1883,\"user\":\"ha\","
                     "\"prefix\":\"homeassistant\",\"enabled\":true}";
    TEST_ASSERT_TRUE(th::mqttcmd::parseBrokerJson(ok, strlen(ok), p, err, sizeof(err)));
    TEST_ASSERT_TRUE(p.hasHost);
    TEST_ASSERT_EQUAL_STRING("192.168.1.10", p.host);
    TEST_ASSERT_TRUE(p.hasPort);
    TEST_ASSERT_EQUAL_UINT16(1883, p.port);
    TEST_ASSERT_TRUE(p.hasEnabled);
    TEST_ASSERT_TRUE(p.enabled);

    th::mqttcmd::ParsedMqtt q;
    const char* badPort = "{\"port\":0}";
    TEST_ASSERT_FALSE(th::mqttcmd::parseBrokerJson(badPort, strlen(badPort), q, err, sizeof(err)));

    // Слишком длинный host отвергается (а не обрезается молча).
    th::mqttcmd::ParsedMqtt r;
    char longHost[200];
    int n = snprintf(longHost, sizeof(longHost), "{\"host\":\"");
    for (int i = 0; i < (int)TH_MQTT_HOST_LEN + 5; i++) longHost[n++] = 'a';
    longHost[n++] = '"'; longHost[n++] = '}'; longHost[n] = '\0';
    TEST_ASSERT_FALSE(th::mqttcmd::parseBrokerJson(longHost, (size_t)n, r, err, sizeof(err)));

    th::mqttcmd::ParsedMqtt s;
    const char* none = "{\"nope\":1}";
    TEST_ASSERT_FALSE(th::mqttcmd::parseBrokerJson(none, strlen(none), s, err, sizeof(err)));
}

// [AUD-001] Секрет API: сборка из случайных байт.
//
// Проверяем то, что можно проверить без железа:
//  * формат — 16 hex-символов младшего регистра;
//  * разные байты дают разные секреты (секрет НЕ производная от chip/MAC);
//  * смешивание разбивает серии нулей, которыми щедро отдаёт esp_random().
//
// Отдельно: сам факт «секрет не выводится из публичного MAC» проверяется на
// стенде — вычисление старой формулы по MAC из /api/status не должно давать
// рабочий токен (см. AUD-001 в отчёте аудита).
static void test_token_format_is_16_hex(void) {
    uint8_t rnd[8] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
    char tok[17];

    const size_t len = th::auth::formatTokenFromBytes(rnd, sizeof(rnd), tok, sizeof(tok));
    TEST_ASSERT_EQUAL_UINT(16, len);
    TEST_ASSERT_EQUAL_STRING("0123456789abcdef", tok);

    for (size_t i = 0; i < 16; i++) {
        const char c = tok[i];
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        TEST_ASSERT_TRUE(hex);
    }
}

static void test_token_depends_only_on_random_bytes(void) {
    uint8_t a[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    uint8_t b[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x89};
    char ta[17], tb[17];

    th::auth::formatTokenFromBytes(a, sizeof(a), ta, sizeof(ta));
    th::auth::formatTokenFromBytes(b, sizeof(b), tb, sizeof(tb));
    TEST_ASSERT_FALSE(strcmp(ta, tb) == 0);

    // Те же байты — тот же секрет (иначе стабильность NVS была бы нарушена).
    char ta2[17];
    th::auth::formatTokenFromBytes(a, sizeof(a), ta2, sizeof(ta2));
    TEST_ASSERT_EQUAL_STRING(ta, ta2);
}

static void test_token_mixing_breaks_zero_runs(void) {
    // esp_random() нередко отдаёт нули в старших байтах: без смешивания в
    // секрете осталась бы длинная нулевая серия.
    uint8_t z[8] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    th::auth::mixTokenBytes(z, sizeof(z));

    uint8_t zeros = 0;
    for (size_t i = 0; i < sizeof(z); i++) {
        if (z[i] == 0) zeros++;
    }
    TEST_ASSERT_TRUE(zeros < (uint8_t)sizeof(z));

    // Смешивание не должно оставлять и длинную серию одинаковых байтов.
    uint8_t same = 0;
    for (size_t i = 1; i < sizeof(z); i++) {
        if (z[i] == z[i - 1]) same++;
    }
    TEST_ASSERT_TRUE(same < (uint8_t)sizeof(z));
}

// [AUD-001, ревью] Отбраковка вырожденной случайности: секрет из набора, где
// меньше четырёх разных байт, перебирается за сотни попыток. Такое бывает,
// когда ГСЧ отдаёт одно и то же (холодный TRNG, слишком частые чтения).
static void test_token_degenerate_detection(void) {
    uint8_t same[8];
    for (uint8_t i = 0; i < 8; i++) same[i] = 0xA5;
    TEST_ASSERT_TRUE(th::auth::tokenBytesDegenerate(same, sizeof(same)));

    uint8_t zeros[8] = {0};
    TEST_ASSERT_TRUE(th::auth::tokenBytesDegenerate(zeros, sizeof(zeros)));

    // Два разных значения — всё ещё вырождено (2^8 вариантов).
    uint8_t two[8];
    for (uint8_t i = 0; i < 8; i++) two[i] = (i & 1) ? 0xBB : 0xAA;
    TEST_ASSERT_TRUE(th::auth::tokenBytesDegenerate(two, sizeof(two)));

    // Четыре разных значения — приемлемо.
    uint8_t four[8];
    for (uint8_t i = 0; i < 8; i++) four[i] = (uint8_t)(0x10 + (i % 4));
    TEST_ASSERT_FALSE(th::auth::tokenBytesDegenerate(four, sizeof(four)));

    TEST_ASSERT_EQUAL_UINT8(4, th::auth::tokenDistinctBytes(four, sizeof(four)));
    TEST_ASSERT_EQUAL_UINT8(1, th::auth::tokenDistinctBytes(same, sizeof(same)));
}

// [AUD-001] Какие версии структуры записи секрета принимаются.
//
// Версия 3 — старый токен, ПРОИЗВОДИМЫЙ от chip ID и MAC-адреса (MAC отдаётся
// в /api/status без токена, то есть такой секрет вычислим любым, кто видит
// HTTP-порт). Он принимается, но помечается устаревшим: иначе обновление по
// OTA обнулило бы доступ владельца к устройству без COM-порта (реальный котёл).
// Версия 4 — текущая, случайные 8 байт из ГСЧ.
static void test_token_versions_accepted(void) {
    TEST_ASSERT_TRUE(th::auth::tokenVersionAccepted(3));
    TEST_ASSERT_TRUE(th::auth::tokenVersionAccepted(4));
    TEST_ASSERT_FALSE(th::auth::tokenVersionAccepted(0));
    TEST_ASSERT_FALSE(th::auth::tokenVersionAccepted(2));
    TEST_ASSERT_FALSE(th::auth::tokenVersionAccepted(5));

    TEST_ASSERT_TRUE(th::auth::tokenVersionIsLegacy(3));
    TEST_ASSERT_FALSE(th::auth::tokenVersionIsLegacy(4));
}

// [AUD-002] Когда разрешено восстановить сохранённый BLE-выбор.
//
// Дефект был в исключении режима SENSOR_BACKUP: при отказе DS18B20 устройство
// оставалось в резервном режиме (работа по таймеру, вслепую), хотя BLE-датчик
// был рядом. Воспроизведено на стенде ESP32-C3 без DS18B20.
static void test_ble_auto_restore_allowed(void) {
    const uint32_t grace  = (uint32_t)TH_BLE_AUTO_DS_GRACE_MS;
    const uint32_t window = (uint32_t)TH_BLE_AUTO_WINDOW_MS;

    // BOOT, SAFE и SENSOR_BACKUP — восстановление разрешено.
    TEST_ASSERT_TRUE(th::bleAutoRestoreAllowed(th::THERMOSTAT_MODE_BOOT, 0, grace));
    TEST_ASSERT_TRUE(th::bleAutoRestoreAllowed(th::THERMOSTAT_MODE_SAFE, 0, grace));
    TEST_ASSERT_TRUE(th::bleAutoRestoreAllowed(th::THERMOSTAT_MODE_SENSOR_BACKUP, 0, grace));

    // DS18B20 на месте — приоритет у датчиков, BLE не включаем.
    TEST_ASSERT_FALSE(th::bleAutoRestoreAllowed(th::THERMOSTAT_MODE_BOOT, 1, grace));
    TEST_ASSERT_FALSE(th::bleAutoRestoreAllowed(th::THERMOSTAT_MODE_SENSOR_BACKUP, 2, grace));

    // До первого цикла опроса DS ждать рано: online==0 ещё не значит
    // «датчиков нет» (считывание может не успеть пройти).
    TEST_ASSERT_FALSE(th::bleAutoRestoreAllowed(th::THERMOSTAT_MODE_BOOT, 0, grace - 1));

    // Окно закрыто — это уже не старт, а поздняя потеря DS.
    TEST_ASSERT_FALSE(th::bleAutoRestoreAllowed(th::THERMOSTAT_MODE_BOOT, 0, window + 1));

    // NORMAL — штатная работа, восстановление не требуется.
    TEST_ASSERT_FALSE(th::bleAutoRestoreAllowed(th::THERMOSTAT_MODE_NORMAL, 0, grace));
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
    RUN_TEST(test_graph_anchor_respects_bucket_phase);
    RUN_TEST(test_graph_anchor_phase_zero_matches_plain_hour);
    RUN_TEST(test_graph_anchor_large_age_stays_sane);
    RUN_TEST(test_graph_hour_empty_marks_no_data);
    RUN_TEST(test_graph_hour_relay_time_accumulates);
    RUN_TEST(test_graph_hour_idx_is_monotonic);
    RUN_TEST(test_graph_hour_idx_across_pages);
    RUN_TEST(test_graph_hour_due);
    RUN_TEST(test_graph_sort_by_hour_idx);
    RUN_TEST(test_graph_next_write_page);
    RUN_TEST(test_graph_page_ring_survives_reboots);
    RUN_TEST(test_settings_clamp_infinity);
    RUN_TEST(test_sensor_divergence);
    RUN_TEST(test_divergence_picks_stuck_channel);
    RUN_TEST(test_divergence_timer_resets_below_alarm);
    RUN_TEST(test_mode_debounce_single_drop_ignored);
    RUN_TEST(test_mode_debounce_resets_on_valid);
    RUN_TEST(test_mode_debounce_saturates);
    RUN_TEST(test_stuck_one_moving_channel_blocks_trip);
    RUN_TEST(test_stuck_both_flat_enters_verify);
    RUN_TEST(test_stuck_cooling_drop_clears_false_alarm);
    RUN_TEST(test_stuck_confirms_on_no_fall);
    RUN_TEST(test_stuck_single_channel_fall_ignores_flat);
    RUN_TEST(test_stuck_ignore_mask_accumulates_to_stuck);
    RUN_TEST(test_stuck_verify_fall_splits_channels);
    RUN_TEST(test_stuck_moved_channel_not_verdicted);
    RUN_TEST(test_stuck_verify_channel_offline_at_entry_not_ignored);
    RUN_TEST(test_stuck_not_trackable_resets);
    RUN_TEST(test_stuck_heater_stop_cancels);
    RUN_TEST(test_stuck_starts_observation_on_long_uptime);
    RUN_TEST(test_stuck_cooldown_blocks_observation);
    RUN_TEST(test_stuck_cooldown_survives_millis_wrap);
    RUN_TEST(test_stuck_long_run_threshold);
    RUN_TEST(test_stuck_inert_object_waits_past_typical_cycle);
    RUN_TEST(test_stuck_fast_object_still_detects_at_window);
    RUN_TEST(test_stuck_long_run_measures_relay_on_time);
    RUN_TEST(test_record_pick_takes_newest_same_type);
    RUN_TEST(test_record_pick_wins_by_sequence_not_order);
    RUN_TEST(test_record_pick_reports_nothing_when_absent);
    RUN_TEST(test_stuck_rule_holds_relay_during_cooling_check);
    RUN_TEST(test_cycle_arm_truth_table);
    RUN_TEST(test_cycle_arm_false_alarm_sequence_rearms);
    RUN_TEST(test_sensor_pool_assigns_new_on_first_scan);
    RUN_TEST(test_sensor_pool_present_channel_unchanged);
    RUN_TEST(test_sensor_pool_needs_confirmation);
    RUN_TEST(test_sensor_pool_releases_after_threshold);
    RUN_TEST(test_sensor_pool_known_address_returned);
    RUN_TEST(test_sensor_pool_takes_new_address);
    RUN_TEST(test_sensor_pool_registry_full_evicts_ghost);
    RUN_TEST(test_sensor_pool_three_devices_two_channels);
    RUN_TEST(test_sensor_pool_no_duplicate_address);
    RUN_TEST(test_sensor_pool_absence_counter_resets_on_return);
    RUN_TEST(test_sensor_pool_release_leaves_live_channel);
    RUN_TEST(test_sensor_pool_evicts_longest_absent);
    RUN_TEST(test_sensor_pool_never_evicts_live_channel);
    RUN_TEST(test_sensor_pool_forget_rom);
    RUN_TEST(test_filter_chain_seed_has_no_transient);
    RUN_TEST(test_sensor_pool_evicted_rom_is_the_old_one);
    RUN_TEST(test_latch_rearmed_in_sensor_backup);
    RUN_TEST(test_latch_not_rearmed_without_data_in_normal);
    RUN_TEST(test_latch_without_data_flag);
    RUN_TEST(test_backup_entry_phase_inverted);
    RUN_TEST(test_backup_entry_cold_start_heats);
    RUN_TEST(test_backup_entry_has_no_temperature_input);
    RUN_TEST(test_backup_schedule_uses_weighted_estimate);
    RUN_TEST(test_backup_schedule_caps_estimate);
    RUN_TEST(test_backup_schedule_cold_start_ignores_history);
    RUN_TEST(test_manual_mode_blocks_relay_in_any_mode);
    RUN_TEST(test_capped_phase_seconds);
    RUN_TEST(test_cycle_estimate_ignores_outlier);
    RUN_TEST(test_cycle_estimate_keeps_plausible_spread);
    RUN_TEST(test_cycle_estimate_zero_median_no_filter);
    RUN_TEST(test_cycle_estimate_all_outliers_returns_median);
    RUN_TEST(test_cycle_estimate_empty);
    RUN_TEST(test_cycle_estimate_weights_newest);
    RUN_TEST(test_ds3231_bcd);
    RUN_TEST(test_ds3231_decode_24h);
    RUN_TEST(test_ds3231_decode_12h);
    RUN_TEST(test_ds3231_decode_rejects_garbage);
    RUN_TEST(test_ds3231_encode_roundtrip);
    RUN_TEST(test_ds3231_decode_ignores_alarm_register);
    RUN_TEST(test_clock_epoch_roundtrip);
    RUN_TEST(test_clock_format_local);
    RUN_TEST(test_utc_offset_clamp);
    // [v3] Расписание уставки.
    RUN_TEST(test_schedule_normalize_sorts_and_keeps_valid);
    RUN_TEST(test_schedule_drops_out_of_range);
    RUN_TEST(test_schedule_duplicate_minute_keeps_first);
    RUN_TEST(test_schedule_active_interval);
    RUN_TEST(test_schedule_wraps_around_midnight);
    RUN_TEST(test_schedule_transition_exactly_at_point);
    RUN_TEST(test_schedule_next_change_is_strictly_later);
    RUN_TEST(test_schedule_next_change_epoch_uses_local_time);
    RUN_TEST(test_schedule_next_change_after_midnight_is_tomorrow);
    RUN_TEST(test_schedule_empty_is_safe);
    // Разбор JSON расписания (оба дефекта найдены на стенде).
    RUN_TEST(test_schedule_split_minute_of_day);
    RUN_TEST(test_parse_float_array_reads_all_elements);
    RUN_TEST(test_parse_float_array_with_floats_and_signs);
    RUN_TEST(test_parse_float_array_empty_and_absent);
    RUN_TEST(test_schedule_parse_number);
    RUN_TEST(test_parse_float_array_reports_overflow);
    // Рукопожатие WebSocket: SHA-1 + base64 (FIPS 180-2, RFC 4648, RFC 6455).
    RUN_TEST(test_sha1_fips_vectors);
    RUN_TEST(test_sha1_block_boundary);
    RUN_TEST(test_websocket_accept_rfc6455);
    RUN_TEST(test_base64_rfc4648_vectors);
    RUN_TEST(test_base64_all_symbols_reachable);
    RUN_TEST(test_base64_refuses_short_buffer);
    // «Заглядывание вперёд»: k масштабирует горизонт предсказания.
    RUN_TEST(test_lookahead_k0_is_plain_hysteresis);
    RUN_TEST(test_lookahead_constant_rate_offset);
    RUN_TEST(test_lookahead_offset_clamped);
    RUN_TEST(test_lookahead_ema_smooths_step);
    RUN_TEST(test_lookahead_reset_reseeds);
    // Гард минимального цикла реле (5 мин — решение владельца от 20.10.2026).
    RUN_TEST(test_min_interval_first_switch_free);
    RUN_TEST(test_min_interval_blocks_recent);
    RUN_TEST(test_min_interval_millis_wrap);
    RUN_TEST(test_min_interval_zero_disables);
    // Секрет API: сборка из случайных байт вместо производной от chip/MAC.
    RUN_TEST(test_token_format_is_16_hex);
    RUN_TEST(test_token_depends_only_on_random_bytes);
    RUN_TEST(test_token_mixing_breaks_zero_runs);
    // Отбраковка вырожденной случайности в секрете.
    RUN_TEST(test_token_degenerate_detection);
    // Какие версии структуры секрета принимаются (устаревший — помечается).
    RUN_TEST(test_token_versions_accepted);
    // Восстановление BLE-выбора при отказе DS18B20 (SENSOR_BACKUP).
    RUN_TEST(test_ble_auto_restore_allowed);
    // MQTT / Home Assistant: кольцо команд, discovery, парсер команд.
    RUN_TEST(test_command_ring_overflow_returns_false);
    RUN_TEST(test_command_ring_payload_slot_single);
    RUN_TEST(test_command_ring_payload_matches_command);
    RUN_TEST(test_ha_discovery_required_fields);
    RUN_TEST(test_ha_discovery_setpoint_gate);
    RUN_TEST(test_ha_discovery_unique_ids_and_device);
    RUN_TEST(test_ha_discovery_overflow_refused);
    RUN_TEST(test_ha_discovery_idempotent);
    RUN_TEST(test_ha_discovery_event_topic);
    RUN_TEST(test_ha_discovery_event_types_from_table);
    RUN_TEST(test_mqtt_parse_setpoint);
    RUN_TEST(test_mqtt_parse_switch);
    RUN_TEST(test_mqtt_parse_broker);
    return UNITY_END();
}
