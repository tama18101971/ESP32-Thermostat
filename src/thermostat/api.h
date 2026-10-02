/**
 * api.h — Thermostat API: единственная точка, через которую уровень 2
 *          (Web/UI) обращается к уровню 1 (Thermostat Core).
 *
 * Архитектурное правило [SPEC §21, §29]:
 *   Web UI и REST API НЕ МОГУТ менять внутренние переменные регулятора.
 *   Единственный вход — методы этого класса. Они только пишут в Settings
 *   (ОЗУ) и взводят отложенное сохранение; выключение Wi-Fi, обрыв
 *   WebSocket или ошибка в UI не могут повлиять на управление реле.
 *
 * Опасные операции (перезагрузка, factory reset) не выполняются прямо в
 * обработчике HTTP: выставляется запрос, который обслуживает основной цикл.
 */
#ifndef TH_THERMOSTAT_API_H
#define TH_THERMOSTAT_API_H

#include <Arduino.h>
#include "config.h"
#include "thermostat/thermostat.h"

namespace th {

// ---------------------------------------------------------------------------
//  Снимок состояния для JSON
// ---------------------------------------------------------------------------
struct StatusSnapshot {
    // --- режим и управление ---
    uint8_t     mode            = THERMOSTAT_MODE_BOOT;
    const char* modeName        = "BOOT";
    // [8.3 п.5] Код причины последнего перехода между режимами. Без него тост
    // выбирался по самому режиму, и ложный трип stuck-детектора был
    // неотличим от отказа шины: оба показывали «оба датчика недоступны».
    uint8_t     lastReason      = MODE_REASON_NONE;
    bool        relay           = false;
    bool        autoMode        = true;
    bool        forcedOff       = false;
    // [AUD-02] Защёлка контроля живости стоит, а снять её некому: достоверных
    // измерений нет. Именно это состояние раньше выглядело как штатная фаза
    // охлаждения, а на деле оставляло отопление выключенным до перезагрузки
    // питания. Отдельный признак нужен, чтобы интерфейс мог сказать правду.
    bool        latchNoData     = false;
    uint32_t    relayChanges    = 0;

    // --- температуры ---
    bool        temperatureValid = false;
    float       temperature      = 0.0f;   // meassured (как в оригинале)
    float       filteredTemperature = 0.0f;
    float       setpoint         = 0.0f;
    float       hysteresis       = 0.0f;
    float       k                = 0.0f;

    // --- датчики ---
    bool        sensor0Online = false;
    bool        sensor1Online = false;
    bool        sensor0Valid  = false;
    bool        sensor1Valid  = false;
    bool        sensor0HasAddr= false;
    bool        sensor1HasAddr= false;
    uint8_t     rom0[8] = {0};
    uint8_t     rom1[8] = {0};
    float       sensor0Temperature = 0.0f;
    float       sensor1Temperature = 0.0f;
    float       sensor0Filtered    = 0.0f;
    float       sensor1Filtered    = 0.0f;
    uint8_t     sensor0Failures = 0;
    uint8_t     sensor1Failures = 0;
    // [PLAN_SENSOR_HOTSWAP] Состояние реестра в снимке статуса. slot = -1
    // означает «канал свободен, ждёт датчика», absentScans — сколько ресканов
    // подряд канал не виден. Без них интерфейс не может отличить освобождённый
    // канал от молчащего датчика: снаружи оба выглядят одинаково.
    int8_t      sensor0Slot = -1;
    int8_t      sensor1Slot = -1;
    uint8_t     sensor0AbsentScans = 0;
    uint8_t     sensor1AbsentScans = 0;
    uint8_t     knownSlots = 0;
    uint32_t    sensorRebinds = 0;
    uint8_t     onlineCount    = 0;
    uint8_t     recoverySamples = 0;
    bool        recovering     = false;
    bool        skipFilters    = true;
    // [A-H1] Расхождение датчиков: сколько секунд держится и какой канал
    // исключён из усреднения (0xFF = оба в работе).
    uint32_t    divergenceSeconds = 0;
    uint8_t     outlierChannel    = 0xFF;

