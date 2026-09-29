/**
 * thermostat.h — Thermostat Core (Level 1).
 *
 * ===========================================================================
 *  УРОВЕНЬ 1. ЯДРО ТЕРМОСТАТА. ПОЛНОСТЬЮ НЕ ЗАВИСИТ ОТ Wi-Fi.
 * ===========================================================================
 *  Содержит: DS18B20 -> Median3 -> Kalman -> регулятор GyverRelay -> реле,
 *  учёт циклов, резервный режим SENSOR_BACKUP, безопасность.
 *  Ни одной ссылки на HTTP/WebSocket/WiFi здесь нет намеренно.
 *  Потеря Wi-Fi физически не может повлиять на управление отоплением.
 *
 * ===========================================================================
 *  GyverRelayPort — ТОЧНАЯ ПЕРЕИМПЛЕМЕНТАЦИЯ GyverRelay 2.1
 * ===========================================================================
 *  Оригинал: GyverRelay/GyverRelay.cpp + GyverRelay.h (AlexGyver/GyverLib).
 *  Файл скопирован построчно, включая порядок вычислений, имя и смысл
 *  каждой переменной. Изменена только обвязка типов (boolean -> bool)
 *  и внедрён millis() через getResultAt() для тестируемости.
 *
 *  Оригинальный код:
 *
 *      boolean GyverRelay::compute(float dt) {
 *          float signal;
 *          if (dt > 0) {
 *              float rate = (input - prevInput) / dt;
 *              prevInput = input;
 *              signal = input + rate * k;
 *          } else {
 *              signal = input;
 *          }
 *          int8_t F = (signum(signal - setpoint - hysteresis / 2)
 *                    + signum(signal - setpoint + hysteresis / 2)) / 2;
 *          if (F == 1)       output = !_direction;
 *          else if (F == -1) output = _direction;
 *          return output;
 *      }
 *      boolean GyverRelay::getResult() {
 *          GyverRelay::compute((millis() - prevTime) / 1000.0f);
 *          prevTime = millis();
 *          return output;
 *      }
 *
 *  Идентичность доказывается нативным тестом
 *  test/test_algorithm_equivalence, который собирает ОРИГИНАЛЬНЫЕ
 *  исходники библиотеки и сравнивает их с этим классом побитово
 *  на идентичной последовательности входов.
 */
#ifndef TH_THERMOSTAT_H
#define TH_THERMOSTAT_H

#include <Arduino.h>
#include "config.h"

namespace th {

// ===========================================================================
//  GyverRelay — порт библиотеки GyverRelay 2.1
// ===========================================================================
#define GYVER_RELAY_NORMAL  0
#define GYVER_RELAY_REVERSE 1

static inline int th_signum(float val) {
    return ((val > 0) ? 1 : ((val < 0) ? -1 : 0));
}

class GyverRelayPort {
public:
    /** direction: GYVER_RELAY_REVERSE (1) для нагрева, как в оригинале. */
    explicit GyverRelayPort(bool direction = (bool)GYVER_RELAY_REVERSE)
        : _direction(direction) {
        output = !_direction;   // выключить реле сразу
    }

    void setDirection(bool dir) { _direction = dir; }

    /** dt в секундах. dt <= 0 => расчёт без обратной связи по скорости. */
    bool compute(float dt = 0) {
        float signal;
        if (dt > 0) {
            float rate = (input - prevInput) / dt;   // производная (величина/секунду)
            prevInput = input;
            signal = input + rate * k;
        } else {
            signal = input;
        }

        // «жуткая функция реле из лекций по ТАУ»
        int8_t F = (int8_t)((th_signum(signal - setpoint - hysteresis / 2)
                           + th_signum(signal - setpoint + hysteresis / 2)) / 2);

        if      (F ==  1) output = !_direction;
        else if (F == -1) output =  _direction;
        return output;
    }

    /** Моментальный расчёт на заданной метке времени. */
    bool getResultAt(uint32_t nowMs) {
        GyverRelayPort::compute((nowMs - prevTime) / 1000.0f);
        prevTime = nowMs;
        return output;
    }

    /** Моментальный расчёт (оригинальный getResult). */
    bool getResult() { return getResultAt(millis()); }

