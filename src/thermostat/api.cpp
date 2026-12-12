/**
 * api.cpp — Thermostat API.
 */
#include "api.h"
#include "settings/settings.h"
#include "history/history.h"
#include "temperature/temperature.h"
#include "safety/safety.h"
#include "storage/storage.h"
#include "clock/clock.h"
#include "schedule/schedule.h"
#include "log.h"
#include "port/sys.h"
#include <stdlib.h>
#include <string.h>

namespace th {

ThermostatApi& api() {
    static ThermostatApi instance;
    return instance;
}

void ThermostatApi::begin() {
    rebootRequested_       = false;
    factoryResetRequested_ = false;
    safety::setNvsHealthy(storage().ready());
}

// ---------------------------------------------------------------------------
//  Снимок состояния
// ---------------------------------------------------------------------------
void ThermostatApi::snapshot(StatusSnapshot& o) const {
    const Thermostat& t = thermostat();
    const Settings    s = settings().get();

    // --- режим и управление ---
    o.mode         = t.mode();
    o.modeName     = thermostatModeName(t.mode());
    o.lastReason   = t.lastModeReason();   // [8.3 п.5] причина, а не только режим
    o.relay        = t.relayState();
    o.autoMode     = s.autoMode;
    o.forcedOff    = safety::relayForcedOff();
    // [AUD-02] Защёлка стоит, а достоверных измерений нет — снять её некому.
    // Именно это состояние раньше нельзя было отличить от штатной фазы
    // охлаждения, и отопление оставалось выключенным до перезагрузки.
    o.latchNoData  = t.latchWithoutData();
    o.relayChanges = t.relayChanges();

    // --- температуры ---
    o.setpoint   = s.setpoint;
    o.hysteresis = s.hysteresis;
    o.k          = s.k;

    const SensorInfo& i0 = sensors().info(0);
    const SensorInfo& i1 = sensors().info(1);

    o.sensor0Online  = i0.online;
    o.sensor1Online  = i1.online;
    o.sensor0Valid   = i0.lastReadValid;
    o.sensor1Valid   = i1.lastReadValid;
    o.sensor0HasAddr = i0.hasAddress;
    o.sensor1HasAddr = i1.hasAddress;
    memcpy(o.rom0, i0.rom, 8);
    memcpy(o.rom1, i1.rom, 8);
    o.sensor0Temperature = i0.raw;
    o.sensor1Temperature = i1.raw;
    o.sensor0Filtered    = i0.filtered;
    o.sensor1Filtered    = i1.filtered;
    o.sensor0Failures    = i0.failCount;
    o.sensor1Failures    = i1.failCount;
    // [PLAN_SENSOR_HOTSWAP] Реестр в снимке статуса, чтобы интерфейс мог
    // показать «канал свободен» и «отсутствует N ресканов» без отдельного
    // запроса /api/sensors.
    o.sensor0Slot        = sensors().channelSlot(0);
    o.sensor1Slot        = sensors().channelSlot(1);
    o.sensor0AbsentScans = sensors().absentScans(0);
    o.sensor1AbsentScans = sensors().absentScans(1);
    o.knownSlots         = sensors().knownSlots();
    // [UI 3.7.2] Ошибки по каналу — для «Подробно» в карточке датчика.
    o.sensor0OutOfRangeErrors = sensors().outOfRangeErrors(0);
    o.sensor1OutOfRangeErrors = sensors().outOfRangeErrors(1);
    o.sensor0LossEvents  = sensors().lossEvents(0);
    o.sensor1LossEvents  = sensors().lossEvents(1);
    o.sensorRebinds      = sensors().rebinds();
    o.onlineCount        = sensors().onlineCount();
    o.recoverySamples    = t.recoverySamples();
    o.recovering         = t.recoveryInProgress();
    o.skipFilters        = sensors().skipFilters();
    o.divergenceSeconds  = t.divergenceSeconds();
    o.outlierChannel     = t.outlierChannel();

#if TH_BLE_USE
    // D2: temperature — значение АКТИВНОГО источника (DS18B20 или BLE).
    // temperatureValid обязан описывать именно его, иначе при живом BLE и
    // мёртвом DS18B20 интерфейс показал бы число с пометкой «недостоверно».
    o.temperatureValid    = t.measuredFresh();
#else
    o.temperatureValid    = t.measuredFresh();
#endif
    o.temperature         = t.measured();
    o.filteredTemperature = t.filtered();

#if TH_BLE_USE
    o.sourceActive        = t.sourceActiveKind();
    o.sourceReason        = t.sourceReasonCode();
    o.sourcePreferredBle  = t.sourcePreferredBle();
    o.sourcePreferredLive = t.sourcePreferredLive();
    o.sourceRestoring     = t.sourceRestoring();
#endif

    // --- циклы ---
    const CycleHistory& h = cycleHistory();
    o.currentCycleSeconds     = t.currentCycleSeconds();
    o.lastHeatingSeconds      = t.lastHeatingSeconds();
    o.lastCoolingSeconds      = t.lastCoolingSeconds();
    o.heatingCycleCount       = h.heatingCount();
    o.coolingCycleCount       = h.coolingCount();
    for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE; i++) {
        o.heatingCycles[i] = h.heating()[i];
        o.coolingCycles[i]  = h.cooling()[i];
    }

