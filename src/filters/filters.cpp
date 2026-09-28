/**
 * filters.cpp — диагностика конвейера фильтрации.
 *
 * Сами фильтры (Median3, Kalman, FilterChain) целиком объявлены в
 * filters.h как header-only: классы шаблонные/инлайновые, а нативные
 * тесты эквивалентности (test/test_algorithm_equivalence) включают
 * только заголовок и не зависят от сборки этого файла.
 *
 * Здесь же находится описание состояния фильтров для диагностического
 * вывода в Serial при старте.
 */
#include "filters.h"
#include <stdio.h>

namespace th {

void fltDescribe(const FilterChain& chain, char* out, size_t outLen) {
    if (!out || outLen == 0) return;

    // Параметры Kalman фиксированы конфигурацией; выводим их, чтобы в
    // журнале было видно, какая именно конфигурация фильтра активна.
    snprintf(out, outLen,
             "Median3(%u) -> Kalman(mea_e=%.2f est_e=%.2f q=%.2f)",
             (unsigned)TH_MEDIAN_WINDOW,
             (double)TH_KALMAN_MEASURE_ERROR,
             (double)TH_KALMAN_ESTIMATE_ERROR,
             (double)TH_KALMAN_Q);
    (void)chain;
}

} // namespace th
