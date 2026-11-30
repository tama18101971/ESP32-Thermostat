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
#include "history/relay_usage.h"
#include "divergence.h"
#include "mode_debounce.h"
#include "stuck.h"
#include "lookahead.h"
#if TH_BLE_USE
#include "temperature/temp_source.h"
#include "temperature/source_transfer.h"
#endif
#if TH_FREEZE_PROTECT
// Антизаморозка [FREEZE] — чистая арифметика копилки дельты и триггера,
// нативный тест проверяет тот же код (см. freeze_guard.h).
#include "thermostat/freeze_guard.h"
#endif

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
    THERMOSTAT_MODE_SAFE          = 3,  // нет датчиков и нет достоверной истории: реле OFF
    // Антизаморозка [FREEZE]: только при TH_FREEZE_PROTECT=1 (env:esp32-c3).
    // Значение 4 зафиксировано НАВСЕГДА, чтобы modeCode в /api/status не
    // съезжал между сборками с включённой и выключенной опцией: на выключенных
    // сборках значение просто недостижимо.
    THERMOSTAT_MODE_FREEZE        = 4   // SAFE + расчётная комната ниже порога: ограниченные импульсы нагрева
};

/**
 * [AUD-002] Разрешено ли прямо сейчас восстановить сохранённый BLE-выбор.
 *
 * Правило живёт здесь, а не в .cpp, чтобы проверяться нативным тестом:
 * ошибка в нём означала, что при отказе DS18B20 устройство работало ВСЛЕПУЮ
 * по таймеру, хотя рядом был живой BLE-датчик (воспроизведено на стенде:
 * ESP32-C3 без DS18B20, четыре живых BLE-датчика, реле включено по фазе
 * 30/30 мин вместо работы по температуре).
 *
 * Условия:
 *  * DS18B20 нет — при наличии датчиков приоритет у них;
 *  * прошло TH_BLE_AUTO_DS_GRACE_MS (нужен первый цикл опроса DS, иначе
 *    online==0 ещё до первого чтения) и окно TH_BLE_AUTO_WINDOW_MS не
 *    закрыто (иначе это был бы уже не старт, а поздняя потеря DS);
 *  * режим допускает восстановление: BOOT, SAFE и SENSOR_BACKUP.
 *
 * [AUD-002] Раньше SENSOR_BACKUP был исключён — и это была ровно та ошибка:
 * именно в SENSOR_BACKUP устройство попадает при отказе DS18B20, то есть
 * там, где сохранённый BLE-выбор и нужен.
 */
inline bool bleAutoRestoreAllowed(uint8_t mode, uint32_t dsOnline,
                                  uint32_t sinceBootMs) {
    if (dsOnline != 0) return false;
    if (sinceBootMs < (uint32_t)TH_BLE_AUTO_DS_GRACE_MS) return false;
    if (sinceBootMs > (uint32_t)TH_BLE_AUTO_WINDOW_MS) return false;
    return mode == THERMOSTAT_MODE_BOOT ||
           mode == THERMOSTAT_MODE_SAFE ||
           mode == THERMOSTAT_MODE_SENSOR_BACKUP;
}

const char* thermostatModeName(uint8_t mode);

/**
 * Причина последнего перехода между режимами [8.3 п.5].
 *
 * Зачем: enterMode() принимает текст причины, но писал его только в Serial.
 * В интерфейс он не попадал, поэтому тост в data/app.js звучал «оба датчика
 * недоступны» даже тогда, когда не отказывал никто — ложный трип stuck-детектора
 * был неотличим от реального отказа шины. Именно это сделало диагностику
 * невозможной, и только после жалобы владельца причина была установлена.
 *
 * Код вместо строки: строка лежит в PROGMEM и потребовала бы переноса на
 * этот же уровень, а UI нужен именно признак для выбора текста тоста.
 */
