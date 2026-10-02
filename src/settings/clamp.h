#ifndef TH_SETTINGS_CLAMP_H
#define TH_SETTINGS_CLAMP_H

/**
 * clamp.h — ЧИСТЫЕ правила приведения настроек к допустимым границам.
 *
 * Зачем отдельный файл без Arduino.h: эти три функции — ровно то место,
 * где настройка, пришедшая из интерфейса или интеграции, решает, что будет
 * реально применено. Их правила проверяются нативным тестом
 * (test/test_algorithm_equivalence), тогда как сам SettingsStore живёт в
 * Arduino-коде и нативно не собирается.
 *
 * Тот же приём, что в graph_agg.h: тест проверяет НАСТОЯЩИЙ код прошивки,
 * а не его копию. Копия правил в тесте прошла бы, даже когда реальный код
 * сломан — именно так и вышло с hourIdx (см. graph_agg.h).
 *
 * [A-L9] Различение NaN и бесконечности.
 *
 * Обе величины «не конечны», и раньше обе отбрасывались одинаково — на
 * ЗАВОДСКОЕ значение. Для setpoint это тихая подмена ввода: клиент шлёт
 * 1e40 (или "inf"), а устройство отвечает 25.00 вместо верхней границы
 * 30.00. Значение выглядит правдоподобно, поэтому ошибку не видно ни в
 * интерфейсе, ни в журнале.
 *
 * Смысл границы в том, что «температура выше 30 градусов невозможна», то
 * есть для +INF правильный ответ именно 30.00. Для NaN правильного ответа
 * нет — это не «слишком много», а «не число», и заменять его границей
 * нельзя: пришёл бы выдуманный устав, который пользователь не вводил.
 */

#include <stdint.h>
#include <float.h>

#include "config.h"

namespace th {
namespace sclamp {

/** Конечное ли значение. NaN и ±INF — нет. */
inline bool finite(float v) {
    // [BUG-021] Границей была константа 3.0e38f, но FLT_MAX ≈ 3.4028e38f,
    // то есть значения из (3.0e38, 3.4028e38] ошибочно считались
    // не-конечными. См. flt::isFiniteValue() в filters.h.
    return (v == v) && (v <= FLT_MAX) && (v >= -FLT_MAX);
}

inline float setpoint(float v) {
    if (v != v)         return TH_DEFAULT_SETPOINT;   // NaN
    if (v >  FLT_MAX)   return TH_SETPOINT_MAX;        // +INF
    if (v < -FLT_MAX)   return TH_SETPOINT_MIN;        // -INF
    if (v < TH_SETPOINT_MIN) return TH_SETPOINT_MIN;
    if (v > TH_SETPOINT_MAX) return TH_SETPOINT_MAX;
    return v;
}

inline float hysteresis(float v) {
    if (v != v)         return TH_DEFAULT_HYSTERESIS; // NaN
    if (v >  FLT_MAX)   return TH_HYSTERESIS_MAX;      // +INF
    if (v < -FLT_MAX)   return TH_HYSTERESIS_MIN;      // -INF
    if (v < TH_HYSTERESIS_MIN) return TH_HYSTERESIS_MIN;
    if (v > TH_HYSTERESIS_MAX) return TH_HYSTERESIS_MAX;
    return v;
}

inline float k(float v) {
    if (v != v)         return TH_DEFAULT_K;           // NaN
    if (v >  FLT_MAX)   return TH_K_MAX;               // +INF
    if (v < -FLT_MAX)   return TH_K_MIN;               // -INF
    if (v < TH_K_MIN) return TH_K_MIN;
    if (v > TH_K_MAX) return TH_K_MAX;
    return v;
}

/**
 * Смещение часов относительно UTC, минуты.
 *
 * Целочисленная величина, поэтому правило другое, чем у float: «не число»
 * здесь невозможно, а вот значение вне диапазона реальных часовых поясов
 * (UTC-12 … UTC+14) приходит от нерасторопного клиента. Приводится к
 * границе, а не отбрасывается: иначе смещение «UTC+30» молча превратилось бы
 * в 0, то есть в Гринвич, и часы показывали бы время на три часа раньше
 * без единого признака в журнале.
 *
 * Возвращается int32_t, а не int16_t, чтобы приведение выполнялось в одном
 * месте: хранимое значение — уже int16_t.
 */
inline int32_t utcOffsetMin(int32_t v) {
    if (v < TH_UTC_OFFSET_MIN) return TH_UTC_OFFSET_MIN;
    if (v > TH_UTC_OFFSET_MAX) return TH_UTC_OFFSET_MAX;
    return v;
}

} // namespace sclamp
} // namespace th

#endif // TH_SETTINGS_CLAMP_H
