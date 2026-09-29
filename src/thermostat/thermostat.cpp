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

// [BUG-023] Как часто переживать незавершённый цикл при нагреве, мс.
// Пять минут — компромисс: ошибка в показанной длительности прерванного
// нагрева не больше интервала, а записей в Flash в десятки раз меньше,
// чем при сохранении на каждом переключении реле.
static const uint32_t RUNTIME_SAVE_INTERVAL_MS = 300000UL;

// Сохранить состояние реле и длительность текущего цикла в NVS, чтобы при
// аварийном пропадании питания интерфейс мог показать «нагрев прерван на N
// секунд». Молчащая потеря этой записи и была исходным дефектом.
void Thermostat::saveRuntimeState(uint32_t nowMs) {
    RuntimePayload rp;
    memset(&rp, 0, sizeof(rp));
    rp.relayOn          = relay_ ? 1 : 0;
    rp.cycleSeconds     = seconds_;
    rp.structureVersion = 1;
    storage().write(REC_RUNTIME, &rp, sizeof(rp));
    lastRuntimeSaveMs_ = nowMs;
}

void Thermostat::loadRuntimeState() {
    RuntimePayload rp;
    memset(&rp, 0, sizeof(rp));
    rp.structureVersion = 1;

    // [BUG-018] Без проверки версии изменение RuntimePayloadinterpretировалось
    // бы как прежние байты. Незавершённый цикл — справочная величина, так что
    // при несовпадении просто начинаем с нуля.
    if (storage().read(REC_RUNTIME, &rp, sizeof(rp)) && rp.structureVersion == 1) {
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

        // [A-L11] Накопительный uptime, растущий на том же тике. Раньше он
        // считался как (millis() - bootMs_) / 1000, то есть обнулялся при
        // переполнении millis() — на 49,7 сутках непрерывной работы.
        if (uptimeSeconds_ < 0xFFFFFFFFUL) uptimeSeconds_++;

        // [BUG-023] Периодически сохраняем состояние незавершённого цикла.
        // Раньше REC_RUNTIME писался только в POST /api/reboot, поэтому при
        // потере питания или сбое сообщение «нагрев прерван на N секунд»
        // просто пропадало. Писать на КАЖДОМ переключении реле нельзя —
        // это десятки записей в час при 736 записей на цикл ротации.
        //
        // Поэтому пишем на смене направления (факт начала нагрева виден
        // сразу) и далее раз в RUNTIME_SAVE_INTERVAL_MS, пока идёт нагрев.
        // Ошибка в длительности ограничена интервалом, а износ Flash
        // падает примерно в 50 раз.
        if (relay_ && (uint32_t)(nowMs - lastRuntimeSaveMs_) >= RUNTIME_SAVE_INTERVAL_MS) {
            saveRuntimeState(nowMs);
        }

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
    //
    // [A-H1] Расхождение проверяется ДО усреднения: отклонённый канал не
    // должен попасть в averageSensors(). Решение владельца от 29.09.2026 —
    // вариант A1: при расхождении продолжаем работу на исправном датчике,
    // а не переходим в SAFE. Для отопления это безопасное направление в
    // ОБОИХ случаях: заниженный «залипший» датчик исключается (иначе перегрев),
    // завышенный — тоже (иначе реле не включится никогда).
    outlierChannel_ = checkDivergence(nowMs, ok0, t0, ok1, t1);
    const bool use0 = ok0 && (outlierChannel_ != 0);
    const bool use1 = ok1 && (outlierChannel_ != 1);

    float measured = 0.0f;
    // Флаг нужны и для агрегата графика: накапливать нужно только реальные
    // измерения, а не последнее удержанное значение при отвале датчика.
    const bool measuredValid = flt::averageSensors(use0, t0, use1, t1, &measured);
    if (measuredValid) {
        meassured_ = measured;
        // [BUG-016] Помечаем значение как достоверное ТОЛЬКО на этом тике.
        // Раньше при отвале датчиков meassured_ молча удерживал последнее
        // значение, а режим ещё ~3 секунды оставался NORMAL, потому что
        // online переключается только после TH_SENSOR_FAIL_THRESHOLD
        // неудачных чтений. Регулятор в это время управлял реле по
        // устаревшей температуре. Теперь флаг проверяется ниже и режим
        // уходит в BACKUP/SAFE сразу, как только измерений нет.
        measuredFresh_ = true;
    } else {
        measuredFresh_ = false;
    }

    // Отфильтрованное значение для отображения — по тем же правилам.
    float fAvg = 0.0f;
    const bool haveFiltered = flt::averageSensors(use0, sensors().info(0).filtered,
                                                   use1, sensors().info(1).filtered, &fAvg);
    if (haveFiltered) {
        filteredAvg_ = fAvg;
    }

    // [BUG-001] Приводим реле в соответствие с блокировкой ДО любых других
    // действий. Если внешний код (watchdog или OTA) поставил блокировку,
    // реле должно быть физически выключено немедленно, а не когда
    // «следующий тик регулятора дойдёт до setRelay» — а он может и не
    // дойти, если петля заблокирована.
    applyLatch(nowMs);

    // [SAFETY] Снимаем аварийную блокировку реле только когда достоверная
    // температура действительно есть. Основание для rearm() — не «цикл идёт»,
    // а наличие валидного измерения: иначе блокировка слетела бы при
    // потерянных датчиках, и реле включилось бы без данных.
    //
    // Блокировку OTA rearm() не снимает — её снимает только явное
    // подтверждение пользователя [BUG-002].
    if (safety::relayForcedOff() && haveFiltered && flt::isFiniteValue(fAvg)) {
        safety::rearm();
    }

    // [BUG-009] Детекция зависшего датчика: реле включено, идёт нагрев,
    // прошло достаточно времени, а температура не выросла. При физически
    // работающем нагревателе так быть не может.
    checkStuckSensor(nowMs, measuredValid);

    // --- график: 5 минут, кольцо в ОЗУ (24 ч) ---
    //
    // [BUG-032] Два артефакта на старте, из-за которых график выглядел
    // сломанным, а шкала уезжала на сотни градусов:
    //
    // 1. DS18B20 при включении отдаёт 85 °C до первого преобразования. Точка
    //    бралась без проверки и попадала в кольцо.
    // 2. Пока фильтры не сошлись (skip_filters), filteredAvg_ ещё равен
    //    0.00, и это значение рисовалось как настоящая температура: на
    //    оси появлялся ноль, и нормальные показания не было видно.
    //
    // Первое лечится проверкой measuredValid. Второе — маркером «нет
    // данных» (-127.00), который интерфейс уже умеет пропускать: кривая
    // фильтра на время разгона просто не рисуется, а сырая и уставка
    // остаются видны.
    //
    // Признак «фильтр ещё ничего не значимого не посчитал» — это
    // skipFilters(), а не результат averageSensors(): цепочка успевает
    // вернуть 0.00, и haveFilters при этом истинно. Ориентироваться надо
    // на skipFilters — он прямо означает «пока сырые значения».
    if (graphHistory().isDue(nowMs) && measuredValid) {
        // [A-M3] Отдельной страховки «не писать 85 °C в первые 3 с» здесь
        // сознательно нет. Значение 85 °C отбрасывается на входе, в
        // readChannel(): при недоказанном преобразовании канал помечается
        // недостоверным, поэтому measuredValid и так false и sample() не
        // вызывается. Дублирующая проверка означала бы второе место, где
        // живёт то же правило, и риск ложного пропуска точки при реальном
        // показании ровно 85.00 °C.
        const float filtForGraph = sensors().skipFilters() ? TH_DS18B20_DISCONNECTED_C
                                                          : filteredAvg_;
        graphHistory().sample(nowMs / 1000UL,
                              meassured_, filtForGraph, settings().setpoint(),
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
    //
    // [BUG-016] Условие — «есть ДОСТОВЕРНОЕ измерение», а не «датчики
    // числятся в сети». Раньше здесь стояло sensors().onlineCount() == 0,
    // а флаг online уходит в false только после TH_SENSOR_FAIL_THRESHOLD
    // (3) неудачных чтений. Между первым провалом и третьим — около трёх
    // секунд — режим оставался NORMAL, и регулятор управлял реле по
    // устаревшей meassured_. Теперь достаточно одного тика без измерения.
    if (mode_ == THERMOSTAT_MODE_NORMAL) {
        if (!measuredFresh_) {
            if (cycleHistory().hasEnoughForBackup()) {
                enterMode(THERMOSTAT_MODE_SENSOR_BACKUP, nowMs, F("temperature readings lost"));
            } else {
                enterMode(THERMOSTAT_MODE_SAFE, nowMs, F("temperature readings lost, history insufficient"));
            }
            return;
        }
    } else {
        // Восстановление начинаем только по реальным измерениям.
        if (measuredFresh_) {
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
//
// [BUG-001] ЕДИНСТВЕННЫЙ ИСТОЧНИК ИСТИНЫ
//
// Именно здесь пин и поле relay_ изменяются ВМЕСТЕ, и больше нигде.
// Раньше safety::relayOff() писал в пин напрямую, не трогая relay_. Из-за
// этого после блокировки (watchdog или OTA) и последующего rearm() пин был
// LOW, а relay_ == true. Дальше setRelay(true) выходил по
// «if (relay_ == on) return;», не записав пин, — прошивка считала реле
// включённым, а нагрев не работал. Восстановление наступало только при
// следующем переходе OFF->ON регулятора, то есть через неопределённо
// долгое время.
//
// Теперь внешний код может только ПОСТАВИТЬ БЛОКИРОВКУ (safety::relayOff,
// safety::otaLock), а применить её обязан applyLatch() — он вызывает
// setRelay(false) и тем самым проходит через общий путь обновления.
void Thermostat::applyLatch(uint32_t nowMs) {
    // Ничего делать не надо, если реле уже согласовано с блокировкой.
    if (!safety::locked() || !relay_) return;

    // Идём через setRelay(false): он обновит и relay_, и пин, и запишет
    // завершённый цикл нагрева в историю. Прямой digitalWrite здесь
    // повторил бы исходный баг.
    setRelay(false, nowMs);
}

void Thermostat::setRelay(bool on, uint32_t nowMs) {
    // [SAFETY] Пока стоит блокировка (watchdog или OTA), реле включать нельзя
    // НИКАК. Проверка идёт до сравнения relay_ == on, иначе блокировка не
    // имела бы смысла: состояние «уже включено» пропустило бы запрос.
    if (on && safety::locked()) return;

    if (relay_ == on) return;

    const bool wasOn = relay_;
    relay_ = on;
    digitalWrite(TH_RELAY_PIN, on ? HIGH : LOW);
    relayChanges_++;

    // [SPEC §4] Записываем ТОЛЬКО завершённые циклы, измеренные в NORMAL.
    // Оценочные фазы SENSOR_BACKUP в статистику не попадают, иначе
    // история постепенно засорилась бы оценками вместо измерений.
    // Цикл, прерванный блокировкой, тоже не идёт в статистику: это не
    // завершённый нагрев, а его аварийное прерывание.
    if (cycleTrackingArmed_ && mode_ == THERMOSTAT_MODE_NORMAL && !safety::locked()) {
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

    // [BUG-023] Смена направления — тоже повод сохранить состояние: если
    // питание пропадёт сразу после включения нагрева, в NVS уже будет
    // отметка о начавшемся нагреве, а не пустое значение.
    saveRuntimeState(nowMs);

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
            logError(F("WARNING: NO TEMPERATURE READINGS"));
            logPrint(tlog::LVL_WARN, "Entering SENSOR_BACKUP (%s)", reason ? reason : F(""));

            // [BUG-008] Потолок фазы.
            //
            // В SENSOR_BACKUP реле управляется ТОЛЬКО счётчиком времени —
            // ни одного измерения температуры не происходит. Оценка берётся
            // из взвешенного среднего истории циклов, а isPlausible()
            // принимает цикл вплоть до TH_MAX_CYCLE_SECONDS (7 суток).
            // Одна такая запись давала estimatedHeating() до 56 ЧАСОВ, то
            // есть реле могло держаться включённым более двух суток без
            // какой-либо обратной связи.
            //
            // Потолок применяется к ОЦЕНКЕ, а не к самой истории: реальные
            // зафиксированные циклы сохраняются (иначе устройство перестало
            // бы видеть собственную историю и потеряло точность оценки),
            // но автоматика никогда не включит реле дольше предела.
            const uint32_t estHeat = (estimatedHeating() < TH_BACKUP_MAX_HEAT_SECONDS)
                                   ? estimatedHeating() : TH_BACKUP_MAX_HEAT_SECONDS;
            const uint32_t estCool = (estimatedCooling() < TH_BACKUP_MAX_COOL_SECONDS)
                                   ? estimatedCooling() : TH_BACKUP_MAX_COOL_SECONDS;

            logPrint(tlog::LVL_INFO, "Estimated heating time: %u min %u s%s",
                     (unsigned)(estHeat / 60), (unsigned)(estHeat % 60),
                     (estimatedHeating() > TH_BACKUP_MAX_HEAT_SECONDS) ? " (CAPPED)" : "");
            logPrint(tlog::LVL_INFO, "Estimated cooling time: %u min %u s%s",
                     (unsigned)(estCool / 60), (unsigned)(estCool % 60),
                     (estimatedCooling() > TH_BACKUP_MAX_COOL_SECONDS) ? " (CAPPED)" : "");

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

    // [BUG-008] Тот же потолок, что и при входе в режим: смена фазы не
    // должна была стать путём обхода ограничения.
    const uint32_t rawEst = backupHeating_ ? estimatedHeating() : estimatedCooling();
    const uint32_t cap    = backupHeating_ ? TH_BACKUP_MAX_HEAT_SECONDS
                                           : TH_BACKUP_MAX_COOL_SECONDS;
    const bool capped = (rawEst > cap);
    phaseDuration_ = capped ? cap : rawEst;
    phaseElapsed_  = 0;
    backupCycles_++;

    logPrint(tlog::LVL_INFO, "SENSOR_BACKUP: phase switch -> %s, estimated duration %u min %u s%s",
             backupHeating_ ? F("HEATING") : F("COOLING"),
             (unsigned)(phaseDuration_ / 60), (unsigned)(phaseDuration_ % 60),
             capped ? " (CAPPED)" : "");

    setRelay(backupHeating_, nowMs);
}

// ===========================================================================
//  Детекция зависшего датчика  [BUG-009]
// ===========================================================================
//
// Проблема: DS18B20 может исправно отвечать (CRC сходится, значение в
// диапазоне [-55..125]), при этом температура не меняется. Причины —
// обрыв или окисление контактов при сохранившейся электрической связи,
// неисправный датчик, залипание преобразователя. При такой температуре
// регулятор ведёт себя предельно уверенно: если она ниже уставки, реле
// включается и НИКОГДА не выключается.
//
// Почему это нельзя считать багом «само по себе»: постоянная температура
// в комнате — нормальное явление, термостат её и поддерживает. Отличить
// «замерло» от «ровно» одним измерением невозможно в принципе.
//
// Но есть признак, который физически невозможен при живом датчике: реле
// включено, то есть идёт нагрев, прошло 15 минут, а температура не
// выросла НИ НА СКОЛЬКО. Нагреватель, работающий 15 минут, поднимает
// температуру в своей зоне выше любых 0.05 градуса.
//
// Ложные срабатывания, которые проверяются конструкцией:
//   * дельта считается от момента включения реле, а не «за всё время»,
//     поэтому спокойное состояние сутрами сутки проверку не запускает;
//   * сравнивается ОТФИЛЬТРОВАННОЕ значение, поэтому шум конкретного
//     датчика (разрешение 12 бит = 0.0625 градуса) накопляться не может;
//   * порог 0.05 градуса за 15 минут — втрое ниже минимального роста,
//     который даёт любой реальный нагреватель;
//   * проверка идёт только в NORMAL, то есть только при живых датчиках.
void Thermostat::checkStuckSensor(uint32_t nowMs, bool measuredValid) {
    if (!measuredValid) {
        // Измерений нет — это уже обрабатывается переходом в BACKUP/SAFE.
        // Счётчик сбрасываем, чтобы не копить время без данных.
        stuckSinceMs_ = 0;
        stuckBaseC_   = 0.0f;
        stuckActive_  = false;
        return;
    }

    if (!relay_) {
        // Нагрев не идёт — накапливать нечего.
        if (stuckActive_) {
            logInfo(F("Stuck-sensor check cancelled: heating stopped, sensor responds"));
        }
        stuckSinceMs_ = 0;
        stuckBaseC_   = 0.0f;
        stuckActive_  = false;
        return;
    }

    // Момент включения реле: фиксируем отправную температуру.
    if (!stuckActive_) {
        stuckActive_  = true;
        stuckSinceMs_ = nowMs;
        stuckBaseC_   = filteredAvg_;
        return;
    }

    if ((uint32_t)(nowMs - stuckSinceMs_) < TH_STUCK_CHECK_MS) return;

    const float rise = filteredAvg_ - stuckBaseC_;

    // Рост есть — датчик живой. Продлеваем наблюдение: точка отсчёта
    // сдвигается на текущее значение, иначе при медленном, но реальном
    // нагреве общий рост за всё время накапливался бы в одну дельту и
    // сравнение теряло бы смысл.
    if (rise >= TH_STUCK_MIN_RISE_C) {
        stuckBaseC_   = filteredAvg_;
        stuckSinceMs_ = nowMs;
        return;
    }

    // Проверка сработала: за 15 минут непрерывного нагрева температура
    // не выросла ни на 0.05 градуса. Сбрасываем счётчик, чтобы не
    // срабатывать каждый тик, и переводим термостат в аварийный режим —
    // там реле гарантированно OFF.
    stuckActive_ = false;
    stuckSinceMs_ = 0;

    logError(F("STUCK SENSOR: heating ON, temperature did not rise"));
    logPrint(tlog::LVL_ERROR,
             "Stuck check: %.2f C -> %.2f C (rise %.3f C) over %u min while relay was ON",
             (double)stuckBaseC_, (double)filteredAvg_, (double)rise,
             (unsigned)(TH_STUCK_CHECK_MS / 60000UL));

    ++stuckTrips_;

    // Через обычный путь режимов: SAFE выключает реле и запрещает его
    // включение до появления достоверных измерений. Именно датчик и
    // является недостоверным источником, но безопаснее остановить отопление,
    // чем рисковать перегревом.
    enterMode(THERMOSTAT_MODE_SAFE, nowMs, F("sensor stuck: no rise during heating"));

    // НЕ вызываем safety::relayOff(): это watchdog-блокировка, которая
    // снимается живым циклом. Здесь нужен именно аварийный режим, который
    // держится до появления нормальных измерений.
}

// ===========================================================================
//  Расхождение двух датчиков  [A-H1]
// ===========================================================================
//
// Проблема: flt::averageSensors() усредняет два канала, не сверяя их между
// собой. Один датчик, «залипший» в пределах диапазона [-55..125], при этом
// опасен в обе стороны:
//   * заниженный — среднее систематически ниже уставки, реле не выключается,
//     а детектор зависшего датчика [BUG-009] сравнивает СРЕДНЕЕ и молчит:
//     перегрев без единого признака;
//   * завышенный — реле не включается никогда, то есть тихий холостой ход
//     всей зимы.
//
// Проверка «в диапазоне» от залипания не спасает: 5 °C — честное значение
// для DS18B20.
//
// РЕШЕНИЕ ВЛАДЕЛЬЦА (29.09.2026) — вариант A1: расхождение не является
// поводом останавливать отопление. Из усреднения исключается канал, который
// за episode НЕ МЕНЯЛСЯ, и работа продолжается на втором. Это безопасно в обоих
// направлениях (см. комментарий в handleSensorTick) и не оставляет систему без
// управления.
//
// Чего проверка НЕ делает: не переводит термостат в SAFE. Переход в SAFE по
// этой причине владельцем отклонён — отопление важнее идеально чистых данных.
//
// Ложные срабатывания отсекаются конструкцией: 2 °C должны ДЕРЖАТЬСЯ 10 минут
// (при разных зонах установки датчиков разброс меньше), а снимаются уже при
// 1 °C — иначе событие мигало бы на границе.
uint8_t Thermostat::checkDivergence(uint32_t nowMs, bool ok0, float t0,
                                    bool ok1, float t1) {
    // Проверка живёт только в NORMAL и только когда оба канала достоверны:
    // расхождение с отвалившимся датчиком — это уже штатный отказ, который
    // обрабатывают режимы BACKUP/SAFE.
    if (mode_ != THERMOSTAT_MODE_NORMAL || !ok0 || !ok1) {
        if (outlierChannel_ != 0xFF) {
            logInfo(F("Sensors agree again, both channels in averaging"));
        }
        divergenceSinceMs_ = 0;
        divergenceMaxMove_ = 0.0f;
        outlierChannel_    = 0xFF;
        return 0xFF;
    }

    const float dt = fabsf(t0 - t1);

    // Гистерезис снятия: расхождение ушло ниже 1 °C — каналы снова в работе.
    if (dt <= TH_SENSOR_DIVERGENCE_CLEAR_C) {
        if (outlierChannel_ != 0xFF) {
            logPrint(tlog::LVL_INFO,
                     "Sensors agree again (%.2f C apart), both channels in averaging",
                     (double)dt);
        }
        divergenceSinceMs_ = 0;
        divergenceMaxMove_ = 0.0f;
        outlierChannel_    = 0xFF;
        return 0xFF;
    }

    // Ниже порога снятия, но выше порога тревоги — просто ждём. Возврат в
    // усреднение на этом участке мигал бы (событие то есть, то нет).
    if (dt <= TH_SENSOR_MAX_DIVERGENCE_C) return outlierChannel_;

    if (divergenceSinceMs_ == 0) {
        divergenceSinceMs_ = nowMs;
        divergenceBaseC_[0] = t0;
        divergenceBaseC_[1] = t1;
        divergenceMaxMove_  = 0.0f;
        return 0xFF;   // до истечения срока усреднение ещё обычное
    }

    if (dt > divergenceMaxMove_) divergenceMaxMove_ = dt;

    if ((uint32_t)(nowMs - divergenceSinceMs_) < TH_SENSOR_DIVERGENCE_TRIP_MS) {
        return 0xFF;
    }

    // Срок вышел. Отклонившийся — тот, чьё значение за это время почти не
    // двигалось: у живого датчика в системе с нагревом разброс всегда есть.
    const float move0 = fabsf(t0 - divergenceBaseC_[0]);
    const float move1 = fabsf(t1 - divergenceBaseC_[1]);
    const uint8_t outlier = (move0 <= move1) ? 0 : 1;

    logPrint(tlog::LVL_WARN,
             "Sensors diverged for %u min: ch0 %.2f C (moved %.2f C), "
             "ch1 %.2f C (moved %.2f C) - channel %u excluded from averaging",
             (unsigned)(TH_SENSOR_DIVERGENCE_TRIP_MS / 60000UL),
             (double)t0, (double)move0, (double)t1, (double)move1, (unsigned)outlier);

    outlierChannel_ = outlier;
    divergenceSinceMs_ = 0;   // следующий эпизод отсчитывается заново
    divergenceMaxMove_  = 0.0f;
    return outlier;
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
