#ifndef TH_HISTORY_CYCLE_ESTIMATE_H
#define TH_HISTORY_CYCLE_ESTIMATE_H

/**
 * cycle_estimate.h — ЧИСТАЯ оценка длительности фазы по истории циклов.
 *
 * Зачем отдельный файл: те же причины, что у clamp.h, graph_agg.h,
 * mode_debounce.h, stuck.h, divergence.h и mode_rule.h. Арифметика оценки
 * решает, на сколько секунд автомат включит реле вслепую, когда датчики
 * отвалятся, — и живёт она была внутри CycleHistory::estimate() в
 * Arduino-коде, который нативно не собирается. Теперь она здесь и
 * проверяется тестом.
 *
 * ===========================================================================
 * [AUD-07] Защита от выброса, который раздувает оценку
 * ===========================================================================
 *
 * isPlausible() пропускает цикл длиной до TH_MAX_CYCLE_SECONDS (7 суток),
 * и это правильно: граница общая с пользовательской, молча выбрасывать его
 * циклы нельзя. Но в оценку такой цикл попадал целиком.
 *
 * Пример из разбора дефекта: в истории лежат 3600, 3600, 3600, 3600 и
 * 604800 (реле залипло на сутки, либо смена уставки на ходу при выключенных
 * датчиках). Взвешенное среднее с самым новым циклом даёт 100800 с. Потолок
 * [BUG-008] срезает это до потолка фазы — то есть автоматика несколько часов
 * подряд
 * держит реле включённым без единого измерения, а в интерфейсе это
 * выглядит как «резервный режим сломался». Пользователь при этом видит
 * четыре нормальных цикла и никаких признаков поломки.
 *
 * При этом реальный длинный нагрев (например, 11 часов) — не мусор, а
 * свежий признак большой теплопотери: выбрасывать его целиком нельзя, иначе
 * оценка перестаёт реагировать на текущие условия. Поэтому выброс не
 * отбрасывается, а ОГРАНИЧИВАЕТСЯ сверху:
 *
 *     v' = min(v, TH_ESTIMATE_MEDIAN_FACTOR * медиана, потолок фазы)
 *
 * Медиана — единственная точка, которую невозможно сдвинуть одним выбросом.
 * Ограничение сохраняет вклад длинного цикла (с максимальным весом), но не
 * даёт одному залипшему циклу раздуть расписание до потолка. Потолок фазы
 * (потолок фазы: 3 ч нагрева / 4 ч охлаждения) применяется к каждому
 * наблюдению до усреднения: резерв всё равно не умеет держать фазу дольше.
 *
 * Вес берётся по ПОЗИЦИИ в массиве, а не по времени записи: тогда
 * вытеснение старых циклов не меняет статистику задним числом, и
 * результат не зависит от того, когда именно цикл был записан.
 *
 * Сам длинный цикл остаётся в истории, в интерфейсе и в счётчиках.
 * Ограничивается только его вклад в среднее: пользователь должен видеть свой
 * цикл длиной в сутки, а не молчащую подмену.
 *
 * Переполнение: произведения arr[i] * weight и суммы считаются в uint64_t.
 * При TH_MAX_CYCLE_SECONDS = 604800 и весе до 5 пять циклов дают
 * 15 120 000 — в uint32_t помещается, но запас не нужен: правило переживёт
 * правку константы, а переполнение здесь означало бы тихо неверную оценку.
 */

#include <stdint.h>
#include "config.h"