    // --- резервный режим ---
    o.estimatedHeatingSeconds  = h.estimatedHeating();
    o.estimatedCoolingSeconds  = h.estimatedCooling();
    o.scheduleHeatingSeconds   = t.backupHeatSeconds();
    o.scheduleCoolingSeconds   = t.backupCoolSeconds();
    o.backupHeatingPhase       = t.backupPhaseHeating();
    o.phaseDurationSeconds     = t.backupPhaseDuration();
    o.phaseElapsedSeconds      = t.backupPhaseElapsed();
    o.phaseRemainingSeconds    = t.backupPhaseRemaining();
    o.backupAvailable          = h.hasEnoughForBackup();
    // [BUG-044] Признак замороженной фазы: без него интерфейс показывает
    // неподвижные часы и молчит о причине.
    o.backupSuspended         = t.backupSuspended();
    // [C-02] Расписание фаз выбрано из взвешенной оценки истории или, на
    // холодном старте, фиксированное 30/30. Интерфейс обязан это различать.
    o.backupColdStart         = t.backupColdStart();
    // [C-02] Последнее достоверное измерение: в резервном режиме других
    // источников нет. В решении о фазе оно больше не участвует (основанием
    // служит состояние реле), но показать его возраст обязательно — иначе
    // причина, по которой фаза идёт вслепую, в интерфейсе не видна.
    o.lastTempValid            = t.lastTemperatureValid();
    o.lastTemperature          = t.lastTemperature();
    o.lastTempAgeSeconds       = t.lastTemperatureAgeSeconds(millis());

    // --- система ---
    o.uptimeSeconds  = t.uptimeSeconds();
    o.freeHeap       = port::sysFreeHeap();
    o.chipTempValid  = port::sysChipTempC(o.chipTempC);
    o.nvsHealthy     = storage().ready();
    o.nvsDropped     = settings().dropped();
    o.nvsWrites      = storage().writes();
    o.nvsErases      = storage().erases();
    o.nvsRotations   = storage().rotations();
    o.nvsEraseMsLast = storage().eraseMsLast();
    o.nvsEraseMsMax  = storage().eraseMsMax();
    o.settingsDirty  = settings().dirty();
    o.settingsSaveCount = settings().saveCount();
    o.cycleSaveCount    = h.saveCount();
    o.outOfRangeErrors  = sensors().outOfRangeErrors();
    o.lossEvents        = sensors().lossEvents();
    o.readGlitches      = sensors().readGlitches();
    o.powerOnResets     = sensors().powerOnResets();   // [8.3 п.4]

    // [8.3 п.7] Диагностика stuck-детектора. falseAlarms отдельно от trips:
    // без него на стенде не отличить «порог слишком тугой» от «датчик завис».
    o.stuckTrips        = t.stuckTrips();
    o.stuckFalseAlarms  = t.stuckFalseAlarms();
    o.stuckVerifying    = t.stuckVerifying();
    o.noReadingTicks    = t.noReadingTicks();          // [8.3 п.2]
    o.lostCycleSeconds  = t.lostCycleSeconds();        // [8.3 п.6]
    o.interruptedCycleSeconds = t.interruptedSeconds();