    // --- циклы ---
    uint32_t    currentCycleSeconds     = 0;
    uint32_t    lastHeatingSeconds      = 0;
    uint32_t    lastCoolingSeconds      = 0;
    uint32_t    interruptedCycleSeconds = 0;
    // [8.3 п.6] Время циклов, потерянное на аварийных переходах. В историю
    // не пишется (SPEC §4), но и не теряется молча, как было раньше.
    uint32_t    lostCycleSeconds        = 0;
    uint8_t     heatingCycleCount = 0;
    uint8_t     coolingCycleCount  = 0;
    uint32_t    heatingCycles[CYCLE_HISTORY_SIZE] = {0};
    uint32_t    coolingCycles[CYCLE_HISTORY_SIZE]  = {0};

    // --- резервный режим ---
    uint32_t    estimatedHeatingSeconds = 0;
    uint32_t    estimatedCoolingSeconds  = 0;
    bool        backupHeatingPhase = false;
    uint32_t    phaseDurationSeconds = 0;
    uint32_t    phaseElapsedSeconds  = 0;
    uint32_t    phaseRemainingSeconds= 0;
    bool        backupAvailable     = false;
    // [BUG-044] Резервный нагрев ПРИОСТАНОВЛЕН ручным режимом. Фаза при этом
    // заморожена, поэтому таймер в интерфейсе не идёт — без этого поля владелец
    // видел бы «зависшие» часы без единого признака причины.
    bool        backupSuspended    = false;
    // [C-02] Резерв начат с холодного старта: фазы идут по фиксированному
    // расписанию 30/30, а не по последнему успешному циклу. Без этого признака
    // «фаза 30 мин» в интерфейсе неотличима от «длительность взята из истории»,
    // а это разные утверждения об одном числе — и диагностировать их по
    // журналу приходится только там, где его обычно не читают.
    bool        backupColdStart    = false;
    // [C-02] Последнее достоверное измерение и его возраст. В SENSOR_BACKUP
    // измерений нет, поэтому интерфейс обязан показать возраст: без него
    // «реле выключено, фаза охлаждения» и «реле выключено вторые сутки, потому
    // что греем вслепую» выглядят одинаково.
    bool        lastTempValid       = false;
    float       lastTemperature     = 0.0f;
    uint32_t    lastTempAgeSeconds  = 0;

    // --- система ---
    uint32_t    uptimeSeconds    = 0;
    uint32_t    freeHeap         = 0;
    bool        nvsHealthy       = true;
    // [BUG-003] Сколько записей NVS отвергнуто как устаревшие. Ненулевое
    // значение означает, что настройки или сеть были потеряны из-за смены
    // формата записи, и это видно из интерфейса, а не только из порта.
    uint8_t     nvsDropped       = 0;
    uint32_t    nvsWrites        = 0;
    uint32_t    nvsErases        = 0;
    uint32_t    nvsRotations     = 0;
    bool        settingsDirty    = false;
    uint32_t    settingsSaveCount= 0;
    uint32_t    cycleSaveCount   = 0;
    uint32_t    crcErrors        = 0;
    // [A-L12] Обрыв шины / отсутствие ответа отдельно от повреждения данных.
    uint32_t    busErrors        = 0;
    // [8.3 п.4] Перезапуски датчика (85 °C вне стартового окна) — третья
    // неисправность, ранее не учитывалась ни в одном счётчике.
    uint32_t    powerOnResets    = 0;

    // --- детекция зависшего датчика [8.3 п.7] ---
    // Три счётчика вместе отвечают на вопрос «ложные ли это были срабатывания»:
    // stuckFalseAlarms растёт, значит пороги TH_STUCK_MIN_RISE_C или
    // TH_STUCK_VERIFY_DROP_C стоит подобрать по фактическому изменению
    // температуры, а stuckTrips — что залипание действительно было.
    uint32_t    stuckTrips       = 0;
    uint32_t    stuckFalseAlarms = 0;
    bool        stuckVerifying   = false;

    // [8.3 п.2] Тики подряд без единого валидного измерения. Пока меньше
    // TH_SENSOR_LOSS_DEBOUNCE_TICKS, отключения не происходит.
    uint8_t     noReadingTicks   = 0;