enum ModeReason : uint8_t {
    MODE_REASON_NONE           = 0,  // перехода ещё не было
    MODE_REASON_BOOT           = 1,  // выход из BOOT после прогрева
    MODE_REASON_NO_HISTORY     = 2,  // потеряны датчики, история циклов пуста
    MODE_REASON_READINGS_LOST  = 3,  // потеряны датчики, есть работа по истории
    MODE_REASON_SENSOR_STUCK   = 4,  // датчик не реагирует ни на нагрев, ни на охлаждение
    MODE_REASON_RECOVERY_DONE  = 5,  // восстановление завершено
    // [FREEZE] Только при TH_FREEZE_PROTECT=1; значение зафиксировано, чтобы
    // lastReason в /api/status не съезжал между сборками с разной опцией.
    MODE_REASON_FREEZE         = 6,  // расчётная по кристаллу комната ниже порога
};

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
     * Немедленно сохранить состояние незавершённого цикла  [AUD-04].
     *
     * Нужен перед любой перезагрузкой (POST /api/reboot и успешная
     * прошивка). Раньше запись шла только по таймеру и на смене
     * направления, поэтому нажатая кнопка «Перезагрузить» могла
     * уничтожить до минуты истории нагрева: пользователь ждал этой
     * кнопки именно чтобы «сохранить всё», а она делала обратное.
     *
     * Пишет только когда есть что писать (цикл идёт), поэтому вызов
     * «на всякий случай» не стоит лишней записи во Flash.
     */
    void flushRuntimeState(uint32_t nowMs);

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
    RelayUsageMinutes relayUsageMinutes() const;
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
    /** [BUG-044] Резервный нагрев приостановлен ручным режимом: фаза
     *  заморожена, реле выключено. Интерфейс обязан это показывать, иначе
     *  таймер выглядит зависшим. */
    bool     backupSuspended()  const { return backupSuspended_; }
    // [C-02] Резерв начат с холодного старта: фазы идут по фиксированному
    // расписанию 30/30, а не по взвешенной оценке истории. Интерфейс обязан
    // это показывать, иначе «фаза 30 мин» читается как «длительность взята из
    // истории», а это разные утверждения об одном числе.
    bool     backupColdStart()  const { return backupColdStart_; }
    // [C-02] Длительности фаз, которыми РЕАЛЬНО управляется реле в резерве:
    // уже с потолком [BUG-008]. Интерфейс обязан показывать именно их, а не
    // сырую оценку: при оценке выше потолка числа расходятся, и карточка
    // противоречила бы фактической длительности фазы.
    uint32_t backupHeatSeconds() const { return backupHeatSeconds_; }
    uint32_t backupCoolSeconds() const { return backupCoolSeconds_; }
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

    /** [BUG-009] Сработала ли детекция зависшего датчика и сколько раз. */
    uint32_t stuckTrips()      const { return stuckState_.trips; }
    // [8.3 п.7] Сколько раз проверка охлаждением сняла ложную тревогу.
    // Полезно на стенде: рост этого счётчика означает, что TH_STUCK_MIN_RISE_C
    // или TH_STUCK_VERIFY_DROP_C стоит подобрать по факту.
    uint32_t stuckFalseAlarms() const { return stuckState_.falseAlarms; }
    // [8.3 п.7] Идёт ли сейчас проверка охлаждением (реле принудительно OFF).
    bool     stuckVerifying()  const { return stk::holdsRelayOff(stuckState_); }

    /** [PLAN_SENSOR_HOTSWAP, S5] Канал 0/1 получил ДРУГОГО датчика: это новое
     *  физическое место, и показания прежнего датчика нельзя ни сохранять, ни
     *  сравнивать с новыми.
     *
     *  Сбрасываются расхождение и детектор залипания: оба хранят base0/base1,
     *  то есть ПРЕЖНИЕ показания. Без сброса новый датчик в другом месте дал бы
     *  ложное расхождение через 10 минут или ложный трип залипания через 30.
     *
     *  Метод нужен именно потому, что правила лежат в слое датчиков, а эти
     *  состояния — в ядре регулятора: прямой доступ из temperature.cpp нарушил
     *  бы границы уровней (тот же принцип, что и в web.h). */
    void onSensorRebound(uint8_t idx);

    // [8.3 п.2] Тики подряд без единого валидного измерения (для API/UI).
    uint8_t  noReadingTicks()  const { return debounce_.noReadingTicks; }
    // [8.3 п.5] Код причины последнего перехода между режимами.
    uint8_t  lastModeReason()  const { return lastModeReason_; }
    // [8.3 п.6] Время циклов, потерянное на аварийных переходах, мс.
    uint32_t lostCycleSeconds()const { return lostCycleSeconds_; }
    // [BUG-016] Достоверна ли текущая meassured_.
    bool     measuredFresh()   const { return measuredFresh_; }

    /** Момент, до которого реле принудительно OFF после загрузки. Нужен
     *  BLE-службе: стек инициализируется из loop() после bootReadyMs_ + 1 с. */
    uint32_t bootReadyMs()     const { return bootReadyMs_; }