    /** Синхронизировать память производной с текущим входом.
     *
     *  СЛУЖЕБНЫЙ метод, отсутствующий в оригинале. Вызывается ТОЛЬКО при
     *  возврате в NORMAL после длительной потери датчиков: за это время
     *  prevInput устарел, и при dt = 10 с производная дала бы ложный выброс
     *  (rate = |input - prevInput| / dt), способный переключить реле
     *  в неверную сторону. Математика регулятора при этом не меняется —
     *  изменяется только начальное значение памяти производной.
     *  На штатной работе (NORMAL) метод не вызывается, поэтому поведение
     *  полностью совпадает с оригиналом. */
    void syncInput(float currentInput) { prevInput = currentInput; }

    float    input      = 0;      // сигнал с датчика
    float    setpoint   = 0;      // уставка
    float    hysteresis = 0;      // ширина окна гистерезиса
    float    k          = 0;      // коэффициент усиления по скорости
    bool     output     = 0;      // выход регулятора

private:
    uint32_t prevTime   = 0;
    float    prevInput  = 0.0f;
    bool     _direction = false;
};

// ===========================================================================
//  Режимы работы
// ===========================================================================
enum ThermostatMode : uint8_t {
    THERMOSTAT_MODE_BOOT          = 0,  // инициализация
    THERMOSTAT_MODE_NORMAL        = 1,  // штатная работа по датчикам
    THERMOSTAT_MODE_SENSOR_BACKUP = 2,  // оба датчика потеряны, работа по истории циклов
    THERMOSTAT_MODE_SAFE          = 3   // нет датчиков и нет достоверной истории: реле OFF
};

const char* thermostatModeName(uint8_t mode);

// ===========================================================================
//  Thermostat
// ===========================================================================
class Thermostat {
public:
    /** Полная инициализация ядра. Вызывается один раз из setup(). */
    bool begin(uint32_t nowMs);

    /** Основной цикл ядра. Вызывается каждый проход loop() — без блокировок. */
    void update(uint32_t nowMs);

    /** Единственная точка управления реле для остального кода. */
    void setRelay(bool on, uint32_t nowMs);

    /**
     * Привести реле в соответствие с аварийной блокировкой  [BUG-001]
     *
     * Вызывается каждый тик датчиков ДО любых других действий. Если стоит
     * блокировка (watchdog или OTA) и реле ещё включено — выключает его
     * через общий путь setRelay(false).
     *
     * Существует именно потому, что раньше внешний код писал в пин
     * напрямую, не трогая поле relay_. Из-за этого возникал рассинхрон:
     * прошивка считала реле включённым, а пин был LOW, и нагрев молча не
     * работал до следующего перехода OFF->ON регулятора.
     */
    void applyLatch(uint32_t nowMs);

    // --- состояние ---
    uint8_t  mode()            const { return mode_; }
    bool     relayState()      const { return relay_; }
    float    measured()        const { return meassured_; }
    float    filtered()        const { return filteredAvg_; }
    uint32_t currentCycleSeconds() const { return seconds_; }
    // [A-L11] Накопительный счётчик, а не (millis() - bootMs_)/1000.
    // millis() переполняется каждые 49,7 суток, и на переходе через
    // переполнение uptime уезжал в ноль: ось X графика ломалась, а в
    // интерфейсе прыгало «время работы». Накопитель через переполнение
    // проходит незаметно — насыщается только на очень долгой работе.
    uint32_t uptimeSeconds()   const { return uptimeSeconds_; }
    uint32_t lastHeatingSeconds() const;
    uint32_t lastCoolingSeconds()  const;
    /** Длительность незавершённого цикла, прерванного перезагрузкой.
     *  В историю циклов НЕ входит [SPEC §4]. */
    uint32_t interruptedSeconds()  const { return interrupted_; }

    // --- резервный режим ---
    bool     backupPhaseHeating() const { return backupHeating_; }
    uint32_t backupPhaseDuration() const { return phaseDuration_; }
    uint32_t backupPhaseElapsed()  const { return phaseElapsed_; }
    uint32_t backupPhaseRemaining()const { return (phaseDuration_ > phaseElapsed_) ? (phaseDuration_ - phaseElapsed_) : 0; }
    uint32_t estimatedHeating() const;
    uint32_t estimatedCooling()  const;
    // --- восстановление ---
    uint8_t  recoverySamples() const { return recoverySamples_; }
    bool     recoveryInProgress() const { return recovering_; }

    /** Диагностика регулятора. */
    bool     regulatorOutput() const { return regulator_.output; }
    float    regulatorInput() const { return regulator_.input; }

    // --- счётчики для диагностики ---
    uint32_t relayChanges()    const { return relayChanges_; }
    uint32_t lastRegulatorMs() const { return lastRelayTickMs_; }
    uint32_t sensorTickMs()    const { return lastSensorTickMs_; }