    // --- часы ---
    // Снимок берёт готовые значения модуля часов: Web не должен ни читать
    // RTC, ни разбирать источник времени — это ядро, а у ядра один вход.
    ClockInfo ci;
    clock().info(ci);
    o.clockValid          = ci.valid;
    o.clockSource         = clockSourceName(ci.source);
    o.clockEpochUtc       = ci.epochUtc;
    o.clockUtcOffsetMin   = ci.utcOffsetMin;
    o.clockRtcPresent     = ci.rtcPresent;
    o.clockRtcBadData     = ci.rtcBadData;
    o.clockRtcOscStopped  = ci.rtcOscStopped;
    o.clockDriftValid     = ci.rtcDriftValid;
    o.clockRtcDriftSeconds = ci.rtcDriftSeconds;
    o.clockRtcReads       = ci.rtcReads;
    o.clockRtcErrors      = ci.rtcErrors;
    o.clockRtcWrites      = ci.rtcWrites;
    o.clockSntpAttempts   = ci.sntpAttempts;
    o.clockSntpSets       = ci.sntpSets;
    o.graphTimeKnown      = ci.graphTimeKnown;
    o.graphBaseEpochHour  = ci.graphBaseEpochHour;
    o.clockLastNtpSync    = ci.lastNtpSyncUtc;
    o.clockLastRtcCheck   = ci.lastRtcCheckUtc;
    o.clockLastRtcWrite   = ci.lastRtcWriteUtc;
    o.clockLastCorrection = ci.lastCorrectionSeconds;

    // --- расписание [v3] ---
    //
    // Снимок НЕ содержит самих точек: они лежат в GET /api/schedule. Здесь
    // только то, что нужно для показа в каждый кадр, — действующая уставка,
    // состояние и момент следующей смены. Точки в снимок означали бы 8x3
    // байта в структуре, которая лежит на стеке сборщика JSON, ради данных,
    // которые меняются раз в день.
    ScheduleInfo si;
    schedule().info(si);
    o.activeSetpoint      = si.activeSetpoint;
    o.scheduleEnabled     = si.enabled;
    o.scheduleCount       = si.count;
    o.scheduleState       = (uint8_t)si.state;
    o.scheduleActiveIndex = si.activeIndex;
    o.scheduleNextChange  = si.nextChangeEpoch;
    o.scheduleDirty       = si.dirty;
    o.scheduleSaveCount   = si.saveCount;
    o.scheduleChanges     = si.changes;
}

// ---------------------------------------------------------------------------
//  Сеттеры настроек
// ---------------------------------------------------------------------------
void ThermostatApi::setSetpoint(float v)   { settings().setSetpoint(v); }
void ThermostatApi::setHysteresis(float v) { settings().setHysteresis(v); }
void ThermostatApi::setK(float v)          { settings().setK(v); }
void ThermostatApi::setAutoMode(bool on) {
    settings().setAutoMode(on);
#if TH_FREEZE_PROTECT
    thermostat().applyLatch(millis());
#endif
    if (!on) thermostat().setRelay(false, millis());
}
void ThermostatApi::setUtcOffsetMin(int32_t minutes) { settings().setUtcOffsetMin(minutes); }

void ThermostatApi::setScheduleEnabled(bool on) { schedule().setEnabled(on); }

bool ThermostatApi::setSchedule(const ParsedSchedule& p, char* err, size_t errLen) {
    // Порядок: сначала включение, потом точки. Обратный дал бы тонкую ошибку —
    // включить расписание ПУСТЫМ (на секунду действует ручная уставка, но
    // интерфейс уже показывает «расписание действует»), а потом отказать по
    // точкам, оставив устройство в этом промежуточном состоянии.
    if (!p.hasPoints) {
        // Запрос только про включение: точки не трогаем ВООБЩЕ.
        if (p.hasEnabled) schedule().setEnabled(p.enabled);
        if (err && errLen) err[0] = '\0';
        return true;
    }
    if (!schedule().setEntries(p.e, p.count, err, errLen)) return false;
    if (p.hasEnabled) schedule().setEnabled(p.enabled);
    return true;
}

bool ThermostatApi::setWifi(const char* ssid, const char* pass, const char* hostname,
                           uint8_t staChannel) {
    return settings().setNetwork(ssid, pass, hostname, staChannel);
}

void ThermostatApi::setNetworkInfo(bool connected, int8_t rssi, const char* ip, const char* mac) {
    netConnected_ = connected;
    netRssi_      = rssi;
    if (ip)  { strncpy(netIp_,  ip,  sizeof(netIp_) - 1);  netIp_[sizeof(netIp_) - 1]  = '\0'; }
    if (mac) { strncpy(netMac_, mac, sizeof(netMac_) - 1); netMac_[sizeof(netMac_) - 1] = '\0'; }
}

