/**
 * filters.h — Фильтры температуры.
 *
 * ВНИМАНИЕ. Здесь находится ТОЧНАЯ реимплементация классов
 * GMedian3<float> и GKalman из библиотеки GyverFilters
 * (AlexGyver/GyverLib), в том виде, в каком они использовались
 * в оригинальном Arduino-скетче Thermostat v2.b8:
 *
 *     GMedian3<float> medianFilter0;
 *     GMedian3<float> medianFilter1;
 *     GKalman kalmanFilter0(1, 1, 0.5);
 *     GKalman kalmanFilter1(1, 1, 0.5);
 *
 * Зачем реимплементация вместо lib_deps:
 *   1) Оригинальные median3.h / kalman.h — header-only шаблоны; их включение
 *      тянет за собой весь пакет GyverFilters, где эти же имена объявлены
 *      повторно в разных заголовках.
 *   2) Код ниже самодостаточен, не зависит от версии библиотеки и одинаково
 *      компилируется и в прошивке, и в нативных тестах на хосте.
 *
 * Формулы идентичны оригиналу построчно:
 *   Median3::filtered() — выбор среднего из 3 элементов без перестановок.
 *   Kalman::filtered()  — kalman_gain = est_e / (est_e + mea_e)
 *                         estimate    = last + gain * (value - last)
 *                         err_est     = (1 - gain) * err_est
 *                                       + fabs(last - estimate) * q
 *
 * Эквивалентность проверяется нативным тестом test/test_algorithm_equivalence,
 * который сравнивает этот код с оригинальными исходниками GyverFilters
 * (побитово) на длинных псевдослучайных последовательностях.
 *
 * МАТЕМАТИКУ МЕНЯТЬ НЕЛЬЗЯ без изменения теста эквивалентности.
 */
#ifndef TH_FILTERS_H
#define TH_FILTERS_H

#include <stdint.h>
#include <math.h>
// [BUG-021] FLT_MAX объявлен здесь, а не в math.h. Без него проверка
// «конечное ли значение» не компилировалась.
#include <float.h>
#include "config.h"

namespace th {

// ---------------------------------------------------------------------------
//  GMedian3 — быстрый медианный фильтр 3-го порядка.
//  Дословный перенос GyverFilters/src/filters/median3.h
// ---------------------------------------------------------------------------
template <typename TYPE>
class Median3 {
public:
    // Возвращает отфильтрованное значение (среднее из 3 последних).
    TYPE filtered(TYPE value) {
        buffer_[counter_] = value;
        if (++counter_ > 2) counter_ = 0;

        TYPE middle;

        if ((buffer_[0] <= buffer_[1]) && (buffer_[0] <= buffer_[2])) {
            middle = (buffer_[1] <= buffer_[2]) ? buffer_[1] : buffer_[2];
        } else {
            if ((buffer_[1] <= buffer_[0]) && (buffer_[1] <= buffer_[2])) {
                middle = (buffer_[0] <= buffer_[2]) ? buffer_[0] : buffer_[2];
            } else {
                middle = (buffer_[0] <= buffer_[1]) ? buffer_[0] : buffer_[1];
            }
        }
        return middle;
    }

    // Сброс в нулевое состояние (эквивалент пересоздания объекта фильтра).
    void reset() {
        buffer_[0] = 0;
        buffer_[1] = 0;
        buffer_[2] = 0;
        counter_   = 0;
    }

    // Посев первым настоящим замером вместо нуля. Медиана набирает всего три
    // отсчёта, но стартовать от нуля нельзя: см. Kalman::seed().
    void seed(TYPE value) {
        buffer_[0] = value;
        buffer_[1] = value;
        buffer_[2] = value;
        counter_   = 0;
    }

private:
    // Буфер ИНИЦИАЛИЗИРУЕТСЯ нулём. В оригинальном скетче medianFilter0/1 —
    // глобальные объекты, поэтому при старте они тоже обнулены. Явная
    // инициализация делает поведение детерминированным независимо от
    // того, где размещён объект фильтра (стек/куча/статическое ОЗУ).
    //
    // [BUG-028] Размер задан константой TH_MEDIAN_WINDOW, а не литералом 3,
    // чтобы config.h был источником истины. Сама сортировка выборки
    // (строки выше) написана строго под три элемента — это оригинальный
    // алгоритм GyverFilters, менять его нельзя. Поэтому апертура 3
    // фиксируется проверкой ниже: если кто-то изменит константу, сборка
    // упадёт с внятным сообщением, а не молча поедет.
    TYPE     buffer_[TH_MEDIAN_WINDOW] = {};
    uint8_t  counter_ = 0;

    static_assert(TH_MEDIAN_WINDOW == 3,
                  "Median3 implements median-of-3 exactly (GyverFilters "
                  "algorithm). Changing TH_MEDIAN_WINDOW requires rewriting "
                  "filtered() and reset() above, not just this constant.");
};

// ---------------------------------------------------------------------------
//  GKalman — упрощённый одномерный фильтр Калмана.
//  Дословный перенос GyverFilters/src/filters/kalman.h
// ---------------------------------------------------------------------------
class Kalman {
public:
    // mea_e — разброс измерения, est_e — разброс оценки, q — скорость изменения.
    Kalman(float mea_e, float est_e, float q) { setParameters(mea_e, est_e, q); }

    void setParameters(float mea_e, float est_e, float q) {
        err_measure_  = mea_e;
        err_estimate_ = est_e;
        q_            = q;
    }