#if TH_BLE_USE
    // --- активный источник температуры (план §6) ---
    bool     sourceBleActive()    const { return srcSel_.active == src::Kind::kBle; }
    uint8_t  sourceActiveKind()   const { return (uint8_t)srcSel_.active; }
    uint8_t  sourceReasonCode()   const { return (uint8_t)srcSel_.reason; }
    bool     sourcePreferredBle() const { return srcSel_.blePreferred; }
    bool     sourcePreferredLive()const { return blePreferredLive_; }
    bool     sourceRestoring()    const { return srcSel_.restoring; }
#endif

    // [AUD-02] Стоит ли watchdog-защёлка, и есть ли при этом достоверное
    // измерение. Их комбинация «защёлка есть, данных нет» — это ровно то
    // состояние, из-за которого отопление гасло навсегда: снять защёлку
    // было некому. Интерфейс показывает его явно, чтобы «реле выключено»
    // не выглядело как штатная фаза охлаждения.
    bool     latchWithoutData() const;

    // [AUD-09c] Последнее достоверное значение температуры и его возраст.
    // В SENSOR_BACKUP измерений нет, и без этого запаса автомат не знает,
    // опустилась ли температура: он нагревал бы вслепую даже тогда, когда
    // перед отказом датчиков было уже не холоднее уставки.
    bool     lastTemperatureValid() const { return lastTempValid_; }
    float    lastTemperature()      const { return lastTempC_; }
    uint32_t lastTemperatureAgeSeconds(uint32_t nowMs) const {
        return (uint32_t)(nowMs - lastTempMs_) / 1000UL;
    }

    // --- расхождение двух датчиков [A-H1] ---
    /** Сколько секунд длится эпизод расхождения. 0 = расхождения нет.
     *  Считается от начала эпизода и НЕ обнуляется при срабатывании:
     *  исключение канала введено, расхождение как раз в силе. */
    uint32_t divergenceSeconds() const;
    /** Номер исключённого канала: 0, 1 или 0xFF, если оба работают. */
    uint8_t  outlierChannel()   const { return dvg::channelOf(divergence_); }

private:
    void enterMode(uint8_t mode, uint32_t nowMs, const __FlashStringHelper* reason,
                   uint8_t reasonCode = MODE_REASON_NONE);
    void onRelayChanged(uint32_t nowMs);
    void handleSensorTick(uint32_t nowMs);
    void handleRegulatorTick(uint32_t nowMs);
    void handleBackupTick(uint32_t nowMs);
    void handleRecovery(uint32_t nowMs);
#if TH_FREEZE_PROTECT
    /** [FREEZE] Наблюдение из SAFE: кристалл ниже порога N тиков подряд -> FREEZE. */
    void handleFreezeWatch(uint32_t nowMs);
    /** [FREEZE] Автомат ограниченных импульсов нагрева. */
    void handleFreezeTick(uint32_t nowMs);
