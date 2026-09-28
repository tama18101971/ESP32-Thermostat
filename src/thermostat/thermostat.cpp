/**
 * thermostat.cpp — Thermostat Core (Level 1).
 *
 * Полностью автономен: не содержит ни одной ссылки на WiFi/HTTP/WebSocket.
 *
 * ХРОНОМЕТР РАБОТЫ (полностью соответствует оригиналу):
 *
 *   каждые 1000 мс  -> sensors().tick(): чтение DS18B20, Median3, Kalman,
 *                      запуск нового преобразования, seconds++
 *   каждые 10000 мс -> regulator.input = meassured; regulator.getResult();
 *                      запись в реле
 *
 * Реле НИКОГДА не переключается чаще одного раза в 10 секунд.
 */
#include "thermostat.h"
#include "temperature/temperature.h"
#include "settings/settings.h"
#include "history/history.h"
#include "safety/safety.h"
#include "../filters/filters.h"
#include "log.h"

namespace th {

Thermostat& thermostat() {
    static Thermostat instance;
    return instance;
}

const char* thermostatModeName(uint8_t mode) {
    switch (mode) {
        case THERMOSTAT_MODE_NORMAL:        return "NORMAL";
        case THERMOSTAT_MODE_SENSOR_BACKUP: return "SENSOR BACKUP";
        case THERMOSTAT_MODE_SAFE:          return "SAFE MODE";
        default:                            return "BOOT";
    }
}

// ===========================================================================
//  Инициализация
// ===========================================================================
bool Thermostat::begin(uint32_t nowMs) {
    bootMs_       = nowMs;
    lastSensorTickMs_ = nowMs;
    lastRelayTickMs_  = nowMs;
    // [SPEC §7] ШАГ 1: реле выключено. Пином управляет safety до вызова
    // begin(), здесь состояние лишь подтверждается.
    relay_ = false;
    digitalWrite(TH_RELAY_PIN, LOW);

    // ШАГ 2: параметры регулятора из NVS.
    regulator_.setpoint   = settings().setpoint();
    regulator_.hysteresis = settings().hysteresis();
    regulator_.k          = settings().k();
    regulator_.input      = 0.0f;
    // prevTime и prevInput остаются равными 0 — как в оригинале, где
    // GyverRelay создаётся глобально с prevTime = 0, prevInput = 0.

    // ШАГ 3: состояние реле и незавершённого цикла из прошлой сессии.
    loadRuntimeState();

    // ШАГ 4: обнаружение датчиков.
    bool anyDevice = sensors().begin(nowMs);
    if (!anyDevice) {
        logError(F("No DS18B20 devices found on the bus"));
    }

    // ШАГ 5: первое преобразование. DS18B20 при включении отдаёт 85 °C,
    // поэтому до окончания первого реального преобразования реле
    // принудительно удерживается выключенным, а температура не
    // передаётся регулятору.
    bootReadyMs_ = nowMs + TH_TICK_SENSOR_MS + TH_DS18B20_CONVERSION_MS;
    mode_ = THERMOSTAT_MODE_BOOT;

    logPrint(tlog::LVL_INFO, "Thermostat core started, boot ready at %u ms", (unsigned)bootReadyMs_);
    return true;
}

void Thermostat::loadRuntimeState() {
    RuntimePayload rp;
    memset(&rp, 0, sizeof(rp));
    rp.structureVersion = 1;

    if (storage().read(REC_RUNTIME, &rp, sizeof(rp))) {
        interrupted_ = rp.cycleSeconds;
        if (rp.relayOn) {
            // [SPEC §4] Незавершённый цикл НЕ учитывается в истории.
            // Только информируем: нагрев был прерван перезагрузкой.
            logPrint(tlog::LVL_WARN,
                     "Previous session ended mid-heating after %u s - cycle NOT counted",
                     (unsigned)interrupted_);
        } else if (rp.cycleSeconds > 0) {
            logPrint(tlog::LVL_INFO,
                     "Previous session ended mid-cooling after %u s - cycle NOT counted",
                     (unsigned)interrupted_);
        }
    }
}

// ===========================================================================
//  Основной цикл
// ===========================================================================
void Thermostat::update(uint32_t nowMs) {
    // --- тик датчиков: 1 с [ORIGINAL timer1000] ---
    if ((uint32_t)(nowMs - lastSensorTickMs_) >= TH_TICK_SENSOR_MS) {
        // Компенсация дрейфа: += вместо "= now", чтобы не накапливать ошибку.
        lastSensorTickMs_ += TH_TICK_SENSOR_MS;
        if ((uint32_t)(nowMs - lastSensorTickMs_) >= TH_TICK_SENSOR_MS) lastSensorTickMs_ = nowMs;

        // [ORIGINAL] seconds++ — счётчик длительности текущего состояния реле.
        if (seconds_ < 0xFFFFFFFFUL) seconds_++;

        handleSensorTick(nowMs);
    }

    // --- тик регулятора: 10 с [ORIGINAL timer10000] ---
    if ((uint32_t)(nowMs - lastRelayTickMs_) >= TH_TICK_RELAY_MS) {
        lastRelayTickMs_ += TH_TICK_RELAY_MS;
        if ((uint32_t)(nowMs - lastRelayTickMs_) >= TH_TICK_RELAY_MS) lastRelayTickMs_ = nowMs;

        handleRegulatorTick(nowMs);
    }
}

// ===========================================================================
//  Тик датчиков
// ===========================================================================
void Thermostat::handleSensorTick(uint32_t nowMs) {
    sensors().tick(nowMs);

    const bool ok0 = sensors().channelOnline(0) && sensors().info(0).lastReadValid;
    const bool ok1 = sensors().channelOnline(1) && sensors().info(1).lastReadValid;
    const float t0 = sensors().workingValue(0);
    const float t1 = sensors().workingValue(1);

    // [ORIGINAL]
    //   meassured = 0;
    //   if (dallas0) meassured += tempC0;
    //   if (dallas1) meassured += tempC1;
    //   if (dallas0 && dallas1) meassured = meassured / 2;
    float measured = 0.0f;
    // Флаг нужны и для агрегата графика: накапливать нужно только реальные
    // измерения, а не последнее удержанное значение при отвале датчика.
    const bool measuredValid = flt::averageSensors(ok0, t0, ok1, t1, &measured);
    if (measuredValid) {
        meassured_ = measured;
    }

    // Отфильтрованное значение для отображения — по тем же правилам.
    float fAvg = 0.0f;
    const bool haveFiltered = flt::averageSensors(ok0, sensors().info(0).filtered,
                                                   ok1, sensors().info(1).filtered, &fAvg);
    if (haveFiltered) {
        filteredAvg_ = fAvg;
    }

    // [SAFETY] Снимаем аварийную блокировку реле только когда достоверная
    // температура действительно есть. Основание для rearm() — не «цикл идёт»,
    // а наличие валидного измерения: иначе блокировка слетела бы при
    // потерянных датчиках, и реле включилось бы без данных.
    if (safety::relayForcedOff() && haveFiltered && flt::isFiniteValue(fAvg)) {
        safety::rearm();
    }

    // --- график: 5 минут, кольцо в ОЗУ (24 ч) ---
    if (graphHistory().isDue(nowMs)) {
        graphHistory().sample(nowMs / 1000UL,
                              meassured_, filteredAvg_, settings().setpoint(),
                              relay_, mode_);
    }

    // --- накопление часового агрегата для истории в Flash [SPEC §13] ---
    // Идёт раз в секунду, а не раз в 5 минут: агрегат должен видеть
    // температуру на всём часе, иначе в минимуме/максимуме остались бы
    // только значения, попавшие в 5-минутную сетку.
    graphHistory().accumulateHour(measuredValid, meassured_, relay_, nowMs);

    // --- начальная инициализация режима ---
    if (mode_ == THERMOSTAT_MODE_BOOT) {
        if ((int32_t)(nowMs - bootReadyMs_) < 0) {
            return;   // реле остаётся выключенным
        }
        uint8_t online = sensors().onlineCount();
        if (online >= 1) {
            enterMode(THERMOSTAT_MODE_NORMAL, nowMs, F("valid temperature available"));
        } else if (cycleHistory().hasEnoughForBackup()) {
            enterMode(THERMOSTAT_MODE_SENSOR_BACKUP, nowMs, F("no sensors, cycle history available"));
        } else {
            enterMode(THERMOSTAT_MODE_SAFE, nowMs, F("no sensors and no reliable history"));
        }
        return;
    }

    // --- потеря/возврат датчиков ---
    if (mode_ == THERMOSTAT_MODE_NORMAL) {
        if (sensors().onlineCount() == 0) {
            if (cycleHistory().hasEnoughForBackup()) {
                enterMode(THERMOSTAT_MODE_SENSOR_BACKUP, nowMs, F("both sensors lost"));
            } else {
                enterMode(THERMOSTAT_MODE_SAFE, nowMs, F("both sensors lost, history insufficient"));
            }
            return;
        }
    } else {
        if (sensors().onlineCount() > 0) {
            handleRecovery(nowMs);
            return;
        }
    }

    // --- автоматика резервного режима ---
    if (mode_ == THERMOSTAT_MODE_SENSOR_BACKUP) {
        handleBackupTick(nowMs);
    } else if (mode_ == THERMOSTAT_MODE_SAFE) {
        // SAFE MODE: реле всегда выключено.
        setRelay(false, nowMs);
    }
}

// ===========================================================================
//  Тик регулятора — здесь живёт оригинальный алгоритм управления
// ===========================================================================
void Thermostat::handleRegulatorTick(uint32_t nowMs) {
    // В резервном и аварийном режимах реле ведёт свой автомат.
    if (mode_ != THERMOSTAT_MODE_NORMAL) return;

    // Ручной режим: реле выключено, регулятор не считается.
    if (!settings().autoMode()) {
        setRelay(false, nowMs);
        return;
    }

    const Settings s = settings().get();
    regulator_.setpoint   = s.setpoint;
    regulator_.hysteresis = s.hysteresis;
    regulator_.k          = s.k;

    // [ORIGINAL]
    //   regulator.input = meassured;
    //   relayStatus = regulator.getResult();
    //   digitalWrite(RELAY_PIN, (boolean)relayStatus);
    regulator_.input = meassured_;
    const bool want = regulator_.getResultAt(nowMs);

    setRelay(want, nowMs);
}

// ===========================================================================
//  Управление реле
// ===========================================================================
void Thermostat::setRelay(bool on, uint32_t nowMs) {
    // [SAFETY] Реле, выключенное watchdog'ом, нельзя включить обратно из
    // живого цикла: иначе аварийное выключение длилось бы меньше одного
    // тика регулятора (10 с) и теряло смысл. Снимает блокировку только
    // rearm() — из handleSensorTick(), когда температура снова достоверна.
    if (on && safety::relayForcedOff()) return;
    if (relay_ == on) return;

    const bool wasOn = relay_;
    relay_ = on;
    digitalWrite(TH_RELAY_PIN, on ? HIGH : LOW);
    relayChanges_++;

    // [SPEC §4] Записываем ТОЛЬКО завершённые циклы, измеренные в NORMAL.
    // Оценочные фазы SENSOR_BACKUP в статистику не попадают, иначе
    // история постепенно засорилась бы оценками вместо измерений.
    if (cycleTrackingArmed_ && mode_ == THERMOSTAT_MODE_NORMAL) {
        if (wasOn) {
            lastHeating_ = seconds_;
            cycleHistory().addHeating(seconds_, nowMs);
        } else {
            lastCooling_ = seconds_;
            cycleHistory().addCooling(seconds_, nowMs);
        }
    }

    // [ORIGINAL] seconds = 0 при смене состояния реле.
    seconds_ = 0;

    if (on) {
        logPrint(tlog::LVL_INFO, "!RELAY ON! Measured: %.2f, Setpoint: %.2f, Hysteresis: %.2f, k: %.2f",
                 (double)meassured_, (double)regulator_.setpoint,
                 (double)regulator_.hysteresis, (double)regulator_.k);
    } else {
        logPrint(tlog::LVL_INFO, "!RELAY OFF! Measured: %.2f, Setpoint: %.2f, Hysteresis: %.2f, k: %.2f",
                 (double)meassured_, (double)regulator_.setpoint,
                 (double)regulator_.hysteresis, (double)regulator_.k);
    }
}

// ===========================================================================
//  Переходы между режимами
// ===========================================================================
void Thermostat::enterMode(uint8_t mode, uint32_t nowMs, const __FlashStringHelper* reason) {
    if (mode_ == mode) return;

    // Сколько секунд текущая фаза уже отработана. Сохраняем ДО обнуления
    // счётчика: в SENSOR_BACKUP это время засчитывается в текущую фазу,
    // иначе нагрев, шедший уже 20 минут, продлился бы ещё на полный цикл.
    const uint32_t elapsedInPhase = seconds_;

    mode_ = mode;
    recovering_      = false;
    recoverySamples_ = 0;
    recoveryHasFirst_= false;
    seconds_         = 0;

    switch (mode) {
        case THERMOSTAT_MODE_NORMAL: {
            // Возврат к датчикам: память производной регулятора могла
            // устареть за время работы без датчиков.
            if (flt::isFiniteValue(meassured_)) regulator_.syncInput(meassured_);
            sensors().setSkipFilters(false);
            cycleTrackingArmed_ = true;
            logPrint(tlog::LVL_INFO, "Mode: NORMAL (%s)", reason ? reason : F(""));
            break;
        }

        case THERMOSTAT_MODE_SENSOR_BACKUP: {
            logError(F("WARNING: BOTH SENSORS LOST"));
            logPrint(tlog::LVL_WARN, "Entering SENSOR_BACKUP (%s)", reason ? reason : F(""));

            const uint32_t estHeat = estimatedHeating();
            const uint32_t estCool = estimatedCooling();
            logPrint(tlog::LVL_INFO, "Estimated heating time: %u min %u s",
                     (unsigned)(estHeat / 60), (unsigned)(estHeat % 60));
            logPrint(tlog::LVL_INFO, "Estimated cooling time: %u min %u s",
                     (unsigned)(estCool / 60), (unsigned)(estCool % 60));

            // Фаза, в которой мы находимся, определяется текущим состоянием
            // реле: если нагрев шёл — продолжаем нагрев, и наоборот.
            // Уже отработанное время текущей фазы засчитывается, чтобы не
            // удлинять цикл (elapsedInPhase = seconds_ на момент входа).
            backupHeating_ = relay_;
            phaseDuration_ = backupHeating_ ? estHeat : estCool;
            phaseElapsed_  = (phaseDuration_ > 0 && elapsedInPhase < phaseDuration_)
                                 ? elapsedInPhase : 0;
            backupCycles_  = 0;
            cycleTrackingArmed_ = true;
            break;
        }

        case THERMOSTAT_MODE_SAFE: {
            logError(F("Entering SAFE MODE - relay forced OFF"));
            logPrint(tlog::LVL_ERROR, "Reason: %s", reason ? reason : F(""));
            // Без датчиков и без достоверной истории отопление не включается.
            setRelay(false, nowMs);
            cycleTrackingArmed_ = false;
            break;
        }

        default:
            break;
    }
}

// ===========================================================================
//  SENSOR_BACKUP: циклический автомат по истории завершённых циклов
// ===========================================================================
void Thermostat::handleBackupTick(uint32_t nowMs) {
    if (phaseElapsed_ < 0xFFFFFFFFUL) phaseElapsed_++;

    if (phaseElapsed_ < phaseDuration_) {
        // Фаза ещё идёт — удерживаем реле в текущем состоянии.
        setRelay(backupHeating_, nowMs);
        return;
    }

    // Фаза завершена -> переключение.
    backupHeating_ = !backupHeating_;
    phaseDuration_ = backupHeating_ ? estimatedHeating() : estimatedCooling();
    phaseElapsed_  = 0;
    backupCycles_++;

    logPrint(tlog::LVL_INFO, "SENSOR_BACKUP: phase switch -> %s, estimated duration %u min %u s",
             backupHeating_ ? F("HEATING") : F("COOLING"),
             (unsigned)(phaseDuration_ / 60), (unsigned)(phaseDuration_ % 60));

    setRelay(backupHeating_, nowMs);
}

// ===========================================================================
//  Восстановление после возврата датчиков [SPEC §6]
// ===========================================================================
void Thermostat::handleRecovery(uint32_t nowMs) {
    if (!recovering_) {
        recovering_       = true;
        recoverySamples_  = 0;
        recoveryHasFirst_ = false;

        // Сбрасываем фильтры вернувшихся каналов, чтобы Median3/Kalman
        // начали с нуля и не выдали переходный выброс.
        for (uint8_t i = 0; i < 2; i++) {
            if (sensors().channelOnline(i)) {
                sensors().resetChannelFilters(i);
                sensors().resetSuccessStreak(i);
                sensors().clearFailures(i);
            }
        }
        sensors().setSkipFilters(true);
        logWarn(F("Sensor detected again, waiting for stable readings"));
        return;
    }

    // Достаточно ли последовательных валидных измерений?
    uint16_t best = 0;
    for (uint8_t i = 0; i < 2; i++) {
        if (sensors().channelOnline(i) && sensors().successStreak(i) > best) {
            best = sensors().successStreak(i);
        }
    }
    recoverySamples_ = (best > 0xFF) ? 0xFF : (uint8_t)best;

    if (best < SENSOR_RECOVERY_SAMPLES) return;

    // Проверка стабильности по отфильтрованному значению.
    const bool ok0 = sensors().channelOnline(0) && sensors().info(0).lastReadValid;
    const bool ok1 = sensors().channelOnline(1) && sensors().info(1).lastReadValid;
    float f = 0.0f;
    if (!flt::averageSensors(ok0, sensors().info(0).filtered,
                             ok1, sensors().info(1).filtered, &f)) {
        return;
    }

    if (!recoveryHasFirst_) {
        recoveryFirst_   = f;
        recoveryHasFirst_= true;
        return;
    }

    if (fabsf(f - recoveryFirst_) > SENSOR_RECOVERY_STABLE_DT) {
        // Температура ещё «плавает» - продолжаем наблюдение.
        recoveryFirst_ = f;
        return;
    }

    logPrint(tlog::LVL_INFO, "Sensors stable at %.2f C after %u samples, returning to NORMAL",
             (double)f, (unsigned)recoverySamples_);
    enterMode(THERMOSTAT_MODE_NORMAL, nowMs, F("sensors stable"));
}

// ===========================================================================
//  Геттеры
// ===========================================================================
uint32_t Thermostat::lastHeatingSeconds() const {
    uint32_t v = lastHeating_ ? lastHeating_ : cycleHistory().lastHeating();
    return v;
}

uint32_t Thermostat::lastCoolingSeconds() const {
    uint32_t v = lastCooling_ ? lastCooling_ : cycleHistory().lastCooling();
    return v;
}

uint32_t Thermostat::estimatedHeating() const { return cycleHistory().estimatedHeating(); }
uint32_t Thermostat::estimatedCooling()  const { return cycleHistory().estimatedCooling();  }

} // namespace th