    // Возвращает отфильтрованное значение.
    float filtered(float value) {
        float kalman_gain;
        float current_estimate;
        kalman_gain      = err_estimate_ / (err_estimate_ + err_measure_);
        current_estimate = last_estimate_ + kalman_gain * (value - last_estimate_);
        err_estimate_    = (1.0 - kalman_gain) * err_estimate_
                           + fabs(last_estimate_ - current_estimate) * q_;
        last_estimate_   = current_estimate;
        return current_estimate;
    }

    void reset() {
        err_measure_  = 0.0f;
        err_estimate_ = 0.0f;
        q_            = 0.0f;
        last_estimate_ = 0.0f;
    }

    /**
     * Посев оценки первым настоящим замером.
     *
     * reset() обнуляет оценку, и после обнуления filtered() первые десятки
     * секунд выдаёт значения, которых физически не было: оценка поднимается от
     * нуля к реальной температуре по кривой Калмана. Для регулятора это
     * опаснее всего на холодной комнате — там оценка сильно НИЖЕ истины, и
     * реле включается на весь разгон, считая, что в комнате +0.
     *
     * Наблюдалось 01.10.2026 на живом устройстве после замены датчика:
     * фильтр разгонялся с нуля, и термостат включил нагрев, посчитав
     * измеренным 17.20 °C при фактических 25 °C в комнате:
     *   !RELAY ON!  Measured: 17.20, Setpoint: 24.50
     *   !RELAY OFF! Measured: 26.03, Setpoint: 24.50
     * Посев первым замером убирает сам переходный процесс, а не маскирует его.
     */
    void seed(float value) {
        last_estimate_ = value;
    }

private:
    float err_measure_   = 0.0f;
    float err_estimate_  = 0.0f;
    float q_             = 0.0f;
    float last_estimate_ = 0.0f;
};

// ---------------------------------------------------------------------------
//  Цепочка фильтров одного канала температуры.
//  Порядок НАВЯЗАН оригиналом:  Median3 -> Kalman.
// ---------------------------------------------------------------------------
class FilterChain {
public:
    FilterChain()
        : median_(),
          kalman_(TH_KALMAN_MEASURE_ERROR, TH_KALMAN_ESTIMATE_ERROR, TH_KALMAN_Q) {}

    // Прогоняет значение через Median3, затем через Kalman.
    // medianOut — выход Median3, kalmanOut — выход Kalman.
    float process(float raw, float* medianOut = nullptr, float* kalmanOut = nullptr) {
        float m = median_.filtered(raw);
        float k = kalman_.filtered(m);
        if (medianOut) *medianOut = m;
        if (kalmanOut) *kalmanOut = k;
        return k;
    }

    void reset() {
        median_.reset();
        kalman_.reset();
        kalman_.setParameters(TH_KALMAN_MEASURE_ERROR, TH_KALMAN_ESTIMATE_ERROR, TH_KALMAN_Q);
    }

    /**
     * Посев цепочки первым настоящим замером — см. Kalman::seed().
     * Вызывается после смены датчика, чтобы регулятор не работал по
     * переходному процессу разгона с нуля.
     */
    void seed(float value) {
        median_.seed(value);
        kalman_.seed(value);
    }

private:
    Median3<float> median_;
    Kalman         kalman_;
};

// ---------------------------------------------------------------------------
//  Вспомогательные функции конвейера
//  Объявлены здесь же (inline), чтобы нативные тесты эквивалентности
//  не зависели от сборки .cpp прошивки.
// ---------------------------------------------------------------------------
namespace flt {

inline bool isFiniteValue(float v) {
    // [BUG-021] Раньше границей была константа 3.0e38f. Но FLT_MAX равен
    // примерно 3.4028e38f, то есть значения из диапазона
    // (3.0e38f, 3.4028e38f] ошибочно считались не-конечными, хотя
    // являются обычными конечными float.
    //
    // Для DS18B20 диапазон ±125 градусов, поэтому на практике это
    // не влияло; ошибка проявилась бы только на испорченных данных.
    return (v == v) && (v <= FLT_MAX) && (v >= -FLT_MAX);
}

inline bool isInSensorRange(float v) {
    return isFiniteValue(v)
        && v >= TH_DS18B20_MIN_VALID
        && v <= TH_DS18B20_MAX_VALID;
}

/** Воспроизведение оригинального кода:
 *
 *     meassured = 0;
 *     if (dallas0) meassured += tempC0;
 *     if (dallas1) meassured += tempC1;
 *     if (dallas0 && dallas1) meassured = meassured / 2;
 *
 *  Обратите внимание: если жив только один датчик, деления на 2 НЕТ —
 *  используется единственное доступное значение без искажения масштаба.
 *
 *  @return true, если хотя бы один датчик дал валидное значение.
 */
inline bool averageSensors(bool ok0, float t0, bool ok1, float t1, float* out) {
    if (!ok0 && !ok1) return false;

    float measured = 0.0f;
    if (ok0) measured += t0;
    if (ok1) measured += t1;
    if (ok0 && ok1) measured = measured / 2.0f;

    if (out) *out = measured;
    return true;
}

} // namespace flt

/** Диагностическое описание состояния фильтров канала (см. filters.cpp). */
void fltDescribe(const FilterChain& chain, char* out, size_t outLen);

} // namespace th

#endif // TH_FILTERS_H