// ---------------------------------------------------------------------------
//  Отложенные операции
// ---------------------------------------------------------------------------
void ThermostatApi::service() {
    if (factoryResetRequested_) {
        factoryResetRequested_ = false;
        LOG_W("API", "factory reset requested");
        // [BUG-019] Сначала стираем журнал, ПОТОМ пишем заводские значения.
        //
        // Раньше было наоборот: settings().factoryReset() и
        // cycleHistory().factoryReset() писали записи в NVS, после чего
        // storage().eraseAll() стирал все сектора — то есть только что
        // записанное затиралось, а счётчики износа (statErases_) и лимит
        // циклов стирания Flash расходовались впустую.
        if (!port::sysClearFreezeOffset() || !storage().eraseAll()) {
            LOG_E("API", "factory reset interrupted by a flash error");
            return;
        }
        settings().factoryReset();
        cycleHistory().factoryReset();
        // [v3] Расписание тоже. Без этого после сброса в NVS осталась бы
        // запись расписания, а стирание журнала её уже удалило: устройство
        // вернулось бы к ручной уставке, но в интерфейсе осталось бы
        // включённое расписание без точек. Расхождение состояния и его
        // отображения — ровно тот класс дефекта, который в проекте уже
        // находили дважды.
        schedule().factoryReset();
        LOG_W("API", "factory reset complete, restarting");
        delay(100);
        port::sysRestart();
    }

    if (rebootRequested_) {
        rebootRequested_ = false;
        LOG_W("API", "reboot requested");
        // [AUD-04] Перед перезагрузкой сбрасываем на Flash ВСЁ, что ещё
        // живёт только в ОЗУ.
        //
        // Раньше здесь писался только REC_RUNTIME, вручную собранный из
        // полей регулятора. Настройки, ожидавшие debounce (5 с), и история
        // циклов, накопленная с последней записи, молча пропадали. При этом
        // POST /api/settings отвечает HTTP 200 «сохранено» — то есть
        // устройство обещало записать и не записало. Пользователь нажимал
        // «Перезагрузить» именно затем, чтобы ничего не потерять, и
        // получал обратное.
        settings().flush();
        cycleHistory().save();
        // [v3] Расписание — то же правило: правка из интерфейса отвечает
        // «ok», а запись в Flash случается через 5 с. Без flush() кнопка
        // «Перезагрузить» уничтожила бы расписание, ожидающее debounce, —
        // ровно то, из-за чего раньше терялись настройки.
        schedule().flush();
        thermostat().flushRuntimeState(millis());
        graphHistory().flushPending();
        // Отказ записи виден по тому, что флаг dirty_ остался: persist()
        // снимает его только после успеха. Молча уходить на перезагрузку с
        // несохранёнными настройками ровно и нельзя.
        if (settings().dirty()) {
            LOG_E("API", "reboot: settings NOT saved (storage error), proceeding anyway");
        }
        delay(100);
        port::sysRestart();
    }
}

// ---------------------------------------------------------------------------
//  Минимальный разбор JSON без внешних библиотек
// ---------------------------------------------------------------------------
// Правила разбора (поиск ключа на глубине 1, разбор строки, проверка длины
// строкового литерала) вынесены в чистый заголовок src/web/json_scan.h: они
// проверяются нативным тестом, и MQTT-разбор пользуется тем же кодом, а не
// второй копией. Здесь — короткие имена для читаемости.
using web::jscan::findKey;
using web::jscan::parseString;

