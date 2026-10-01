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
#include "thermostat/mode_rule.h"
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

void Thermostat::flushRuntimeState(uint32_t nowMs) {
    // [AUD-04] Пишем только когда цикл действительно идёт. Проверка
    // lastRuntimeSaveMs_ отсекает повторный вызов в ту же секунду, а
    // условие relay_ — запись без причины: перезагрузка из веб-интерфейса
    // и так случается редко, лишняя запись Flash тут не нужна.
    if (!relay_ || seconds_ == 0) return;
    if (lastRuntimeSaveMs_ == nowMs) return;
    saveRuntimeState(nowMs);
}

void Thermostat::loadRuntimeState() {    RuntimePayload rp;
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
    // Завышенный — тоже (иначе реле не включится никогда).
    const uint8_t outlier = checkDivergence(nowMs, ok0, t0, ok1, t1);
    const bool use0 = ok0 && (outlier != 0);
    const bool use1 = ok1 && (outlier != 1);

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
        // [AUD-09c] Запоминаем ПОСЛЕДНЕЕ достоверное значение с отметкой
        // времени. В SENSOR_BACKUP обратной связи нет вообще, и без этого
        // запаса автомат не знает, опустилась ли температура: он включал бы
        // реле вслепую даже тогда, когда перед потерей датчиков было уже
        // не холоднее уставки. Значение обновляется только на достоверном
        // измерении, поэтому устареть «само» не может.
        lastTempC_     = measured;
        lastTempValid_ = true;
        lastTempMs_    = nowMs;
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

    // [SAFETY] + [AUD-02] Снимаем аварийную блокировку реле.
    //
    // Основание в NORMAL прежнее: достоверная температура действительно
    // есть. В SENSOR_BACKUP она есть по построению быть не может — ради
    // отсутствия измерений устройство туда и ушло, — а снимать защёлку
    // было некому: единственный её вызов стоял ровно здесь и требовал
    // фильтрованного значения. Итог был такой, что watchdog-защёлка,
    // поставленная полностью законно (петля живости не отметилась дольше
    // TH_SAFETY_LOOP_TIMEOUT_MS), становилась ВЕЧНОЙ: есть температура ->
    // режим NORMAL -> защёлку снимают, нет температуры -> SENSOR_BACKUP ->
    // снять некому. Отопление выключалось до перезагрузки питания.
    //
    // В SENSOR_BACKUP основанием служит живость петли: выполнение этого
    // тика доказывает, что loop() жив, safety::feed() в этом же проходе
    // отметился, и защёлка — хвост от прошлого зависания, а не описание
    // текущего состояния реле.
    //
    // Блокировку OTA rearm() не снимает — её снимает только явное
    // подтверждение пользователя [BUG-002], то есть открытое окно
    // обновления по-прежнему держит реле выключенным.
    {
        mrl::LatchInput li;
        li.forcedOff      = safety::relayForcedOff();
        li.measuredValid  = measuredValid;
        li.haveFiltered   = haveFiltered;
        li.filteredFinite = haveFiltered && flt::isFiniteValue(fAvg);
        li.backupMode     = (mode_ == THERMOSTAT_MODE_SENSOR_BACKUP);
        if (mrl::shouldRearm(li)) safety::rearm();
    }

    // [BUG-009] Детекция зависшего датчика: реле включено, идёт нагрев,
    // прошло достаточно времени, а температура не выросла. При физически
    // работающем нагревателе так быть не может.
    checkStuckSensor(nowMs, measuredValid);

    // [PLAN_SENSOR_HOTSWAP, S5] Датчик в канале заменили: расхождение и
    // детектор залипания хранят показания ПРЕЖНЕГО датчика, и без сброса они
    // дали бы ложное расхождение через 10 минут или ложный трип через 30.
    // Сбрасываем только тот канал, который перепривязался, — второй датчик не
    // трогаем, иначе зря терялось бы наблюдение за ним.
    if (const int8_t rb = sensors().lastReboundChannel(); rb >= 0) {
        onSensorRebound((uint8_t)rb);
        sensors().clearLastReboundChannel();
    }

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
            enterMode(THERMOSTAT_MODE_NORMAL, nowMs, F("valid temperature available"),
                      MODE_REASON_BOOT);
        } else if (cycleHistory().hasEnoughForBackup()) {
            enterMode(THERMOSTAT_MODE_SENSOR_BACKUP, nowMs, F("no sensors, cycle history available"),
                      MODE_REASON_READINGS_LOST);
        } else {
            enterMode(THERMOSTAT_MODE_SAFE, nowMs, F("no sensors and no reliable history"),
                      MODE_REASON_NO_HISTORY);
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
    // устаревшей meassured_.
    //
    // [8.3 п.2] Дебаунс. Раньше достаточно было ОДНОГО тика без измерения,
    // чтобы мгновенно уйти из NORMAL, — при двух датчиках на одной шине это
    // не редкость, а одиночная наводка. Теперь требуется серия подряд
    // (TH_SENSOR_LOSS_DEBOUNCE_TICKS тиков). Внутри окна режим НЕ меняется,
    // а реле удерживается гардом в handleRegulatorTick().
    //
    // Счётчик растёт и в других режимах, чтобы при возврате в NORMAL его
    // не пришлось накапливать заново: это тот же счётчик, что и в API.
    const bool readingsLost = mdb::step(debounce_, measuredValid);

    if (mode_ == THERMOSTAT_MODE_NORMAL) {
        if (readingsLost) {
            if (cycleHistory().hasEnoughForBackup()) {
                enterMode(THERMOSTAT_MODE_SENSOR_BACKUP, nowMs,
                          F("temperature readings lost"), MODE_REASON_READINGS_LOST);
            } else {
                enterMode(THERMOSTAT_MODE_SAFE, nowMs,
                          F("temperature readings lost, history insufficient"),
                          MODE_REASON_NO_HISTORY);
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
// [PLAN_SENSOR_HOTSWAP, S5] Канал получил другого датчика — сбрасываем всё
// состояние, в котором лежат показания ПРЕЖНЕГО.
void Thermostat::onSensorRebound(uint8_t idx) {
    dvg::reset(divergence_);
    stk::reset(stuckState_);
    logPrint(tlog::LVL_INFO,
             "Thermostat: channel %u rebound to a new sensor - divergence and"
             " stuck check reset", (unsigned)idx);
}

void Thermostat::handleRegulatorTick(uint32_t nowMs) {
    // В резервном и аварийном режимах реле ведёт свой автомат.
    if (mode_ != THERMOSTAT_MODE_NORMAL) return;

    // [BUG-039] Проверка залипания держит реле сама — ВСЮ фазу, а не только
    // на тике датчиков, где приходит ACT_FORCE_COOLING.
    //
    // Проверка стоит ПЕРВОЙ, до гарда по свежести измерения: реле не должно
    // оказаться включённым в этой фазе ни при каких обстоятельствах, иначе
    // измерять падение температуры не на чем.
    //
    // Без этой строки регулятор включал реле обратно через 10 с после того,
    // как проверка его гасила, — получалось ~1 с нагрева на каждые 10 с все
    // 15 минут. Датчик не остывал, порог падения не достигался никогда, и
    // любая ложная тревога становилась ACT_STUCK с отключением отопления.
    //
    // Побочный эффект пропуска getResultAt() здесь БЕЗОПАСЕН, и это важно:
    // на первом тике после проверки dt составит ~900 с, поэтому
    // rate * k в GyverRelayPort::compute() уйдёт практически в ноль, и решение
    // реле будет принято по одной температуре. Ровно то же, что при dt = 0.
    // Интегрального члена у регулятора нет (это P+D, термостат.h:80), поэтому
    // накопления (windup) не возникает. Вызывать здесь regulator_.syncInput()
    // НЕ нужно: тот метод существует для обратного случая — большого скачка
    // температуры при МАЛОМ dt (возврат из потери датчиков).
    if (stk::holdsRelayOff(stuckState_)) {
        setRelay(false, nowMs);
        return;
    }

    // [8.3 п.2] На этом тике нет ДОСТОВЕРНОГО измерения — реле удерживаем.
    // Раньше эта проверка стояла только в handleSensorTick(), из-за чего
    // регулятор вёл отопление по meassured_, которая в этот момент была
    // устаревшей на 1-10 секунд. Теперь это самостоятельный дефект (его
    // называет §8.3, но в перечне правок его не было), и он опаснее дебаунса:
    // дебаунс откладывает отключение, а отсутствие гарда позволяло управлять
    // реле по данным, которых уже нет.
    //
    // Своего состояния GyverRelay при этом НЕ теряется: время идёт
    // (getResultAt не вызывается), поэтому при возврате измерений dt будет
    // настоящим, а не накопившимся. Это лучше, чем сбрасывать память
    // производной на каждом пропуске.
    if (!measuredFresh_) return;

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
void Thermostat::enterMode(uint8_t mode, uint32_t nowMs, const __FlashStringHelper* reason,
                          uint8_t reasonCode) {
    if (mode_ == mode) return;

    // Сколько секунд текущая фаза уже отработана. Сохраняем ДО обнуления
    // счётчика: в SENSOR_BACKUP это время засчитывается в текущую фазу,
    // иначе нагрев, шедший уже 20 минут, продлился бы ещё на полный цикл.
    const uint32_t elapsedInPhase = seconds_;

    // [8.3 п.6] Учёт времени, потерянного на аварийном переходе.
    //
    // setRelay() пишет цикл в историю только при mode_ == NORMAL, а
    // переход обнуляет seconds_ ДО вызова setRelay(). Время фазы поэтому
    // не попадало ни в историю, ни в отчёт о прерванном цикле:
    // saveRuntimeState писал cycleSeconds = 0, и потеря была молчаливой.
    // При ложном трипе stuck-детектора это повторялось каждые 15 минут, и
    // история циклов, на которой работает SENSOR_BACKUP, постепенно
    // переставала отражать реальность.
    //
    // В историю обрезанный цикл НЕ пишется (SPEC §4: только завершённые),
    // иначе оценки в SENSOR_BACKUP сместились бы вниз. Но время
    // учитывается отдельным счётчиком и показывается в интерфейсе.
    if (mode_ == THERMOSTAT_MODE_NORMAL && mode != THERMOSTAT_MODE_NORMAL && relay_ &&
        elapsedInPhase > 0) {
        if (lostCycleSeconds_ < 0xFFFFFFFFUL - elapsedInPhase) {
            lostCycleSeconds_ += elapsedInPhase;
        }
    }

    mode_ = mode;
    recovering_      = false;
    recoverySamples_ = 0;
    recoveryHasFirst_= false;
    seconds_         = 0;
    // [8.3 п.5] Причина перехода — для текста тоста в интерфейсе.
    lastModeReason_  = reasonCode;

    switch (mode) {
        case THERMOSTAT_MODE_NORMAL: {
            // Возврат к датчикам: память производной регулятора могла
            // устареть за время работы без датчиков.
            if (flt::isFiniteValue(meassured_)) regulator_.syncInput(meassured_);
            sensors().setSkipFilters(false);
            cycleTrackingArmed_ = true;
            // [8.3 п.2] Возврат к достоверным измерениям сбрасывает и
            // дебаунс потери, и stuck-наблюдение: и то и другое относится
            // к прошлому эпизоду.
            mdb::reset(debounce_);
            stk::reset(stuckState_);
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
            const uint32_t estHeat = mrl::cappedPhaseSeconds(estimatedHeating(),
                                                             TH_BACKUP_MAX_HEAT_SECONDS);
            const uint32_t estCool = mrl::cappedPhaseSeconds(estimatedCooling(),
                                                             TH_BACKUP_MAX_COOL_SECONDS);

            logPrint(tlog::LVL_INFO, "Estimated heating time: %u min %u s%s",
                     (unsigned)(estHeat / 60), (unsigned)(estHeat % 60),
                     mrl::phaseCapped(estimatedHeating(), TH_BACKUP_MAX_HEAT_SECONDS)
                        ? " (CAPPED)" : "");
            logPrint(tlog::LVL_INFO, "Estimated cooling time: %u min %u s%s",
                     (unsigned)(estCool / 60), (unsigned)(estCool % 60),
                     mrl::phaseCapped(estimatedCooling(), TH_BACKUP_MAX_COOL_SECONDS)
                        ? " (CAPPED)" : "");

            // Фаза, в которой мы находимся, определяется текущим состоянием
            // реле: если нагрев шёл — продолжаем нагрев, и наоборот.
            // Уже отработанное время текущей фазы засчитывается, чтобы не
            // удлинять цикл (elapsedInPhase = seconds_ на момент входа).
            backupHeating_ = relay_;

            // [AUD-09c] Но входить в нагрев нельзя, если последнее
            // достоверное значение уже не ниже уставки. Иначе реле осталось
            // бы включённым на полный цикл (до двух часов) без единого
            // измерения — ровно тот случай, ради которого введено это
            // правило. Сравнение сделано ДО вычисления phaseDuration_, иначе
            // длительность считалась бы для нагрева, которого не будет.
            //
            // Гасить реле нужно ЗДЕСЬ, а не в handleBackupTick(): обе точки
            // входа в enterMode() заканчиваются return'ом до автоматики
            // резерва, то есть без этой строки реле дошло бы до следующего
            // тика (~1 с) включённым — как раз с отменой, о которой здесь
            // объявлено.
            if (backupHeating_ && !mrl::mayHeatInBackup(true, true, lastTempValid_,
                                                       lastTempC_, settings().setpoint())) {
                backupHeating_ = false;
                setRelay(false, nowMs);
                logPrint(tlog::LVL_WARN,
                         "SENSOR_BACKUP: entry forced to COOLING - last measured %.2f C "
                         "is not below setpoint %.2f C",
                         (double)lastTempC_, (double)settings().setpoint());
            }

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
//
// ---------------------------------------------------------------------------
//  [AUD-02] Фаза и реле обязаны совпадать ФАКТИЧЕСКИ
// ---------------------------------------------------------------------------
// setRelay() молча отказывает, если стоит защёлка (safety::locked()), и
// возвращается, ничего не сделав. Раньше автомат этого не замечал:
// backupHeating_ оставался true, фаза нагрева продолжала идти по таймеру,
// а реле физически было выключено. Итог был двойным:
//
//   * интерфейс показывал «фаза нагрева» при выключенном реле — то есть
//     врал ровно в том состоянии, в котором пользователь ищет причину;
//   * при снятии защёлки через минуту реле включалось, хотя история
//     ничего не подтверждала.
//
// Теперь после каждого setRelay() замысел сверяется с фактом, и нагрев,
// который включить не дали, не тикает и не показывается.
//
// ---------------------------------------------------------------------------
//  [AUD-09c] Нагрев отменяется, если уже не холодно
// ---------------------------------------------------------------------------
// В резервном режиме обратной связи нет вообще. Если последнее достоверное
// значение температуры не ниже уставки, греть нельзя ни при каких условиях:
// температура не опустилась, а автомат пошёл бы нагревать вслепую ещё до двух
// часов. Отмена действует и на УЖЕ идущую фазу нагрева, а не только на
// следующую: иначе оставшиеся минуты фазы грели бы впустую.
void Thermostat::handleBackupTick(uint32_t nowMs) {
    const uint32_t setpoint = settings().setpoint();

    // [BUG-044] Ручной режим — реле выключено и фаза ЗАМОРОЖЕНА.
    //
    // Раньше autoMode читался только в handleRegulatorTick(), а тот выходит по
    // «mode_ != NORMAL» на первой строке: в SENSOR_BACKUP до проверки дело не
    // доходило, и резервный автомат продолжал включать нагрев по таймеру
    // истории циклов, пока владелец считал регулирование выключенным.
    //
    // Фаза не тикает намеренно: переключатель это пауза, а не сброс цикла.
    // Иначе при возврате в автоматический режим устройство продолжило бы
    // нагрев с середины фазы, рассчитанной вслепую.
    if (mrl::manualModeHoldsRelayOff(settings().autoMode())) {
        if (relay_ || backupHeating_) {
            backupHeating_ = false;
            setRelay(false, nowMs);
            // Фаза обязана совпадать с фактическим реле [AUD-02]: иначе
            // интерфейс показывал бы нагрев при выключенном реле.
            syncBackupPhase(nowMs);
        }
        // Признак ставится ВСЕГДА, а не только в ветке выше. Иначе состояние
        // «регулирование выключено, фаза стоит» было бы неотличимо от
        // «регулирование выключено, фаза и так не идёт», а интерфейс показывал
        // бы замершие часы без единого признака причины.
        if (!backupSuspended_) {
            backupSuspended_ = true;
            logPrint(tlog::LVL_WARN,
                     "Manual mode: SENSOR_BACKUP heating suspended (autoMode=off),"
                     " relay held OFF, phase frozen");
        }
        return;
    }
    // Ветка ниже в этой же функции снимет признак.
    backupSuspended_ = false;

    // [AUD-09c] Отмена действует и на ИДУЩЕЙ фазе, а не только на следующей:
    // оставшиеся минуты отменённого нагрева грели бы впустую.
    if (backupHeating_ && !mrl::mayHeatInBackup(true, relay_, lastTempValid_,
                                                lastTempC_, setpoint)) {
        backupHeating_ = false;
        if (phaseElapsed_ > 0) phaseElapsed_--;
        logPrint(tlog::LVL_WARN,
                 "SENSOR_BACKUP: heating cancelled - last measured %.2f C is not below "
                 "setpoint %.2f C (measured %u s ago), relay held OFF",
                 (double)lastTempC_, (double)setpoint,
                 (unsigned)((uint32_t)(nowMs - lastTempMs_) / 1000UL));
    }

    if (phaseElapsed_ < 0xFFFFFFFFUL) phaseElapsed_++;

    if (phaseElapsed_ < phaseDuration_) {
        // Фаза ещё идёт — удерживаем реле в текущем состоянии.
        setRelay(backupHeating_, nowMs);
        syncBackupPhase(nowMs);
        return;
    }

    // Фаза завершена -> переключение.
    backupHeating_ = !backupHeating_;

    // [AUD-09c] Только что отменённый нагрев не должен воскреснуть через
    // фазу охлаждения «по расписанию»: если температура не опустилась ниже
    // уставки, ждать следующей фазы нагрева незачем.
    if (backupHeating_ && lastTempValid_ && !(lastTempC_ < setpoint)) {
        backupHeating_ = false;
    }

    // [BUG-008] Тот же потолок, что и при входе в режим: смена фазы не
    // должна была стать путём обхода ограничения.
    const uint32_t rawEst = backupHeating_ ? estimatedHeating() : estimatedCooling();
    const uint32_t cap    = backupHeating_ ? TH_BACKUP_MAX_HEAT_SECONDS
                                           : TH_BACKUP_MAX_COOL_SECONDS;
    const bool capped = mrl::phaseCapped(rawEst, cap);
    phaseDuration_ = mrl::cappedPhaseSeconds(rawEst, cap);
    phaseElapsed_  = 0;
    backupCycles_++;

    logPrint(tlog::LVL_INFO, "SENSOR_BACKUP: phase switch -> %s, estimated duration %u min %u s%s",
             backupHeating_ ? F("HEATING") : F("COOLING"),
             (unsigned)(phaseDuration_ / 60), (unsigned)(phaseDuration_ % 60),
             capped ? " (CAPPED)" : "");

    setRelay(backupHeating_, nowMs);
    syncBackupPhase(nowMs);
}

// [AUD-02] Сверка замысла автомата с фактическим состоянием реле.
//
// Вызывается после каждого setRelay() в резервном режиме. Если реле не
// подчинилось (защёлка), фаза приводится к факту: иначе автомат продолжал бы
// считать нагрев, которого нет. Заодно откатывается отсчёт времени текущего
// тика — фаза, которая не идёт, не должна доходить до конца.
void Thermostat::syncBackupPhase(uint32_t nowMs) {
    if (backupHeating_ == relay_) return;

    const bool wasHeating = backupHeating_;
    backupHeating_ = relay_;

    // Тик, на котором реле не выполнило команду, фазой не засчитывается.
    if (phaseElapsed_ > 0) phaseElapsed_--;

    logPrint(tlog::LVL_WARN,
             "SENSOR_BACKUP: relay held OFF by safety latch, %s phase suppressed",
             wasHeating ? F("HEATING") : F("COOLING"));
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
// ---------------------------------------------------------------------------
// ЧТО БЫЛО СЛОМАНО (подтверждено владельцем 30.09.2026)
// ---------------------------------------------------------------------------
// Сбой происходил РОВНО на 15-й минуте непрерывного нагрева, то есть по
// TH_STUCK_CHECK_MS. Датчики были исправны: failCount, crcErrors и busErrors
// не росли, показания обновлялись. Три независимых дефекта:
//
//   1. РОСТ СЧИТАЛСЯ ПО СРЕДНЕМ (filteredAvg_), а не по каналам. Залипший
//      канал маскируется вторым, и наоборот: еле ползущий канал в паре со
//      стоящим давал ложный трип при нормальном регулировании.
//   2. ОДНА СТАДИЯ. Идея «реле включено -> должно расти» физически
//      асимметрична: нагрев инерционен (датчик в стороне радиатора, вода,
//      тёплый пол), и рост меньше 0.05 °C за 15 минут там недостижим при
//      полностью живом датчике. Охлаждение после OFF реле, наоборот,
//      отвечает быстро на любом исправном датчике.
//   3. НЕ БЫЛО ЯВНОЙ ПРОВЕРКИ mode_ == NORMAL, хотя комментарий выше её
//      утверждал. В SENSOR_BACKUP реле включается по таймеру при вполне
//      валидных измерениях, и детектор обвинил бы датчик там, где виноват
//      автомат резерва.
//
// Последствия ложного трипа были шире, чем сам трип: реле гасло на 6-8 с,
// цикл обрывался (enterMode обнуляет seconds_ ДО setRelay, а тот пишет
// историю только при mode_ == NORMAL), и всё повторялось каждые 15 минут.
//
// ---------------------------------------------------------------------------
// ЧТО СТАЛО
// ---------------------------------------------------------------------------
// Правило целиком вынесено в stuck.h и проверяется нативным тестом — здесь
// только состояние и вызовы. Проверка двухстадийная: TH_STUCK_CHECK_MS нагрева
// без роста -> принудительный OFF -> TH_STUCK_VERIFY_MS на падение. Упало ->
// ложная тревога засчитана, работаем дальше. Не упало -> SAFE.
//
// Порог 0.05 °C сохранён (решение владельца 30.09.2026): сравнение идёт по
// выходу Median3 -> Kalman, за 1800 отсчётов фильтры гасят дребезг целиком,
// и «лишние» 0.05 °C из шума не набираются.
void Thermostat::checkStuckSensor(uint32_t nowMs, bool measuredValid) {
    // [8.3 п.7] Наблюдение ведётся ТОЛЬКО в NORMAL. Пункт 3 выше: в
    // SENSOR_BACKUP реле управляется таймером, и рост/падение там ничего
    // не значат — детектор обвинил бы датчик в том, что виноват резервный
    // автомат. При выходе из NORMAL состояние сбросится и здесь, и в
    // enterMode() при возврате.
    const bool trackable = (mode_ == THERMOSTAT_MODE_NORMAL) && measuredValid;

    // Значения берём у каждого канала ОТДЕЛЬНО: правило в stuck.h
    // сравнивает их попарно со своими отсчётами, а не со средним.
    const bool  ok0 = sensors().channelOnline(0) && sensors().info(0).lastReadValid;
    const bool  ok1 = sensors().channelOnline(1) && sensors().info(1).lastReadValid;
    const float t0  = ok0 ? sensors().info(0).filtered : 0.0f;
    const float t1  = ok1 ? sensors().info(1).filtered : 0.0f;

    const stk::Action act =
        stk::step(stuckState_, trackable, relay_, ok0, t0, ok1, t1, nowMs);

    switch (act) {
        case stk::ACT_NONE:
            break;

        case stk::ACT_FORCE_COOLING: {
            // Рост не обнаружен за TH_STUCK_CHECK_MS. В SAFE НЕ идём:
            // сначала проверяем датчик охлаждением, потому что нагрев
            // инерционен, а остывание — нет.
            //
            // Реле выключается ПРИНУДИТЕЛЬНО. Для залипшего-низкого датчика
            // (самый опасный случай: реле включено и не выключается) это
            // единственный способ вообще добраться до проверки.
            //
            // cycleTrackingArmed_ снимается ДО setRelay, иначе обрезанный
            // нагрев записался бы в историю как завершённый цикл и оценки
            // SENSOR_BACKUP сместились бы вниз. Позже, при возврате в
            // NORMAL, флаг восстанавливается в enterMode().
            //
            // [BUG-039] Лог — только на переходе в фазу. Раньше строка
            // печаталась на каждом тике, то есть 900 одинаковых записей за
            // 15 минут: они топили в порту всё остальное (в том числе пары
            // !RELAY ON!/OFF! с той же неисправности) и ничего не добавляли.
            // Признак перехода — sinceMs, равный текущему времени: фаза
            // выставляет его один раз, при входе (stuck.h).
            if (stuckState_.sinceMs == nowMs) {
                logPrint(tlog::LVL_WARN,
                         "Stuck check: no rise over %u min while relay was ON "
                         "(base ch0 %.3f C, ch1 %.3f C) - forcing %u min of cooling to confirm",
                         (unsigned)(TH_STUCK_CHECK_MS / 60000UL),
                         (double)stuckState_.base0, (double)stuckState_.base1,
                         (unsigned)(TH_STUCK_VERIFY_MS / 60000UL));
            }
            cycleTrackingArmed_ = false;
            setRelay(false, nowMs);
            break;
        }

        case stk::ACT_STUCK: {
            // Окно охлаждения вышло, температура не упала ни на порог.
            // Датчик заморожен: показания не зависят ни от нагрева, ни от
            // охлаждения.
            logError(F("STUCK SENSOR: no rise while heating, no fall while cooling"));
            logPrint(tlog::LVL_ERROR,
                     "Stuck confirmed: no fall over %u min of forced cooling",
                     (unsigned)(TH_STUCK_VERIFY_MS / 60000UL));

            // Через обычный путь режимов: SAFE выключает реле и запрещает его
            // включение до появления достоверных измерений. Именно датчик и
            // является недостоверным источником, но безопаснее остановить
            // отопление, чем рисковать перегревом.
            //
            // НЕ вызываем safety::relayOff(): это watchdog-блокировка,
            // которая снимается живым циклом. Здесь нужен именно аварийный
            // режим, который держится до появления нормальных измерений.
            enterMode(THERMOSTAT_MODE_SAFE, nowMs,
                      F("sensor stuck: no rise while heating, no fall while cooling"),
                      MODE_REASON_SENSOR_STUCK);
            break;
        }
    }

    // Ложная тревога засчитывается самим правилом (stk::falseAlarms), лог
    // здесь: по нему видно, что пороги надо подбирать по фактическому
    // изменению температуры на стенде.
    if (stuckState_.falseAlarms > lastFalseAlarmLogged_) {
        lastFalseAlarmLogged_ = stuckState_.falseAlarms;
        logPrint(tlog::LVL_WARN,
                 "Stuck check cleared: temperature fell during forced cooling "
                 "(false alarm #%lu) - sensor is alive, no stuck re-check for %u min",
                 (unsigned long)stuckState_.falseAlarms,
                 (unsigned)(TH_STUCK_COOLDOWN_MS / 60000UL));
    }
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

uint32_t Thermostat::divergenceSeconds() const {
    return dvg::secondsOf(divergence_, millis());
}

uint8_t Thermostat::checkDivergence(uint32_t nowMs, bool ok0, float t0,
                                    bool ok1, float t1) {
    // Правило вынесено в divergence.h: в нём уже была ошибка, из-за которой
    // исключение канала жило один тик из десяти минут, а нативный тест —
    // единственный способ не повторить её. Здесь остаются только чтение
    // показаний, журнал переходов и передача состояния в усреднение.
    const bool trackable = (mode_ == THERMOSTAT_MODE_NORMAL) && ok0 && ok1;
    const bool wasExcluded = divergence_.excluded;

    dvg::step(divergence_, trackable, t0, t1, nowMs,
              TH_SENSOR_MAX_DIVERGENCE_C, TH_SENSOR_DIVERGENCE_CLEAR_C,
              TH_SENSOR_DIVERGENCE_TRIP_MS);

    if (!trackable || !divergence_.excluded) {
        // Расхождение кончилось: сообщаем, если канал был исключён.
        if (wasExcluded) {
            logInfo(F("Sensors agree again, both channels in averaging"));
        }
        return 0xFF;
    }

    if (!wasExcluded) {
        const float move0 = fabsf(t0 - divergence_.base0);
        const float move1 = fabsf(t1 - divergence_.base1);
        logPrint(tlog::LVL_WARN,
                 "Sensors diverged for %u min: ch0 %.2f C (moved %.2f C), "
                 "ch1 %.2f C (moved %.2f C) - channel %u excluded from averaging",
                 (unsigned)(TH_SENSOR_DIVERGENCE_TRIP_MS / 60000UL),
                 (double)t0, (double)move0, (double)t1, (double)move1,
                 (unsigned)divergence_.channel);
    }

    return divergence_.channel;
}

// ===========================================================================
//  Восстановление после возврата датчиков [SPEC §6]
// ===========================================================================
void Thermostat::handleRecovery(uint32_t nowMs) {
    if (!recovering_) {
        recovering_       = true;
        recoverySamples_  = 0;
        recoveryHasFirst_ = false;

        // [AUD-08] Явное состояние реле на время восстановления.
        //
        // Раньше здесь стоял только `return`, и реле оставалось ровно в том
        // состоянии, в каком его оставил аварийный режим: в SENSOR_BACKUP это
        // означало до двух часов непрерывного нагрева вслепую, и статус был
        // «восстановление датчиков» — то есть по внешнему виду всё выглядело
        // штатно. Ровно то же делает проверка охлаждением у stuck-детектора,
        // и по той же причине: измерений для оценки ещё нет, а греть по
        // устаревшей фазе нельзя.
        //
        // Через SENSOR_RECOVERY_SAMPLES (3 тика) реле снимет
        // enterMode(NORMAL) и регулятор продолжит работу по живым данным.
        if (relay_) {
            logWarn(F("Sensor recovery started: relay forced OFF until readings are stable"));
            setRelay(false, nowMs);
        }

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
    enterMode(THERMOSTAT_MODE_NORMAL, nowMs, F("sensors stable"),
              MODE_REASON_RECOVERY_DONE);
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

// [AUD-02] Защёлка стоит, а снять её некому.
//
// Правило вынесено в mode_rule.h и проверяется нативным тестом: цена
// этого состояния — отопление, выключенное до перезагрузки питания.
bool Thermostat::latchWithoutData() const {
    return mrl::latchWithoutData(safety::relayForcedOff(), measuredFresh_);
}

} // namespace th