    // [BUG-009] Сработала ли детекция зависшего датчика и сколько раз.
    uint32_t stuckTrips()      const { return stuckTrips_; }
    // [BUG-016] Достоверна ли текущая meassured_.
    bool     measuredFresh()   const { return measuredFresh_; }

    // --- расхождение двух датчиков [A-H1] ---
    /** Сколько секунд расхождение держится выше порога. 0 = расхождения нет. */
    uint32_t divergenceSeconds() const { return divergenceSinceMs_; }
    /** Номер исключённого канала: 0, 1 или 0xFF, если оба работают. */
    uint8_t  outlierChannel()   const { return outlierChannel_; }

private:
    void enterMode(uint8_t mode, uint32_t nowMs, const __FlashStringHelper* reason);
    void onRelayChanged(uint32_t nowMs);
    void handleSensorTick(uint32_t nowMs);
    void handleRegulatorTick(uint32_t nowMs);
    void handleBackupTick(uint32_t nowMs);
    void handleRecovery(uint32_t nowMs);
    void loadRuntimeState();
    /** Сохранить состояние незавершённого цикла в NVS [BUG-023]. */
    void saveRuntimeState(uint32_t nowMs);

    /** Детекция зависшего датчика  [BUG-009]. */
    void checkStuckSensor(uint32_t nowMs, bool measuredValid);

    /** Расхождение двух датчинов  [A-H1].
     *  Возвращает, какой канал надо исключить из усреднения (0, 1 или 0xFF). */
    uint8_t checkDivergence(uint32_t nowMs, bool ok0, float t0, bool ok1, float t1);

    GyverRelayPort regulator_;   // [ORIGINAL] GyverRelay regulator(REVERSE);

    uint8_t  mode_            = THERMOSTAT_MODE_BOOT;
    bool     relay_           = false;    // [ORIGINAL] выключено при старте

    float    meassured_       = 0.0f;     // [ORIGINAL] float meassured
    float    filteredAvg_     = 0.0f;
    // [BUG-016] Было ли meassured_ получено на текущем тике. Пока флаг
    // снят, управлять реле по этому значению нельзя: оно устарело.
    bool     measuredFresh_   = false;
    uint32_t seconds_         = 0;        // [ORIGINAL] uint32_t seconds
    uint32_t lastRuntimeSaveMs_ = 0;      // [BUG-023] когда последний раз писали REC_RUNTIME
    uint32_t lastHeating_     = 0;
    uint32_t lastCooling_     = 0;
    uint32_t interrupted_     = 0;        // незавершённый цикл до перезагрузки
    bool     cycleTrackingArmed_ = false;  // разрешено ли писать историю циклов

    // --- таймеры ---
    uint32_t lastSensorTickMs_ = 0;
    uint32_t lastRelayTickMs_  = 0;
    uint32_t bootMs_           = 0;
    uint32_t bootReadyMs_      = 0;       // до этого момента реле принудительно OFF
    uint32_t relayChanges_     = 0;
    uint32_t uptimeSeconds_    = 0;       // [A-L11] накопительный uptime

    // --- резервный режим ---
    bool     backupHeating_   = false;
    uint32_t phaseDuration_   = 0;
    uint32_t phaseElapsed_    = 0;
    uint32_t backupCycles_    = 0;

    // --- восстановление ---
    bool     recovering_      = false;
    uint8_t  recoverySamples_ = 0;
    float    recoveryFirst_   = 0.0f;
    bool     recoveryHasFirst_= false;

    // --- детекция зависшего датчика [BUG-009] ---
    bool     stuckActive_     = false;    // идёт проверка (реле включено)
    uint32_t stuckSinceMs_    = 0;        // момент включения реле
    float    stuckBaseC_      = 0.0f;     // температура в этот момент
    uint32_t stuckTrips_      = 0;        // счётчик срабатываний

    // --- расхождение датчиков [A-H1] ---
    uint32_t divergenceSinceMs_ = 0;      // с какого момента расходятся
    uint8_t  outlierChannel_  = 0xFF;     // исключённый канал, 0xFF = нет
    float    divergenceBaseC_[2] = {0.0f, 0.0f};  // значения на момент старта
    float    divergenceMaxMove_ = 0.0f;   // наибольшее расхождение за эпизод
};

Thermostat& thermostat();

} // namespace th

#endif // TH_THERMOSTAT_H