namespace th {
namespace cyc {

/** Медиана набора длиной n <= CYCLE_HISTORY_SIZE (сортировка вставками). */
inline uint32_t cycleMedian(const uint32_t* v, uint8_t n) {
    if (n == 0) return 0;
    uint32_t s[CYCLE_HISTORY_SIZE];
    const uint8_t m = (n > CYCLE_HISTORY_SIZE) ? CYCLE_HISTORY_SIZE : n;
    for (uint8_t i = 0; i < m; i++) s[i] = v[i];
    for (uint8_t i = 1; i < m; i++) {
        const uint32_t x = s[i];
        uint8_t j = i;
        while (j > 0 && s[j - 1] > x) { s[j] = s[j - 1]; j--; }
        s[j] = x;
    }
    return s[(m - 1) / 2];
}

/** Превышает ли цикл порог 3x медианы (такой цикл будет ограничен, не отброшен). */
inline bool cycleIsOutlier(uint32_t seconds, uint32_t median) {
    if (median == 0) return false;
    return (uint64_t)seconds > (uint64_t)median * TH_ESTIMATE_MEDIAN_FACTOR;
}

/**
 * Ограничение одного цикла для оценки: min(цикл, 3x медианы, потолок фазы).
 * cap == 0 означает «без потолка». Медиана 0 выключает медианный фильтр.
 */
inline uint32_t cycleClamped(uint32_t seconds, uint32_t median, uint32_t cap) {
    if (median != 0) {
        const uint64_t limit = (uint64_t)median * TH_ESTIMATE_MEDIAN_FACTOR;
        if ((uint64_t)seconds > limit) seconds = (uint32_t)limit;
    }
    if (cap != 0 && seconds > cap) seconds = cap;
    return seconds;
}

/**
 * Взвешенная оценка длительности фазы, сек. 0 = данных нет.
 *
 * @param arr    циклы по возрастанию времени, arr[0] — самый старый
 * @param count  сколько элементов заполнено в arr
 * @param cap    потолок фазы (TH_BACKUP_MAX_HEAT/COOL_SECONDS); 0 = без потолка
 */
inline uint32_t cycleEstimate(const uint32_t* arr, uint8_t count, uint32_t cap) {
    if (count == 0) return 0;
    const uint8_t n = (count > CYCLE_HISTORY_SIZE) ? CYCLE_HISTORY_SIZE : count;

    const uint32_t median = cycleMedian(arr, n);

    uint64_t sum   = 0;
    uint64_t wsum  = 0;
    for (uint8_t i = 0; i < n; i++) {
        const uint32_t v = cycleClamped(arr[i], median, cap);
        // w(i) = (i+1) * NEWEST / n  ->  при n=5: 1,2,3,4,5
        const uint32_t w = (uint32_t)(((uint32_t)(i + 1) * TH_BACKUP_WEIGHT_NEWEST) / n);
        sum  += (uint64_t)v * (uint64_t)w;
        wsum += (uint64_t)w;
    }

    if (wsum == 0) return 0;
    return (uint32_t)((sum + wsum / 2) / wsum);
}

/**
 * Нижняя граница оценки нагрева по уже наблюдённому времени.
 *
 * Используется в двух местах:
 *   - последний завершённый нагрев (lastHeating): длинный реальный цикл не
 *     должен размываться четырьмя старыми короткими;
 *   - незавершённый нагрев при входе в SENSOR_BACKUP: история пишется только
 *     на переходе реле ON->OFF, поэтому идущий нагрев в heating_ отсутствует,
 *     а его отработанное время — нижняя граница реальной длительности.
 *
 * Нагрев безопаснее охлаждения, поэтому оценку можно поднять до наблюдённого
 * времени (но не выше потолка). Короткое наблюдение оценку не опускает.
 */
inline uint32_t withHeatingFloor(uint32_t baseSeconds, uint32_t observedSeconds,
                                 uint32_t cap) {
    if (observedSeconds == 0) return baseSeconds;
    uint32_t floorSeconds = observedSeconds;
    if (cap != 0 && floorSeconds > cap) floorSeconds = cap;
    return (floorSeconds > baseSeconds) ? floorSeconds : baseSeconds;
}

} // namespace cyc
} // namespace th

#endif // TH_HISTORY_CYCLE_ESTIMATE_H