bool ThermostatApi::parseSettingsJson(const char* body, size_t len,
                                      ParsedSettings& out, char* err, size_t errLen) {
    if (!body || len == 0) {
        if (err && errLen) strncpy(err, "empty body", errLen - 1);
        return false;
    }

    const char* v;

    v = findKey(body, len, "setpoint");
    if (v && sched::parseNumber(v, len - (size_t)(v - body), &out.setpoint)) out.hasSetpoint = true;

    v = findKey(body, len, "hysteresis");
    if (v && sched::parseNumber(v, len - (size_t)(v - body), &out.hysteresis)) out.hasHysteresis = true;

    v = findKey(body, len, "k");
    if (v && sched::parseNumber(v, len - (size_t)(v - body), &out.k)) out.hasK = true;

    v = findKey(body, len, "autoMode");
    if (v) {
        if (v[0] == 't' || v[0] == '1') { out.autoMode = true;  out.hasAutoMode = true; }
        else if (v[0] == 'f' || v[0] == '0') { out.autoMode = false; out.hasAutoMode = true; }
    }

    // Смещение часов относительно UTC, минуты. Ключ целый, поэтому и разбор
    // целый: клиент может прислать 180 или 180.0, и второе — тоже законное
    // представление того же числа. Дробная часть отбрасывается молча, и это
    // единственное место, где такое допустимо: часовой пояс не может иметь
    // половины минуты, а значение всё равно приводится к границам.
    v = findKey(body, len, "utcOffsetMin");
    if (v) {
        float mins = 0.0f;
        if (sched::parseNumber(v, len - (size_t)(v - body), &mins)) {
            out.utcOffsetMin = (int32_t)mins;
            out.hasUtcOffset = true;
        }
    }

    // Канал выбранной сети. Нужен ESP8266, чтобы держать точку доступа
    // и подключение к роутеру на одном канале, иначе связь рвётся.
    v = findKey(body, len, "staChannel");
    if (v) {
        float ch = 0.0f;
        if (sched::parseNumber(v, len - (size_t)(v - body), &ch) && ch >= 1.0f && ch <= 13.0f) {
            out.staChannel = (uint8_t)ch;
        }
    }

    // --- Wi-Fi (необязательный блок) ---
    v = findKey(body, len, "ssid");
    if (v && parseString(v, len - (size_t)(v - body), out.ssid, sizeof(out.ssid))) {
        out.hasWifi = true;
        out.hasSsid = true;
    }
    v = findKey(body, len, "password");
    if (v) {
        out.hasPassword = true;
        if (!parseString(v, len - (size_t)(v - body), out.password, sizeof(out.password))) {
            out.password[0] = '\0';
        }
        // Явный пустой пароль = сеть без пароля. Такой запрос тоже
        // считаем сетевым, иначе нельзя переключиться на открытую сеть.
        out.hasWifi = true;
    }
    v = findKey(body, len, "hostname");
    if (v && parseString(v, len - (size_t)(v - body), out.hostname, sizeof(out.hostname))) {
        if (out.hostname[0]) out.hasWifi = true;
    }

    if (err && errLen) err[0] = '\0';
    if (!out.hasSetpoint && !out.hasHysteresis && !out.hasK &&
        !out.hasAutoMode && !out.hasUtcOffset && !out.hasWifi) {
        if (err && errLen) strncpy(err, "no known fields", errLen - 1);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
//  Разбор расписания [v3]
// ---------------------------------------------------------------------------
//
// Формат тела — намеренно плоский, двумя параллельными массивами:
//
//     {"enabled": true, "minutes": [360, 480, 1020, 1380],
//                          "setpoints": [24.0, 21.5, 25.0, 22.0]}
//
// Почему не [{"h":"06:00","s":24.0}, ...]: вложенные объекты потребовали бы
// полноценного разбора массивов объектов, а этот парсер (findKey) находит
// ключи только на глубине 1. Расписание — настройка, которую правят раз в
// месяц, и экономить тут нечего: зато формат однозначен (индекс i в minutes
// соответствует индексу i в setpoints) и не допускает «точки без уставки».
bool ThermostatApi::parseScheduleJson(const char* body, size_t len,
                                      ParsedSchedule& out, char* err, size_t errLen) {
    if (err && errLen) err[0] = '\0';
    if (!body || len == 0) {
        if (err && errLen) strncpy(err, "empty body", errLen - 1);
        return false;
    }

    const char* v = findKey(body, len, "enabled");
    if (v) {
        if (v[0] == 't' || v[0] == '1') { out.enabled = true;  out.hasEnabled = true; }
        else if (v[0] == 'f' || v[0] == '0') { out.enabled = false; out.hasEnabled = true; }
    }

    // Время приходит МИНУТАМИ СУТОК, а не строкой "HH:MM" и не парой
    // hour/minute. Причина: минуты суток — единственное представление, в
    // котором сортировка, поиск действующей точки и переход через полночь
    // одинаковы для всех трёх. Разбирать "06:00" здесь означало бы ещё раз
    // разбирать время — второе место, где живёт представление времени суток.
    float minutes[TH_SCHEDULE_MAX_POINTS];
    float setpoints[TH_SCHEDULE_MAX_POINTS];
    const char* vm = findKey(body, len, "minutes");
    const char* vs = findKey(body, len, "setpoints");
    // Признак «ключ присутствовал» — до разбора, а не по результату: пустой
    // массив и отсутствие ключа дают одинаковый count = 0, но означают разное
    // (осознанная очистка против «в теле этого не было»).
    out.hasPoints = (vm != nullptr) || (vs != nullptr);

    // Границы для разбора массива — ОСТАТОК ТЕЛА, а не всё тело: findKey()
    // возвращает указатель внутрь тела, и передача полной длины выводила
    // end за пределы буфера. Работать это могло только потому, что цикл
    // всегда натыкался на ']' раньше мусора, то есть правильность зависела
    // от того, что после массива стоит закрывающая скобка.
    const char* tail = body + len;
    bool overMinutes = false, overSetpoints = false;
    const uint8_t nm = vm ? sched::parseFloatArray(vm, tail, minutes,
                                                  TH_SCHEDULE_MAX_POINTS,
                                                  &overMinutes) : 0;
    const uint8_t ns = vs ? sched::parseFloatArray(vs, tail, setpoints,
                                                  TH_SCHEDULE_MAX_POINTS,
                                                  &overSetpoints) : 0;

    if (nm != ns) {
        // Разные длины — это не «часть точек отбрось», это ошибка запроса:
        // интерфейс не может знать, какая из сторон верна, а молча взять
        // меньшую означало бы стереть у пользователя часть расписания.
        if (err && errLen) strncpy(err, "minutes and setpoints length mismatch", errLen - 1);
        return false;
    }
    if (nm > TH_SCHEDULE_MAX_POINTS || ns > TH_SCHEDULE_MAX_POINTS ||
        overMinutes || overSetpoints) {
        // Проверено на стенде: девять точек в массиве на восемь раньше
        // читались как корректные восемь, и клиент получал «ok», не зная,
        // что одна его точка исчезла. Переполнение объявляется ошибкой.
        if (err && errLen) strncpy(err, "too many points", errLen - 1);
        return false;
    }

    for (uint8_t i = 0; i < nm; i++) {
        const float mm = minutes[i];
        // Минуты суток вне 0..1439 отбрасываются ЗДЕСЬ, а не в normalize():
        // округлять 25-ю минуту до следующего часа молча нельзя, это
        // изменило бы расписание без спроса. normalize() отбросит точку, и
        // setEntries() сообщит об этом в err.
        //
        // [v3] Проверено на стенде: приведение к uint8_t ДО деления давало
        // (uint8_t)360 = 104, то есть точку «06:00» устройство тихо
        // превращало в «01:44». Расписание из четырёх точек возвращалось как
        // одна с неверным временем, и единственным следом был подозрительный
        // nextChange. Деление и остаток считаются в int, а уже ГОТОВЫЕ час и
        // минута усекаются — обе величины заведомо меньше 60 и 24.
        if (mm >= 0.0f && mm < (float)sched::kMinutesPerDay) {
            sched::splitMinuteOfDay((int)mm, out.e[i].hour, out.e[i].minute);
        } else {
            out.e[i].hour   = 24u;   // заведомо недопустимо -> normalize() выбросит
            out.e[i].minute = 0u;
        }
        out.e[i].setpointCenti = (int16_t)(setpoints[i] * 100.0f);
    }
    out.count = nm;

    if (!out.hasEnabled && !out.hasPoints) {
        if (err && errLen) strncpy(err, "no known fields", errLen - 1);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
//  Разбор настроек MQTT (PUT /api/mqtt)
// ---------------------------------------------------------------------------
//
// Тело — плоский объект, ключи на глубине 1 (как у настроек):
//   {"host":"192.168.1.10","port":1883,"user":"ha","password":"secret",
//    "prefix":"homeassistant","enabled":true}
//
// Правила: строки, не помещающиеся в приёмник, ОТВЕРГАЮТСЯ; порт вне 1..65535
// отвергается; unknown-ключи игнорируются; тело без единого известного ключа
// отвергается как «no known fields». Нормализация (пустой host → enabled=false,
// порт 0 → умолчание, пустой prefix → умолчание) — в SettingsStore::normalizeMqtt,
// чтобы проверка и применение смотрели на одно правило.
bool ThermostatApi::parseMqttJson(const char* body, size_t len,
                                  ParsedMqtt& out, char* err, size_t errLen) {
    // Правила разбора живут в чистом заголовке mqtt/mqtt_cmd.h (нативно
    // тестируются). Здесь только делегирование — второй копии разбора нет.
    return mqttcmd::parseBrokerJson(body, len, out, err, errLen);
}

} // namespace th
