/**
 * temperature/source_transfer.h — переход входа регулятора между источниками.
 *
 * ЧИСТЫЙ заголовок: проверяется нативным тестом (test/test_temp_source).
 *
 * Зачем: разница датчиков (например 1.5 °C) при гистерезисе 0.5 °C мгновенно
 * переключила бы реле. Поэтому вход регулятора движется к цели не быстрее
 * TH_SOURCE_SLEW_C_PER_S, а пока идёт переход, lookahead заморожен (иначе
 * линейная производная × горизонт 900 с упрётся в TH_K_MAX_OFFSET_C и сместит
 * регулятор).
 *
 * Правила (план §6.2):
 *   * без смены источника выход = вход точно;
 *   * смена при валидном предыдущем значении — ограничение скорости;
 *   * смена NONE -> X или потеря значения — прямая установка;
 *   * смена во время перехода продолжается от текущего выхода.
 */
#ifndef TH_SOURCE_TRANSFER_H
#define TH_SOURCE_TRANSFER_H

#include <stdint.h>
#include <math.h>
#include "config.h"
#include "temperature/temp_source.h"

namespace th {
namespace xfer {

struct State {
    src::Kind from = src::Kind::kNone;
    bool      hasOutput = false;
    float     output = 0.0f;
    bool      active = false;   ///< идёт переход (lookahead заморожен)
};

struct Output {
    float value = 0.0f;
    bool  valid = false;   ///< есть ли значение для регулятора
    bool  freeze = false;  ///< заморозить lookahead
    bool  changed = false; ///< источник сменился на этом шаге
};

/**
 * Шаг перехода.
 *
 * @param st          состояние (обновляется)
 * @param newSource   активный источник селектора
 * @param valid       есть ли валидное значение у нового источника
 * @param target      значение нового источника, °C
 * @param dtMs        время с прошлого шага, мс
 */
inline Output step(State& st, src::Kind newSource, bool valid, float target,
                   uint32_t dtMs) {
    Output out;
    const bool sourceChanged = (newSource != st.from);

    if (!valid || newSource == src::Kind::kNone) {
        // Значения нет: регулятор не должен получить устаревшее число.
        st.from = newSource;
        st.hasOutput = false;
        st.active = false;
        st.output = target;
        out.value = target;
        out.valid = false;
        out.freeze = false;
        out.changed = sourceChanged;
        return out;
    }

    // Без смены источника и без перехода выход равен входу точно.
    if (!sourceChanged && !st.active) {
        st.hasOutput = true;
        st.output = target;
        out.value = target;
        out.valid = true;
        out.freeze = false;
        out.changed = false;
        return out;
    }

    // NONE -> X (или первое значение вообще): предыдущее значение устарело,
    // поэтому прямая установка без ограничения скорости.
    if (!st.hasOutput || st.from == src::Kind::kNone) {
        st.from = newSource;
        st.hasOutput = true;
        st.output = target;
        st.active = false;
        out.value = target;
        out.valid = true;
        out.freeze = false;
        out.changed = sourceChanged;
        return out;
    }

    // Смена источника при валидном предыдущем значении (в том числе посреди
    // перехода): движемся от ТЕКУЩЕГО выхода к новой цели.
    st.from = newSource;
    st.active = true;
    st.hasOutput = true;

    const float dtS = (float)dtMs * 0.001f;
    const float maxStep = (float)TH_SOURCE_SLEW_C_PER_S * dtS;
    float delta = target - st.output;
    if (delta > maxStep)  delta = maxStep;
    if (delta < -maxStep) delta = -maxStep;
    st.output += delta;

    if (fabsf(target - st.output) < TH_SOURCE_SETTLE_C) {
        st.output = target;
        st.active = false;
    }

    out.value = st.output;
    out.valid = true;
    out.freeze = st.active;
    out.changed = sourceChanged;
    return out;
}

} // namespace xfer
} // namespace th

#endif // TH_SOURCE_TRANSFER_H
