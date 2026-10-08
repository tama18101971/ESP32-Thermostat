/**
 * lookahead.h — «заглядывание вперёд» и гард минимального цикла реле.
 *
 * ===========================================================================
 *  ЗАЧЕМ
 * ===========================================================================
 * Оригинал (GyverRelay): signal = input + rate * k, где rate в °C/с и
 * k ∈ [0, 1]. Это «взгляд» на ОДНУ СЕКУНДУ вперёд. Дом — инерционный объект:
 * температура меняется на 0.0003..0.001 °C/с, и вклад rate*k ≈ 0.001 °C
 * против окна гистерезиса 0.5 °C — K практически не влиял на решение
 * регулятора. Требование владельца: K (по-прежнему 0..1) должен ОЩУТИМО
 * улучшать стабилизацию, но минимальные циклы реле — не короче 20 минут.
 *
 * РЕШЕНИЕ (разрешено отойти от дословного алгоритма, идея сохранена):
 *   * k масштабирует ГОРИЗОНТ: signal = input + rate * (k * horizonS).
 *     При k = 1 регулятор смотрит на 15 минут вперёд (0.15..0.5 °C на
 *     реальных скоростях — заметно против окна 0.5 °C); при k = 0 сдвига
 *     нет вовсе, поведение = чистый гистерезис оригинала.
 *   * rate сглаживается EMA (постоянная tauS) и сдвиг ограничивается
 *     maxOffsetC, потому что производная за тик 10 с при умножении на 900
 *     усиливает шум датчика.
 *   * сам GyverRelayPort НЕ ИЗМЕНЁН: предсказание считается здесь и подаётся
 *     в порт как input с regulator_.k = 0. Побитовые тесты эквивалентности
 *     порта оригиналу остаются валидными.
 *
 * ===========================================================================
 *  ГАРД МИНИМАЛЬНОГО ЦИКЛА
 * ===========================================================================
 * regSwitchAllowed() — чистое правило для handleRegulatorTick(): регулятор
 * не переключает реле чаще, чем раз в minS секунд. Первое переключение после
 * загрузки свободно (фаза «до первой команды» не считается циклом). Аварийные
 * пути (stuck, SAFE, watchdog, OTA, ручной режим) и SENSOR_BACKUP вызывают
 * setRelay() напрямую и гард не проходят: они всегда должны суметь погасить
 * реле. Арифметика (uint32_t)(now − last) устойчива к wrap millis().
 *
 * Чистый заголовок без Arduino-зависимостей: покрывается нативными тестами
 * (test_algorithm_equivalence) ровно как stuck.h / mode_rule.h.
 */

#ifndef TH_LOOKAHEAD_H
#define TH_LOOKAHEAD_H

#include <stdint.h>

namespace th {
namespace la {

/** Состояние предсказания (EMA производной + память прошлого ввода). */
struct State {
    float    rateEma  = 0.0f;   // сглаженная производная, °C/с
    float    prevInput = 0.0f;  // вход на прошлом тике, °C
    uint32_t prevMs   = 0;      // момент прошлого тика, мс
    bool     primed   = false;  // первый тик после reset() — rate не определён
};

/**
 * Сбросить память производной. Вызывается при возврате в NORMAL (вместе с
 * regulator_.syncInput) — prevInput мог устареть за время без датчиков, и
 * ложный rate дал бы неверный сдвиг. Первый тик после сброса сдвига не делает.
 */
inline void reset(State& st, float input, uint32_t nowMs) {
    st.prevInput = input;
    st.prevMs    = nowMs;
    st.rateEma   = 0.0f;
    st.primed    = true;
}

/**
 * Предсказанное значение для подачи в регулятор.
 *
 * @param input        текущее измерение (отфильтрованное), °C
 * @param k            коэффициент 0..1 (горизонт = k * horizonS секунд)
 * @param st           состояние EMA (обновляется)
 * @param nowMs        текущее время, мс
 * @param horizonS     горизонт предсказания при k=1, с
 * @param tauS         постоянная EMA производной, с; 0 — без сглаживания
 * @param maxOffsetC   предел |result − input|, °C; 0 — без ограничения
 * @return input + rate * k * horizonS, ограниченный ±maxOffsetC
 *
 * Специальные случаи (по образцу compute(dt = 0) оригинала):
 *   * первый тик после reset() — памяти нет, сдвига нет, только запоминаем;
 *   * dt <= 0 — время не шло, rate не считаем, вход возвращаем как есть;
 *   * k == 0 — сдвига нет (чистый гистерезис), но состояние тика обновляем.
 */
inline float predict(float input, float k, State& st, uint32_t nowMs,
                     uint32_t horizonS, uint32_t tauS, float maxOffsetC) {
    if (!st.primed) {
        reset(st, input, nowMs);
        return input;
    }

    const uint32_t dtMs = nowMs - st.prevMs;   // wrap-устойчиво
    if (dtMs == 0) {
        return input;                          // тик не прошёл — ничего не считаем
    }

    const float dt = (float)dtMs * 0.001f;     // секунды
    const float rateRaw = (input - st.prevInput) / dt;   // °C/с

    // EMA: alpha = dt / (tau + dt). При tau = 0 alpha = 1, то есть raw rate.
    float alpha = 1.0f;
    if (tauS > 0) {
        alpha = dt / ((float)tauS + dt);
    }
    st.rateEma += alpha * (rateRaw - st.rateEma);

    st.prevInput = input;
    st.prevMs    = nowMs;

    if (k <= 0.0f || horizonS == 0) return input;

    float offset = st.rateEma * k * (float)horizonS;
    if (maxOffsetC > 0.0f) {
        if (offset >  maxOffsetC) offset =  maxOffsetC;
        if (offset < -maxOffsetC) offset = -maxOffsetC;
    }
    return input + offset;
}

/**
 * Разрешено ли регулятору переключить реле сейчас.
 *
 * @param everSwitched  было ли уже хотя бы одно переключение регулятора
 * @param nowMs         текущее время, мс
 * @param lastSwitchMs  момент последнего переключения регулятора
 * @param minS          минимальный интервал, с; 0 — гард выключен
 */
inline bool regSwitchAllowed(bool everSwitched, uint32_t nowMs,
                             uint32_t lastSwitchMs, uint32_t minS) {
    if (minS == 0) return true;                // гард выключен
    if (!everSwitched) return true;            // первое переключение свободно
    return (uint32_t)(nowMs - lastSwitchMs) >= minS * 1000UL;
}

} // namespace la
} // namespace th

#endif // TH_LOOKAHEAD_H