    // --- часы [v2] ---
    // Время пришло из RTC или SNTP; до этого момента valid = false, и
    // интерфейс обязан показать «время неизвестно», а не 1970 год: значение
    // «правдоподобное, но выдуманное» хуже отсутствующего.
    bool        clockValid       = false;
    const char* clockSource      = "none";
    uint32_t    clockEpochUtc    = 0;
    int32_t     clockUtcOffsetMin = 0;
    bool        clockRtcPresent  = false;
    bool        clockRtcBadData  = false;
    bool        clockRtcOscStopped = false;
    bool        clockDriftValid  = false;
    int32_t     clockRtcDriftSeconds = 0;
    uint32_t    clockRtcReads    = 0;
    uint32_t    clockRtcErrors   = 0;
    uint32_t    clockRtcWrites   = 0;
    uint32_t    clockSntpAttempts = 0;
    uint32_t    clockSntpSets    = 0;
    // Привязка hourIdx графика к календарю (нужна интерфейсу, чтобы подписать
    // ось настоящими часами, а не «N ч назад»).
    bool        graphTimeKnown   = false;
    uint32_t    graphBaseEpochHour = 0;
};

// ---------------------------------------------------------------------------
//  Разобранные настройки из PUT /api/settings
// ---------------------------------------------------------------------------
struct ParsedSettings {
    bool  hasSetpoint   = false;
    float setpoint      = 0.0f;
    bool  hasHysteresis = false;
    float hysteresis    = 0.0f;
    bool  hasK          = false;
    float k             = 0.0f;
    bool  hasAutoMode   = false;
    bool  autoMode      = false;
    // Смещение часов относительно UTC, минуты. hasUtcOffset отделён от
    // самого значения: 0 — это полноценное смещение (Гринвич), и его нельзя
    // было бы отличить от «ключа не было».
    bool  hasUtcOffset  = false;
    int32_t utcOffsetMin = 0;
    uint8_t staChannel  = 0;          // канал выбранной сети (1..13), 0 = неизвестен

    bool  hasWifi       = false;
    char  ssid[33]      = {0};
    char  password[65]  = {0};
    bool  hasPassword   = false;   // ключ "password" присутствует в теле
    char  hostname[33]  = {0};
};

// ---------------------------------------------------------------------------
//  ThermostatApi
// ---------------------------------------------------------------------------
class ThermostatApi {
public:
    void begin();

    /** Собирает полный снимок состояния. */
    void snapshot(StatusSnapshot& out) const;

    // --- изменение настроек (только ОЗУ + отложенная запись) ---
    void setSetpoint(float v);
    void setHysteresis(float v);
    void setK(float v);
    void setAutoMode(bool on);
    /** Смещение часов относительно UTC, минуты (нормализуется внутри). */
    void setUtcOffsetMin(int32_t minutes);
    void setWifi(const char* ssid, const char* pass, const char* hostname,
                 uint8_t staChannel = 0);

    // --- сервисные операции (выполняются в основном цикле!) ---
    void requestReboot()     { rebootRequested_ = true; }
    void requestFactoryReset(){ factoryResetRequested_ = true; }
    bool rebootPending()     const { return rebootRequested_; }
    bool factoryResetPending()const { return factoryResetRequested_; }

    /** Обслуживает отложенные запросы. Вызывается из loop(). */
    void service();

    // --- разбор JSON (без внешних библиотек) ---
    static bool parseSettingsJson(const char* body, size_t len,
                                  ParsedSettings& out, char* err, size_t errLen);

    // --- сеть (заполняется модулем web) ---
    void setNetworkInfo(bool connected, int8_t rssi, const char* ip, const char* mac);

    bool        networkConnected() const { return netConnected_; }
    int8_t      networkRssi() const      { return netRssi_; }
    const char* networkIp() const        { return netIp_; }
    const char* networkMac() const       { return netMac_; }

private:
    bool rebootRequested_      = false;
    bool factoryResetRequested_ = false;
    bool netConnected_         = false;
    int8_t netRssi_            = 0;
    char  netIp_[16]           = {0};
    char  netMac_[18]          = {0};
};

ThermostatApi& api();

} // namespace th

#endif // TH_THERMOSTAT_API_H