#endif
    void loadRuntimeState();
    /** Сохранить состояние незавершённого цикла в NVS [BUG-023]. */
    void saveRuntimeState(uint32_t nowMs);

    /** Детекция зависшего датчика  [BUG-009] + [8.3 п.7]. */
    void checkStuckSensor(uint32_t nowMs, bool measuredValid);

    /** [AUD-01] Канал участвует в регулировании: он в сети, дал валидное
     *  измерение и НЕ выведен в липкий игнор. Единая точка для всех мест, где
     *  игнорируемый канал не должен влиять (усреднение, детектор залипания,
     *  восстановление) — чтобы правило не разошлось между копиями. */
    bool channelUsable(uint8_t idx) const;

    /** [AUD-01] Взвести маску игнора по вердикту детектора и, если покрыты оба
     *  канала, войти в дозированный режим (SENSOR_BACKUP, либо SAFE без
     *  истории). Общая точка для ветвей ACT_IGNORE и ACT_STUCK: политика входа
     *  обязана быть одинаковой, иначе две копии разойдутся. */
    void applyStuckVerdict(uint32_t nowMs);

    /** Расхождение двух датчинов  [A-H1].
     *  Возвращает, какой канал надо исключить из усреднения (0, 1 или 0xFF). */
    uint8_t checkDivergence(uint32_t nowMs, bool ok0, float t0, bool ok1, float t1);

    GyverRelayPort regulator_;   // [ORIGINAL] GyverRelay regulator(REVERSE);

    // --- «заглядывание вперёд» и гард минимального цикла (lookahead.h) ---
    // Предсказание считается ВНЕ порта и подаётся как regulator_.input;
    // regulator_.k держится нулём, чтобы порт не добавлял свой rate*k.
    la::State    laState_;         // EMA производной для predict()
    // Момент последнего ПЕРЕКЛЮЧЕНИЯ, сделанного РЕГУЛЯТОРОМ, и признак,
    // что оно было. Гард считает только их: аварийные setRelay(false) и
    // SENSOR_BACKUP его не обнуляют и сами гард не проходят.
    uint32_t     lastRegSwitchMs_ = 0;
    bool         regSwitchedOnce_ = false;

    uint8_t  mode_            = THERMOSTAT_MODE_BOOT;
    bool     relay_           = false;    // [ORIGINAL] выключено при старте

    float    meassured_       = 0.0f;     // [ORIGINAL] float meassured
    float    filteredAvg_     = 0.0f;
    // [BUG-016] Было ли meassured_ получено на текущем тике. Пока флаг
    // снят, управлять реле по этому значению нельзя: оно устарело.
    bool     measuredFresh_   = false;
    // [AUD-09c] Последнее достоверное измерение и его возраст. Заполняется
    // только на валидном измерении, поэтому самостоятельно устареть не может.
    // [C-02] В РЕШЕНИИ о фазе резервного режима больше не участвует: выбор фазы
    // идёт по состоянию реле (mode_rule.h::backupEntryPhaseHeating), а не по
    // этому значению, которое в резерве не обновляется никогда. Остаётся ради
    // интерфейса: показать возраст последнего измерения нужно, иначе «реле
    // выключено в фазе охлаждения» и «реле выключено, потому что греем вслепую
    // вторые сутки» выглядят одинаково.
    float    lastTempC_       = 0.0f;
    bool     lastTempValid_   = false;
    uint32_t lastTempMs_      = 0;
    uint32_t seconds_         = 0;        // [ORIGINAL] uint32_t seconds
    uint32_t lastRuntimeSaveMs_ = 0;      // [BUG-023] когда последний раз писали REC_RUNTIME
    uint32_t lastHeating_     = 0;
    uint32_t lastCooling_     = 0;
    uint32_t interrupted_     = 0;        // незавершённый цикл до перезагрузки
    // [D-07] Момент начала ТЕКУЩЕЙ фазы цикла, epoch UTC: включение реле —
    // начало нагрева, выключение — начало охлаждения. Пишется при каждом
    // переходе реле в setRelay() и переживает пропадание питания в REC_RUNTIME,
    // поэтому дата начала не вычисляется из длительности и не уезжает при
    // правке часов посреди цикла. Метка ОДНА на две фазы: она описывает
    // начавшуюся фазу, а начало закрывшейся снимается с неё до перезаписи.
    // Прежняя ошибка (метка только на включении + гашение при выключении)
    // записывала цикл охлаждения с началом, равным его концу. 0 = время
    // тогда ещё не было известно.
    uint32_t cycleStartEpoch_ = 0;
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
    RelayUsage relayUsage_;
    uint32_t phaseStartMs_    = 0;
    bool phaseRunning_        = false;
    uint32_t backupCycles_    = 0;
    // [C-02] Расписание фаз, выбранное ОДИН раз при входе в резерв: сколько
    // длится нагрев и сколько охлаждение. Оба числа уже с потолком [BUG-008].
    //
    // Отдельные поля, а не пересчёт в handleBackupTick(): смена фазы не должна
    // заново решать, какое число брать, — иначе одна и та же фаза могла бы
    // длиться по разным правилам в зависимости от того, каким тиком пришла.
    // Решение о выборе чисел — в mode_rule.h::backupSchedule(), оно же
    // проверяется нативным тестом.
    uint32_t backupHeatSeconds_ = 0;
    uint32_t backupCoolSeconds_ = 0;
    // [C-02] Вход был с холодного старта (ни одного достоверного измерения в
    // этой сессии), то есть фазы идут по фиксированному расписанию 30/30, а не
    // по взвешенной оценке истории. Интерфейс обязан это показывать: «фаза
    // 30 мин» и «фаза по оценке истории» — разные утверждения об одном числе.
    bool     backupColdStart_ = false;
    // [BUG-044] Фаза резерва заморожена ручным режимом. Отдельный флаг, а не
    // вычисление по autoMode(), потому что интерфейсу нужен признак текущего
    // состояния, а не перечитывание настройки.
    bool     backupSuspended_ = false;

