#ifndef TH_THERMOSTAT_CYCLE_ARM_H
#define TH_THERMOSTAT_CYCLE_ARM_H

/**
 * cycle_arm.h — ЧИСТОЕ правило взвода записи истории циклов [AUD-02 14.10].
 *
 * Зачем отдельный файл: то же, что в stuck.h, mode_rule.h, clamp.h. Флаг
 * cycleTrackingArmed_ решает, попадёт ли завершение цикла в историю, на
 * которой кормится SENSOR_BACKUP, а живёт он в
 * Thermostat::checkStuckSensor() — Arduino-коде, который нативно не
 * собирается. Нативный тест проверяет НАСТОЯЩИЙ код прошивки, а не копию.
 *
 * ---------------------------------------------------------------------------
 * Дефект (предрелизный аудит 14.10.2026, AUD-02 плана)
 * ---------------------------------------------------------------------------
 * Флаг снимается на КАЖДОМ тике PHASE_VERIFY_COOL (ACT_FORCE_COOLING), но
 * взводится только в enterMode() при СМЕНЕ режима. Ложная тревога
 * stuck-детектора оставляет режим NORMAL, enterMode() выходит по
 * `mode_ == mode` (thermostat.cpp:721), и флаг остаётся снятым навсегда:
 * setRelay() (thermostat.cpp:624) молча не пишет все последующие циклы →
 * история циклов, на которой работает SENSOR_BACKUP, постепенно пустеет.
 *
 * ---------------------------------------------------------------------------
 * Контракт
 * ---------------------------------------------------------------------------
 * - forceCooling (текущий тик вернул ACT_FORCE_COOLING) → всегда false:
 *   оборванный принудительным выключением нагрев не должен попасть в
 *   историю как завершённый цикл.
 * - trackable (mode == NORMAL && достоверное измерение) → true: в NORMAL по
 *   живым данным запись циклов ВСЕГДА взведена, какой бы ни была её
 *   история до этого тика.
 * - иначе → без изменений: вне NORMAL флагом владеет enterMode()
 *   (SAFE снимает, NORMAL/BACKUP взводят при входе), правило с ним не
 *   спорит.
 *
 * Правило вызывается из двух веток switch в checkStuckSensor():
 * ACT_NONE (обычный тик) и ACT_FORCE_COOLING. Ветка ACT_STUCK правило не
 * зовёт: там режим уходит в SAFE, и флаг снимает enterMode().
 */

namespace th {
namespace car {

/**
 * Следующее состояние взвода записи истории циклов.
 *
 * @param current     текущее состояние cycleTrackingArmed_
 * @param trackable   mode == NORMAL && достоверное измерение на этом тике
 * @param forceCooling тик находится в проверке охлаждением (ACT_FORCE_COOLING)
 * @return новое состояние cycleTrackingArmed_
 */
inline bool nextArmed(bool current, bool trackable, bool forceCooling) {
    if (forceCooling) return false;
    if (trackable)    return true;
    return current;
}

} // namespace car
} // namespace th

#endif // TH_THERMOSTAT_CYCLE_ARM_H