#if TH_FREEZE_PROTECT
    // --- антизаморозка [FREEZE] (только ESP32-C3) ---
    // Копилка дельты «кристалл − комната»: наполняется в NORMAL, пока
    // датчики живы; медиана даёт K для пересчёта die в комнатную.
    fz::Offset freezeK_;
    bool     freezeRunning_         = false;  // идёт импульс нагрева
    bool     freezeSuspended_       = false;  // ручной режим/блокировка поставили на паузу
    bool     freezeFirstPulse_      = false;  // первый импульс после входа — без паузы
    bool     freezeKFallbackWarned_ = false;  // «калибровки нет, работаю по умолчанию» — один раз
    uint32_t freezeStartMs_         = 0;      // начало текущего импульса (wall clock)
    uint32_t freezePauseStartMs_    = 0;      // начало текущей паузы
    uint8_t  freezeEntryTicks_      = 0;      // дебаунс входа из SAFE
#endif

    // --- восстановление ---
    bool     recovering_      = false;
    uint8_t  recoverySamples_ = 0;
    float    recoveryFirst_   = 0.0f;
    bool     recoveryHasFirst_= false;

    // --- детекция зависшего датчика [BUG-009] + [8.3 п.7] ---
    // Правило вынесено в stuck.h и проверяется нативным тестом; здесь только
    // состояние. Решений раньше было три поля (stuckActive_/stuckSinceMs_/
    // stuckBaseC_), но правило стало двухстадийным, а проверка роста —
    // поперёльной, поэтому отсчётных температур две, а не одна.
    stk::State stuckState_;
    // [AUD-01] Липкая маска игнорируемых каналов (бит 0 — канал 0, бит 1 —
    // канал 1). Живёт ВНЕ stuckState_ намеренно: она переживает stk::reset()
    // и снимается только заменой датчика (onSensorRebound) или перезагрузкой.
    // Игнорируемый канал исключается из усреднения (use0/use1) и из детектора
    // залипания, поэтому замороженные показания структурно не могут вернуть
    // NORMAL — это и закрывает AUD-01.
    uint8_t   ignoredChannels_ = 0;
    // [8.3 п.7] Сколько ложных тревог уже отлогировано, чтобы не повторять
    // сообщение на каждом тике после сброса автомата.
    uint32_t  lastFalseAlarmLogged_ = 0;
    // [8.3 п.2] Дебаунс потери измерений; правило в mode_debounce.h.
    mdb::State debounce_;
    // [8.3 п.5] Код причины последнего перехода между режимами.
    uint8_t   lastModeReason_ = MODE_REASON_NONE;
    // [8.3 п.6] Время циклов, потерянное на аварийных переходах, мс.
    // В историю не пишется (SPEC §4: только завершённые циклы), но и не
    // теряется молча, как было раньше.
    uint32_t  lostCycleSeconds_ = 0;

    // --- расхождение датчиков [A-H1] ---
    // Правило и состояние эпизода живут в divergence.h, где их
    // проверяет нативный тест. Здесь — только хранение состояния.
    dvg::State divergence_;

#if TH_BLE_USE
    // --- выбор источника DS18B20 / BLE (план §6) ---
    src::State srcSel_;
    xfer::State xferState_;
    bool       bleNewTick_ = false;        // новое измерение BLE на этом тике
    bool       blePreferredLive_ = false;  // предпочтительный BLE жив
    uint32_t   lastXferTickMs_ = 0;
    bool       xferTickSet_ = false;
    uint8_t    blePrefVersion_ = 0;        // версия выбора в ble-службе
    uint8_t    bleMac_[6] = {0};           // MAC прошлого тика
    bool       bleMacValid_ = false;
#endif
};
Thermostat& thermostat();

} // namespace th

#endif // TH_THERMOSTAT_H
