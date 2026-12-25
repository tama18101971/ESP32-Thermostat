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
#include <string.h>
#include "temperature/temperature.h"
#include "settings/settings.h"
#include "history/history.h"
// [H-01] Медиана истории нагрева для порога длительности нагрева в
// stuck-детекторе. Арифметика вынесена в этот чистый заголовок, чтобы
// нативный тест проверял тот же код, что работает в прошивке (как с оценкой
// длительности фазы [AUD-07]).
#include "history/cycle_estimate.h"
#include "safety/safety.h"
#include "../filters/filters.h"
#include "thermostat/mode_rule.h"
// [AUD-02 14.10] Правило взвода записи истории циклов — чистое, как и
// stuck.h: нативный тест проверяет тот же код, что работает в прошивке.
#include "thermostat/cycle_arm.h"
#include "clock/clock.h"
#include "schedule/schedule.h"
#include "log.h"
#include "port/board.h"
#if TH_BLE_USE
#include "ble/ble_service.h"
#endif
#if TH_FREEZE_PROTECT
#include "port/sys.h"   // sysChipTempC: кристалл как последний источник комнатной
#include "port/crypto.h"
#endif

#include "port/atomic.h"

namespace th {

// The web task reads both durations from a single snapshot.
static port::Atomic<uint32_t> s_relayUsageMinutes{0};

RelayUsageMinutes Thermostat::relayUsageMinutes() const {
    const uint32_t packed = s_relayUsageMinutes.load();
    return {static_cast<uint16_t>(packed), static_cast<uint16_t>(packed >> 16)};
}

Thermostat& thermostat() {
    static Thermostat instance;
    return instance;
}

const char* thermostatModeName(uint8_t mode) {
    switch (mode) {
        case THERMOSTAT_MODE_NORMAL:        return "NORMAL";
        case THERMOSTAT_MODE_SENSOR_BACKUP: return "SENSOR BACKUP";
        case THERMOSTAT_MODE_SAFE:          return "SAFE MODE";
#if TH_FREEZE_PROTECT
        case THERMOSTAT_MODE_FREEZE:        return "FREEZE";
#endif
        default:                            return "BOOT";
    }
}

// ===========================================================================
//  Инициализация
// ===========================================================================
bool Thermostat::begin(uint32_t nowMs) {
#if TH_BLE_USE
    blePrefVersion_ = ble::service().preferenceVersion();
    src::setPreferred(srcSel_, ble::service().preferredBle());
#endif
    lastSensorTickMs_ = nowMs;
    lastRelayTickMs_  = nowMs;
    // [SPEC §7] ШАГ 1: реле выключено. Пином управляет safety до вызова
    // begin(), здесь состояние лишь подтверждается.
    relay_ = false;
    port::boardSetRelay(false);
    relayUsage_.begin(millis());
    s_relayUsageMinutes.store(0);

    // ШАГ 2: параметры регулятора из NVS.
    //
    // [v3] Уставка берётся у расписания, а не напрямую из Settings. Ядро при
    // этом НЕ знает, откуда уставка: schedule() либо отдаёт её из расписания,
    // либо (расписание выключено, пусто, либо время неизвестно) отдаёт ручную
    // Settings::setpoint(). Ни одна строка регулирования ниже не меняется.
    regulator_.setpoint   = schedule().activeSetpoint(settings().setpoint());
    regulator_.hysteresis = settings().hysteresis();
    // k в порту держим нулём: «заглядывание вперёд» считает lookahead.h
    // (k × TH_K_HORIZON_S секунд) и подаёт результат как input. Сам порт
    // не изменён — побитовые тесты эквивалентности остаются валидными.
    // Пользовательское значение k (0..1) живёт в Settings и ездит в UI/API.
    regulator_.k          = 0.0f;
    regulator_.input      = 0.0f;
    // prevTime и prevInput остаются равными 0 — как в оригинале, где
    // GyverRelay создаётся глобально с prevTime = 0, prevInput = 0.
    // laState_ не примингуется: первый тик predict() сделает это сам и
    // сдвига не даст (см. lookahead.h).

    // ШАГ 3: состояние реле и незавершённого цикла из прошлой сессии.
    loadRuntimeState();
#if TH_FREEZE_PROTECT
    const auto offset = port::sysLoadFreezeOffset();
    freezeCalibration_.load(offset.centiC, offset.quantized);
    uint8_t bootId[8];
    port::randomBytes(bootId, sizeof(bootId));
    for (size_t i = 0; i < sizeof(bootId); ++i) {
        snprintf(freezeBootId_ + 2 * i, 3, "%02x", static_cast<unsigned>(bootId[i]));
    }
    publishFreezeSnapshot(nowMs);
#endif

    // ШАГ 4: обнаружение датчиков.
    bool anyDevice = sensors().begin(nowMs);
    if (!anyDevice) {
        LOG_E("SENSOR", "no DS18B20 devices on bus");
    }

    // ШАГ 5: первое преобразование. DS18B20 при включении отдаёт 85 °C,
    // поэтому до окончания первого реального преобразования реле
    // принудительно удерживается выключенным, а температура не
    // передаётся регулятору.
    bootReadyMs_ = nowMs + TH_TICK_SENSOR_MS + TH_DS18B20_CONVERSION_MS;
    mode_ = THERMOSTAT_MODE_BOOT;

    LOG_I("CORE", "boot ready in %u ms", (unsigned)bootReadyMs_);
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
    if (runtimeSavePending_ && (uint32_t)(nowMs - lastRuntimeAttemptMs_) < TH_TICK_SENSOR_MS) return;
    lastRuntimeAttemptMs_ = nowMs;
    RuntimePayload rp;
    memset(&rp, 0, sizeof(rp));
    rp.relayOn          = relay_ ? 1 : 0;
    rp.cycleSeconds     = seconds_;
    // [D-07] Момент начала ТЕКУЩЕЙ фазы (включение реле — начало нагрева,
    // выключение — начало охлаждения) — отдельная величина, а не вычисляемое
    // «конец минус длительность». Правка часов посреди цикла (SNTP выставил
    // время с расхождением в минуты) сдвинула бы вычисленное начало на
    // величину правки, и в истории появился бы цикл, который длится 20 минут,
    // а на часах идёт с 19:56 до 20:14. Поле занимает бывший reserved2: размер
    // записи и её версия не изменились, а в записях прежней прошивки там
    // ноль — то есть «начало неизвестно». Прежняя прошивка при выключенном
    // реле писала сюда 0, поэтому восстановление даёт на старых записях тот
    // же результат, что и раньше: миграция не нужна.
    rp.cycleStartEpoch  = cycleStartEpoch_;
    rp.structureVersion = 1;
    runtimeSavePending_ = !storage().write(REC_RUNTIME, &rp, sizeof(rp));
    if (!runtimeSavePending_) lastRuntimeSaveMs_ = nowMs;
}

bool Thermostat::flushRuntimeState(uint32_t nowMs) {
    // [AUD-04] Пишем только когда цикл действительно идёт. Проверка
    // lastRuntimeSaveMs_ отсекает повторный вызов в ту же секунду, а
    // условие relay_ — запись без причины: перезагрузка из веб-интерфейса
    // и так случается редко, лишняя запись Flash тут не нужна.
    if (!runtimeSavePending_ && (!relay_ || seconds_ == 0 || lastRuntimeSaveMs_ == nowMs)) return true;
    saveRuntimeState(nowMs);
    return !runtimeSavePending_;
}

void Thermostat::loadRuntimeState() {    RuntimePayload rp;
    memset(&rp, 0, sizeof(rp));
    rp.structureVersion = 1;

    // [BUG-018] Без проверки версии изменение RuntimePayloadinterpretировалось
    // бы как прежние байты. Незавершённый цикл — справочная величина, так что
    // при несовпадении просто начинаем с нуля.
    if (storage().read(REC_RUNTIME, &rp, sizeof(rp)) && rp.structureVersion == 1) {
        interrupted_ = rp.cycleSeconds;
        // Начало прерванной фазы, если прошивка его записала. Дальше оно
        // не используется напрямую, но сохраняется: прерванный цикл в
        // статистику не идёт, и подменять ему ничего нельзя.
        //
        // [D-07] Метка описывает НАЧАЛО ТЕКУЩЕЙ фазы (нагрева при включённом
        // реле, охлаждения при выключенном), поэтому восстанавливается ВСЕГДА:
        // перезагрузка посреди охлаждения не должна терять его начало — фаза
        // продолжится после загрузки и будет записана по её завершении.
        // Прежняя прошивка при выключенном реле писала сюда 0, так что на
        // старых записях результат ровно тот же, что и раньше.
        cycleStartEpoch_ = rp.cycleStartEpoch;
        if (rp.relayOn) {
            // [SPEC §4] Незавершённый цикл НЕ учитывается в истории.
            // Только информируем: нагрев был прерван перезагрузкой.
            LOG_W("CYCLE",
                  "previous session ended mid-heating after %u s - cycle NOT counted",
                  (unsigned)interrupted_);
        } else if (rp.cycleSeconds > 0) {
            LOG_I("CYCLE",
                  "previous session ended mid-cooling after %u s - cycle NOT counted",
                  (unsigned)interrupted_);
        }
    }
}

// ===========================================================================
//  Основной цикл
// ===========================================================================
void Thermostat::update(uint32_t nowMs) {
#if TH_FREEZE_PROTECT
    serviceFreezeRelay(nowMs);
#endif
    // --- тик датчиков: 1 с [ORIGINAL timer1000] ---
    const uint32_t sensorElapsedMs = (uint32_t)(nowMs - lastSensorTickMs_);
    if (sensorElapsedMs >= TH_TICK_SENSOR_MS) {
        // Сохраняем фазу периодического тика и учитываем все прошедшие
        // секунды. Сам опрос шины остаётся одним вызовом: повторять чтение
        // датчика задним числом нельзя, а длительности должны идти по millis.
        const uint32_t elapsedTicks = sensorElapsedMs / TH_TICK_SENSOR_MS;
#if TH_FREEZE_PROTECT
        if (elapsedTicks > 1) freezeControl_.resetCold();
#endif
        lastSensorTickMs_ += elapsedTicks * TH_TICK_SENSOR_MS;

        // [ORIGINAL] Секунды длительности реле и uptime наверстывают паузу.
        seconds_ = (elapsedTicks > 0xFFFFFFFFUL - seconds_)
                       ? 0xFFFFFFFFUL : seconds_ + elapsedTicks;

        // [A-L11] Накопительный uptime, растущий на том же тике. Раньше он
        // считался как (millis() - bootMs_) / 1000, то есть обнулялся при
        // переполнении millis() — на 49,7 сутках непрерывной работы.
        uptimeSeconds_ = (elapsedTicks > 0xFFFFFFFFUL - uptimeSeconds_)
                             ? 0xFFFFFFFFUL : uptimeSeconds_ + elapsedTicks;

        relayUsage_.advance(millis());
        const auto usage = relayUsage_.minutes();
        s_relayUsageMinutes.store((uint32_t{usage.off} << 16) | usage.on);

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
        if (runtimeSavePending_ ||
            (relay_ && (uint32_t)(nowMs - lastRuntimeSaveMs_) >= RUNTIME_SAVE_INTERVAL_MS)) {
            saveRuntimeState(nowMs);
        }

        handleSensorTick(nowMs);
#if TH_FREEZE_PROTECT
        publishFreezeSnapshot(nowMs);
#endif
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
#if TH_FREEZE_PROTECT
    freezeChip_ = port::sysSampleChipTempCentiC();
    freezeReference_ = fz::missing;
    if (freezeChip_ == fz::missing) fz::countEvent(freezeChipErrors_);
#endif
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
    // [AUD-01] Игнорируемый канал исключается из усреднения: его замороженные
    // показания не должны попадать ни в регулирование, ни в измерение. При
    // активном игноре проверка расхождения бессмысленна (один канал выведен,
    // сравнивать нечего), поэтому она не запускается, а её состояние сбрасывается.
    uint8_t outlier = 0xFF;
#if TH_BLE_USE
    // D1: пока регулятор ведёт по BLE, проверки DS18B20 приостановлены, их
    // наблюдения сброшены. Маска игнорирования каналов (AUD-01) сохраняется:
    // она переживает и это, и возврат на DS18B20.
    const bool ds18Track = (srcSel_.active != src::Kind::kBle);
#else
    const bool ds18Track = true;
#endif
    if (ignoredChannels_ == 0 && ds18Track) {
        outlier = checkDivergence(nowMs, ok0, t0, ok1, t1);
    } else {
        dvg::reset(divergence_);
    }
    const bool use0 = channelUsable(0) && (outlier != 0);
    const bool use1 = channelUsable(1) && (outlier != 1);

    float measured = 0.0f;
    // Флаг нужны и для агрегата графика: накапливать нужно только реальные
    // измерения, а не последнее удержанное значение при отвале датчика.
    const bool measuredValid = flt::averageSensors(use0, t0, use1, t1, &measured);
    const uint8_t dsOnline = sensors().onlineCount();
#if TH_BLE_USE
    // Выбор активного источника и переход входа регулятора (план §6).
    // DS18B20-значение считается ровно как раньше; меняется только то, что
    // попадает в meassured_.
    //
    const bool bleLive = ble::service().preferredLive(nowMs);
    bleNewTick_ = ble::service().takeNewSample();
    blePreferredLive_ = bleLive;

    // Выбор пользователя живёт в BLE-службе (она знает MAC и свежесть), а
    // селектор — здесь. Версия выбора — единственная точка синхронизации:
    // немедленный переход возможен только если датчик был жив В МОМЕНТ
    // выбора, иначе обязано пройти восстановление (60 с / 3 измерения).
    const uint8_t pv = ble::service().preferenceVersion();
    if (pv != blePrefVersion_) {
        blePrefVersion_ = pv;
        src::setPreferred(srcSel_, ble::service().preferredBle(), bleLive);
    }

    src::Input sin;
    sin.ds18Valid    = measuredValid;
    sin.bleLive      = bleLive;
    sin.bleNewSample = bleNewTick_;
    sin.nowMs        = nowMs;
    const src::Output sout = src::step(srcSel_, sin);

    bool  activeValid = false;
    float activeTarget = 0.0f;
    if (sout.active == src::Kind::kBle) {
        activeValid  = bleLive;
        activeTarget = ble::service().preferredValue();
    } else if (sout.active == src::Kind::kDs18b20) {
        activeValid  = measuredValid;
        activeTarget = measured;
    }

    // Смена МАС внутри BLE — это смена физического датчика, хотя Kind тот же.
    // Без этого вход прыгнул бы на новое значение мгновенно (xfer видит
    // sourceChanged=false), и регулятор мог бы переключить реле. Заставляем
    // xfer идти от текущего выхода; восстановление после потери начинаем
    // заново, иначе счётчик сэмплов остался бы от прежнего датчика.
    if (srcSel_.blePreferred) {
        const uint8_t* pm = ble::service().preferredMac();
        if (pm) {
            if (bleMacValid_ && memcmp(bleMac_, pm, 6) != 0) {
                if (srcSel_.active == src::Kind::kBle) xferState_.active = true;
                if (srcSel_.restoring) {
                    srcSel_.restoring = false;
                    srcSel_.restoreSamples = 0;
                }
            }
            memcpy(bleMac_, pm, 6);
            bleMacValid_ = true;
        }
    } else {
        bleMacValid_ = false;
    }

    const uint32_t rawXferDt = xferTickSet_
        ? (uint32_t)(nowMs - lastXferTickMs_)
        : (uint32_t)TH_TICK_SENSOR_MS;
    lastXferTickMs_ = nowMs;
    xferTickSet_ = true;
    // После блокировки loop не переносим весь долгий разрыв в один шаг
    // ограничения скорости: допускаем не больше двух обычных интервалов.
    const uint32_t maxXferDt = 2UL * (uint32_t)TH_TICK_SENSOR_MS;
    const uint32_t xferDt = rawXferDt > maxXferDt ? maxXferDt : rawXferDt;
    const xfer::Output xout = xfer::step(xferState_, sout.active, activeValid,
                                         activeTarget, xferDt);
    if (sout.switched) {
        // Смена источника: память производной lookahead относится к прежнему
        // источнику. Иначе линейный переход дал бы ложный rate × горизонт.
        la::reset(laState_, xout.value, nowMs);
    }

    meassured_ = xout.value;
    measuredFresh_ = xout.valid;
    if (measuredFresh_) {
        lastTempC_     = xout.value;
        lastTempValid_ = true;
        lastTempMs_    = nowMs;
    }

    ble::service().setActiveView(sout.active == src::Kind::kBle,
                                 sout.restoring,
                                 (sout.active == src::Kind::kBle)
                                     ? ble::service().preferredMac()
                                     : nullptr);
#else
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
#endif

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
        // Достоверность считается по АКТИВНОМУ источнику: при работе от BLE
        // DS18B20 может отсутствовать, и защёлка иначе не снималась бы никогда.
        li.measuredValid  = measuredFresh_;
        li.haveFiltered   = haveFiltered;
        li.filteredFinite = haveFiltered && flt::isFiniteValue(fAvg);
        li.backupMode     = (mode_ == THERMOSTAT_MODE_SENSOR_BACKUP);
#if TH_FREEZE_PROTECT
        li.freezeReady = (mode_ == THERMOSTAT_MODE_FREEZE || mode_ == THERMOSTAT_MODE_SAFE) &&
                         freezeEstimate() != fz::missing;
#endif
        if (mrl::shouldRearm(li)) {
#if TH_FREEZE_PROTECT
            if (li.freezeReady) freezeControl_.pause(nowMs);
#endif
            safety::rearm();
        }
    }

    // [BUG-009] Детекция зависшего датчика: реле включено, идёт нагрев,
    // прошло достаточно времени, а температура не выросла. При физически
    // работающем нагревателе так быть не может.
    //
    // [AUD-01] Запоминаем режим ДО детектора: если вердикт сменил его на этой
    // же секунде (оба канала заморожены → BACKUP/SAFE), запускать recovery
    // нельзя. measuredFresh_ посчитан ДО применения маски игнора, и для
    // замороженных каналов он уже недостоверен; без этого гейта recovery
    // запускается один раз, застревает в recovering_/skipFilters и врёт в UI.
    const uint8_t modeBeforeStuck = mode_;
#if TH_BLE_USE
    // D1: вердикты залипания относятся к DS18B20 и не применяются, пока
    // регулятор ведёт по BLE. Передаём trackable=false — правило само сбросит
    // фазы и таймеры, а маска игнорирования каналов останется.
    checkStuckSensor(nowMs, measuredValid && ds18Track);
#else
    checkStuckSensor(nowMs, measuredValid);
#endif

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
    // Запись и метка используют один слот накопительного uptime. Если на
    // границе нет достоверной температуры, слот можно заполнить позднее.
    if (measuredFresh_ && graphHistory().needsSample(uptimeSeconds_)) {
        // [A-M3] Отдельной страховки «не писать 85 °C в первые 3 с» здесь
        // сознательно нет. Значение 85 °C отбрасывается на входе, в
        // readChannel(): при недоказанном преобразовании канал помечается
        // недостоверным, поэтому measuredValid и так false и sample() не
        // вызывается. Дублирующая проверка означала бы второе место, где
        // живёт то же правило, и риск ложного пропуска точки при реальном
        // показании ровно 85.00 °C.
        const float filtForGraph = sensors().skipFilters() ? TH_DS18B20_DISCONNECTED_C
                                                          : filteredAvg_;
        // [v3] На графике рисуется ДЕЙСТВУЮЩАЯ уставка, а не ручная: иначе
        // линия уставки расходилась бы с тем, по чему на самом деле
        // работал регулятор, и переход по расписанию на графике выглядел бы
        // как скачок температуры.
        //
        graphHistory().sample(uptimeSeconds_,
                              meassured_, filtForGraph,
                              schedule().activeSetpoint(settings().setpoint()),
                              relay_, mode_);
    }

    // --- накопление часового агрегата для истории в Flash [SPEC §13] ---
    // Идёт раз в секунду, а не раз в 5 минут: агрегат должен видеть
    // температуру на всём часе, иначе в минимуме/максимуме остались бы
    // только значения, попавшие в 5-минутную сетку.
    graphHistory().accumulateHour(measuredFresh_, meassured_, relay_, nowMs);

    // --- начальная инициализация режима ---
    if (mode_ == THERMOSTAT_MODE_BOOT) {
        if ((int32_t)(nowMs - bootReadyMs_) < 0) {
            return;   // реле остаётся выключенным
        }
        const uint8_t online = dsOnline;
#if TH_BLE_USE
        // Предпочтительный BLE может быть жив уже к моменту выхода из BOOT
        // (сценарий выбора до первого тика). После перезагрузки предпочтение
        // всегда DS18B20, поэтому обычно эта ветка не срабатывает.
        const bool bleBoot = srcSel_.blePreferred && ble::service().preferredLive(nowMs);
#else
        const bool bleBoot = false;
#endif
        if (online >= 1 || bleBoot) {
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
    // Потеря измерений определяется по АКТИВНОМУ источнику, а не по DS18B20:
    // при работе от BLE отсутствие DS18B20 — штатное состояние, и прежний
    // критерий выбивал NORMAL в SAFE через 4 с после каждого восстановления.
    const bool readingsLost = mdb::step(debounce_, measuredFresh_);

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
    } else if (mode_ == modeBeforeStuck) {
        // Восстановление начинаем только по реальным измерениям и только
        // если режим НЕ сменился на этом тике вердиктом залипания [AUD-01].
        if (measuredFresh_) {
#if TH_FREEZE_PROTECT
            freezeControl_.resetCold();
#endif
            handleRecovery(nowMs);
            return;
        }
    }

    if (!measuredFresh_ && recovering_) {
        recovering_ = false;
        recoverySamples_ = 0;
        recoveryHasFirst_ = false;
    }

#if TH_FREEZE_PROTECT
    if (mode_ == THERMOSTAT_MODE_NORMAL) {
        calibrateFreeze(nowMs, use0, use1, fAvg);
    } else if (handleFreezeTick(nowMs)) {
        return;
    }
#endif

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
    // [AUD-01] Замена датчика снимает игнор именно этого канала: у нас новое
    // физическое место, и прежний вывод «канал замёрз» к нему не относится.
    // Второй канал остаётся игнорированным, если был: его судьба решается
    // собственной заменой или перезагрузкой.
    const uint8_t bit = (uint8_t)(1u << idx);
    if (ignoredChannels_ & bit) {
        ignoredChannels_ &= (uint8_t)~bit;
        LOG_I("SENSOR", "channel %u un-ignored: sensor replaced", (unsigned)idx);
    }
    dvg::reset(divergence_);
    stk::reset(stuckState_);
    LOG_I("SENSOR",
          "channel %u rebound to a new sensor - divergence and stuck check reset",
          (unsigned)idx);
}

// [AUD-01] Канал участвует в регулировании. Единая точка правила «в сети +
// валидное измерение + не в липком игноре»: держим её в одном месте, иначе
// усреднение, детектор залипания и восстановление разойдутся (именно так
// игнорируемый канал мог бы снова влиять на решение вернуться в NORMAL).
bool Thermostat::channelUsable(uint8_t idx) const {
    if (ignoredChannels_ & (uint8_t)(1u << (idx & 1))) return false;
    return sensors().channelOnline(idx) && sensors().info(idx).lastReadValid;
}

// [AUD-01] Общий вход в дозированный режим по вердикту детектора залипания.
// Политика одна на обе ветки (ACT_IGNORE и ACT_STUCK): взвести маску игнора и,
// если покрыты оба канала, войти в SENSOR_BACKUP (или SAFE без истории).
void Thermostat::applyStuckVerdict(uint32_t nowMs) {
    ignoredChannels_ |= stuckState_.verdictMask;
    if (ignoredChannels_ == 0x03) {
        enterMode(cycleHistory().hasEnoughForBackup()
                      ? THERMOSTAT_MODE_SENSOR_BACKUP
                      : THERMOSTAT_MODE_SAFE,
                  nowMs, F("both sensors confirmed stuck"),
                  MODE_REASON_SENSOR_STUCK);
    }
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
    if (!settings().autoMode()) {
        setRelay(false, nowMs);
        return;
    }
    if (!measuredFresh_) return;

    const Settings s = settings().get();
    // [v3] Единственное место, где ядро получает уставку. Раньше здесь стояло
    // s.setpoint напрямую; теперь это activeSetpoint(), который возвращает
    // расписание, когда оно действует, и то же s.setpoint, когда нет.
    // Расписание меняет ТОЛЬКО уставку: решение о реле по-прежнему принимает
    // штатный алгоритм ниже, со своим гистерезисом, фильтрами и минимальным
    // интервалом переключения.
    regulator_.setpoint   = schedule().activeSetpoint(s.setpoint);
    regulator_.hysteresis = s.hysteresis;
    // k порта всегда 0: предсказание (k × TH_K_HORIZON_S секунд вперёд)
    // считает lookahead.h и подаётся как input. Порт не изменён.
    regulator_.k          = 0.0f;

    // [ORIGINAL]
    //   regulator.input = meassured;
    //   relayStatus = regulator.getResult();
    //   digitalWrite(RELAY_PIN, (boolean)relayStatus);
    //
    // «Заглядывание вперёд»: input — это meassured_, сдвинутый на
    // rate_EMA × (k × TH_K_HORIZON_S) вперёд по времени (с ограничением
    // TH_K_MAX_OFFSET_C). При k = 0 сдвига нет — чистый гистерезис оригинала.
#if TH_BLE_USE
    if (xferState_.active) {
        // Пока вход движется к новому источнику с ограниченной скоростью,
        // производная lookahead постоянна и, умноженная на горизонт, упирается
        // в TH_K_MAX_OFFSET_C. Это сместило бы регулятор относительно
        // фактического значения — на время перехода предсказание выключено.
        la::reset(laState_, meassured_, nowMs);
    }
#endif
    regulator_.input = la::predict(meassured_, s.k, laState_, nowMs,
                                   TH_K_HORIZON_S, TH_K_RATE_TAU_S,
                                   TH_K_MAX_OFFSET_C);
    const bool want = regulator_.getResultAt(nowMs);

    // Гард минимального цикла: регулятор не переключает реле чаще, чем раз
    // в TH_MIN_RELAY_INTERVAL_S (в сборках 300 с = 5 минут — антидребезг,
    // решение владельца от 20.10.2026; запасное значение в config.h — 1200 с).
    // Стоит ЗДЕСЬ, а не в setRelay(): аварийные пути (stuck,
    // SAFE, watchdog, OTA, ручной режим) и SENSOR_BACKUP зовут setRelay()
    // напрямую и гард не проходят — они всегда должны суметь погасить реле.
    // Пропуск этого тика не теряет состояние порта: getResultAt() уже вызван,
    // время и память производной обновились (см. комментарий выше про dt).
    if (want != relay_ &&
        !la::regSwitchAllowed(regSwitchedOnce_, nowMs, lastRegSwitchMs_,
                              TH_MIN_RELAY_INTERVAL_S)) {
        return;
    }

    const bool before = relay_;
    setRelay(want, nowMs);
    // Считаем только ПЕРЕКЛЮЧЕНИЯ РЕГУЛЯТОРА: если setRelay() отказал
    // (защёлка безопасности), состояние не изменилось и таймер не двинется —
    // иначе отказ «съедал» бы окно и следующее легитимное переключение
    // откладывалось бы ещё на 20 минут.
    if (relay_ != before) {
        lastRegSwitchMs_ = nowMs;
        regSwitchedOnce_ = true;
    }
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
#if TH_FREEZE_PROTECT
    serviceFreezeRelay(nowMs);
#endif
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
    if (on && (safety::locked() || !settings().autoMode() || recovering_)) return;

    if (relay_ == on) return;

    const bool wasOn = relay_;
    if (!port::boardSetRelay(on)) return;
    relay_ = on;
#if TH_FREEZE_PROTECT
    if (!on) freezeControl_.relayOff(nowMs, mode_ == THERMOSTAT_MODE_SENSOR_BACKUP);
    else if (mode_ == THERMOSTAT_MODE_FREEZE) freezeControl_.relayOn(nowMs);
#endif
    relayUsage_.setRelay(on, millis());
    relayChanges_++;

    // [D-07] Метка начала принадлежит ФАЗЕ, а не реле: у цикла две фазы
    // (нагрев и охлаждение), и у каждой своё начало. Фиксируется здесь, в
    // момент перехода реле, и переживает пропадание питания вместе с
    // RuntimePayload. Записать её вычислением «конец минус длительность»
    // нельзя: правка часов посреди цикла (SNTP с расхождением в минуты)
    // сдвинула бы дату начала на величину правки, и цикл длиной 20 минут в
    // истории выглядел бы как идущий с 19:56 до 20:14.
    //
    // Одно чтение часов на переход: закрытие предыдущей фазы и начало новой
    // — один и тот же момент, разные чтения разошлись бы на секунду.
    //
    // Прежняя ошибка: метка ставилась ТОЛЬКО при включении реле и гасилась
    // при выключении. Цикл охлаждения пишется при СЛЕДУЮЩЕМ включении реле,
    // то есть уже после того, как метку перезаписал свежий «сейчас» — и
    // охлаждение уходило в историю с началом, равным своему концу (он же
    // старт следующего нагрева). Найдено на стенде 03.10.2026, воспроизведено
    // на скриншоте 10.10.2026.
    const uint32_t transitionEpoch = clock().timeValid() ? clock().epochUtc() : 0u;
    const uint32_t closedPhaseStart = cycleStartEpoch_;   // начало закрывшейся фазы
    cycleStartEpoch_ = transitionEpoch;                   // начало начавшейся фазы

    // [SPEC §4] Записываем ТОЛЬКО завершённые циклы, измеренные в NORMAL.
    // Оценочные фазы SENSOR_BACKUP в статистику не попадают, иначе
    // история постепенно засорилась бы оценками вместо измерений.
    // Цикл, прерванный блокировкой, тоже не идёт в статистику: это не
    // завершённый нагрев, а его аварийное прерывание.
    if (cycleTrackingArmed_ && settings().autoMode() && mode_ == THERMOSTAT_MODE_NORMAL && !safety::locked()) {
        // [v3] Момент окончания цикла — тот же переход реле, что и выше:
        // одно чтение часов на оба события (закрытие фазы и начало новой),
        // иначе длительность и метки описывали бы разные моменты.
        //
        // Если времени нет (ни RTC, ни сети), передаётся 0: цикл в историю
        // попадает с полной длительностью, но без даты. Лучше отсутствие даты,
        // чем выдуманная: SENSOR_BACKUP от длительности не зависит, и
        // выдуманная дата была бы единственным, что сломало бы ему работу.
        const uint32_t endEpoch = transitionEpoch;
        // [D-07] Начало — захваченное значение метки закрывшейся фазы: у
        // нагрева это момент его включения, у охлаждения — момент его
        // выключения. Не «конец минус длительность»: правка часов посреди
        // цикла иначе сдвинула бы дату начала на величину правки.
        const uint32_t startEpoch = closedPhaseStart;
        if (wasOn) {
            lastHeating_ = seconds_;
            cycleHistory().addHeating(seconds_, nowMs, endEpoch, startEpoch);
        } else {
            lastCooling_ = seconds_;
            cycleHistory().addCooling(seconds_, nowMs, endEpoch, startEpoch);
        }
    }

    // [ORIGINAL] seconds = 0 при смене состояния реле.
    seconds_ = 0;
    // Метка начала остаётся жить: она теперь описывает НАЧАВШУЮСЯ фазу и
    // понадобится, когда эта фаза закроется следующим переходом реле.
    // Гасить её при выключении нельзя именно поэтому: цикл охлаждения
    // писался бы потом с началом, равным своему концу.

    // [BUG-023] Смена направления — тоже повод сохранить состояние: если
    // питание пропадёт сразу после перехода реле, в NVS уже будет отметка о
    // начавшейся фазе (нагреве или охлаждении), а не пустое значение.
    saveRuntimeState(nowMs);

    // [BUG-045] Строка не должна печатать измерение, которого нет.
    //
    // setRelay() зовётся из всех режимов, а meassured_ в резерве не
    // обновляется: после холодного старта он равен нулю, и строка писала
    // «!RELAY ON! Measured: 0.00» — то есть выдавала ОТСУТСТВИЕ данных за
    // честное показание. Ровно то, что блок 3 аудита требует не делать в
    // интерфейсе, только в журнале, куда и ходят искать причину отказа.
    //
    // Здесь нужны не «защитные» сравнения, а понимание, что значат данные.
    // Три случая, три разных ответа:
    //
    //   * измерения в сессии не было вовсе — печатаем отсутствие, а не ноль;
    //   * измерение было, но режим не NORMAL — значение настоящее и СТАРОЕ,
    //     печатаем его вместе с возрастом: «25.78 (stale 41s)»;
    //   * NORMAL и измерение есть — значение свежее.
    //
    // В не-NORMAL добавляется режим: там реле ведёт не регулятор, а автомат по
    // таймеру, и «Setpoint: 24.50» рядом с ним читается как «греет, потому что
    // ниже уставки», что в резерве неверно.
    //
    // Строки NORMAL остаются ПОБАЙТОВО прежними: их ищут и сравнивают между
    // прогонами, и смена формата рвёт преемственность журналов. Поэтому режим
    // дописывается суффиксом, а не отдельной веткой.
    //
    // Литералы здесь намеренно без F(): vsnprintf читает %s обычным указателем,
    // а PROGMEM-строка лежит в .irom0.text, и обращение к ней обычной
    // инструкцией даёт Exception (3).
    char measured[64];
    if (!lastTempValid_) {
        snprintf(measured, sizeof(measured), "none (no reading this session)");
    } else if (mode_ != THERMOSTAT_MODE_NORMAL) {
        snprintf(measured, sizeof(measured), "%.2f (stale %us)",
                 (double)meassured_,
                 (unsigned)((uint32_t)(nowMs - lastTempMs_) / 1000UL));
    } else {
        snprintf(measured, sizeof(measured), "%.2f", (double)meassured_);
    }

    // " [SENSOR BACKUP]" — 16 символов плюс завершающий нуль.
    char where[24];
    if (mode_ == THERMOSTAT_MODE_NORMAL) {
        where[0] = '\0';
    } else {
        snprintf(where, sizeof(where), " [%s]", thermostatModeName(mode_));
    }

    // k печатаем из Settings, а не из regulator_: в порту k теперь всегда 0
    // (предсказание считает lookahead.h), а в журнале владельцу нужно видеть
    // своё значение 0..1. Тело строки !RELAY не меняется — его ищут и
    // сравнивают между прогонами (serial_watch.ps1, [BUG-045]).
    LOG_I("CORE", "!RELAY %s! Measured: %s%s, Setpoint: %.2f, Hysteresis: %.2f, k: %.2f",
          on ? "ON" : "OFF", measured, where,
          (double)regulator_.setpoint, (double)regulator_.hysteresis,
          (double)settings().k());
}

// ===========================================================================
//  Переходы между режимами
// ===========================================================================
void Thermostat::enterMode(uint8_t mode, uint32_t nowMs, const __FlashStringHelper* reason,
                          uint8_t reasonCode) {
    if (mode_ == mode) return;

    // Сколько секунд текущая фаза уже отработана. Сохраняем ДО обнуления
    // счётчика: при входе в SENSOR_BACKUP после нагрева это нижняя граница
    // длительности фазы, которую ещё нельзя взять из завершённой истории.
    const uint32_t elapsedInPhase = seconds_;
    const uint8_t  prevMode       = mode_;
    const bool     relayWasOn     = relay_;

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

    const bool fromFreeze = mode_ == THERMOSTAT_MODE_FREEZE;
    mode_ = mode;
    recovering_      = false;
    recoverySamples_ = 0;
    recoveryHasFirst_= false;
    seconds_         = 0;
    // [8.3 п.5] Причина перехода — для текста тоста в интерфейсе.
    lastModeReason_  = reasonCode;

    switch (mode) {
        case THERMOSTAT_MODE_NORMAL: {
#if TH_FREEZE_PROTECT
            freezeCalibration_.select({});
            freezeControl_.resetCold();
#endif
            // Возврат к датчикам: память производной регулятора могла
            // устареть за время работы без датчиков.
            if (flt::isFiniteValue(meassured_)) regulator_.syncInput(meassured_);
            // Та же участь памяти предсказания lookahead.h: prevInput старый,
            // и первый тик дал бы ложный rate. Сброс здесь же, рядом с
            // syncInput — эти два состояния обязаны жить одной жизнью.
            if (flt::isFiniteValue(meassured_)) la::reset(laState_, meassured_, nowMs);
            sensors().setSkipFilters(false);
            cycleTrackingArmed_ = true;
            // [8.3 п.2] Возврат к достоверным измерениям сбрасывает и
            // дебаунс потери, и stuck-наблюдение: и то и другое относится
            // к прошлому эпизоду.
            mdb::reset(debounce_);
            stk::reset(stuckState_);
            LOG_I("CORE", "Mode: NORMAL (%s)", reason ? reason : F(""));
            break;
        }

        case THERMOSTAT_MODE_SENSOR_BACKUP: {
            // [AUD-01] «Нет измерений» и «оба датчика заморожены» — разные
            // причины одного режима. Раньше строка всегда говорила «no
            // temperature readings», и по журналу залипание было неотличимо
            // от отказа шины — а это ровно то, ради чего различают причины.
            if (reasonCode == MODE_REASON_SENSOR_STUCK) {
                LOG_E("SENSOR", "both sensors confirmed stuck");
            } else {
                LOG_E("SENSOR", "no temperature readings");
            }
            LOG_W("SENSOR", "entering SENSOR_BACKUP (%s)", reason ? reason : F(""));

            // [C-02] Расписание фаз выбирается ОДИН раз, здесь.
            //
            // Вход потерял уставку из целых [C-01] и правило «не холодно —
            // не греть» [AUD-09c]: оба опирались на величины, которые в
            // резерве не обновляются никогда, и потому замыкались в лавину
            // «нагрев отменён навсегда». Разбор — в mode_rule.h.
            //
            // Длительности берутся из ВЗВЕШЕННОЙ ОЦЕНКИ истории (решение
            // владельца 16.10.2026 — возврат к алгоритму до 01.10.2026):
            // усреднение до пяти последних циклов с весами 1..5 и отброс
            // выбросов по медиане [AUD-07]. Одна аномальная фаза (открытое
            // окно, отказ другого котла) не становится расписанием на весь
            // эпизод отказа — этим оценка и отличается от «ровно последнего
            // цикла», на который режим опирался с 01.10.2026.
            //
            // Потолок [BUG-008] остаётся внутри backupSchedule(): оценка тоже
            // может быть длиннее потолка фазы, и тогда автоматика держала бы
            // реле включённым дольше любой разумной границы.
            //
            // Последний завершённый цикл уже учтён как нижняя граница в
            // estimatedHeating()/estimatedCooling(). Здесь добавляется
            // незавершённая фаза: история пишется только на переходе реле,
            // поэтому фаза, шедшая в момент отказа датчиков, в массивах
            // отсутствует. Её elapsedInPhase — нижняя граница реальной
            // длительности, поэтому поднимаем оценку фазы до неё, но не выше
            // соответствующего потолка.
            const uint32_t baseHeat = estimatedHeating();
            const uint32_t baseCool = estimatedCooling();
            const uint32_t pendingHeat =
                (prevMode == THERMOSTAT_MODE_NORMAL && relayWasOn && lastTempValid_)
                    ? elapsedInPhase : 0u;
            const uint32_t pendingCool =
                (prevMode == THERMOSTAT_MODE_NORMAL && !relayWasOn && lastTempValid_)
                    ? elapsedInPhase : 0u;
            const uint32_t effHeat = cyc::withPhaseFloor(
                baseHeat, pendingHeat, TH_BACKUP_MAX_HEAT_SECONDS);
            const uint32_t effCool = cyc::withPhaseFloor(
                baseCool, pendingCool, TH_BACKUP_MAX_COOL_SECONDS);

            const mrl::BackupSchedule sched = mrl::backupSchedule(
                    lastTempValid_,
                    effHeat, effCool,
                    TH_BACKUP_MAX_HEAT_SECONDS, TH_BACKUP_MAX_COOL_SECONDS,
                    TH_BACKUP_COLD_HEAT_SECONDS, TH_BACKUP_COLD_COOL_SECONDS);

            backupHeatSeconds_ = sched.heatingSeconds;
            backupCoolSeconds_ = sched.coolingSeconds;
            backupColdStart_   = !lastTempValid_;

            if (backupColdStart_) {
                LOG_I("SENSOR",
                      "no reading this session - fixed schedule %u min heating"
                      " / %u min cooling, history not used",
                      (unsigned)(TH_BACKUP_COLD_HEAT_SECONDS / 60UL),
                      (unsigned)(TH_BACKUP_COLD_COOL_SECONDS / 60UL));
            } else {
                if (pendingHeat > 0 && effHeat > baseHeat) {
                    LOG_I("SENSOR",
                          "unfinished heating %u s raises estimate %u s -> %u s",
                          (unsigned)elapsedInPhase, (unsigned)baseHeat,
                          (unsigned)effHeat);
                }
                if (pendingCool > 0 && effCool > baseCool) {
                    LOG_I("SENSOR",
                          "unfinished cooling %u s raises estimate %u s -> %u s",
                          (unsigned)elapsedInPhase, (unsigned)baseCool,
                          (unsigned)effCool);
                }
                LOG_I("SENSOR",
                      "weighted estimate over history - heating %u min %u s%s,"
                      " cooling %u min %u s%s",
                      (unsigned)(sched.heatingSeconds / 60),
                      (unsigned)(sched.heatingSeconds % 60),
                      mrl::phaseCapped(effHeat,
                                       TH_BACKUP_MAX_HEAT_SECONDS) ? " (CAPPED)" : "",
                      (unsigned)(sched.coolingSeconds / 60),
                      (unsigned)(sched.coolingSeconds % 60),
                      mrl::phaseCapped(effCool,
                                       TH_BACKUP_MAX_COOL_SECONDS) ? " (CAPPED)" : "");
            }

            // [C-02] Фаза в резерве — СЛЕДУЮЩАЯ, а не текущая.
            //
            // Датчики пропали на фазе охлаждения -> включаем нагрев, и наоборот:
            // оборванную фаза считаем отработавшей, потому что сколько именно
            // она отработала, при потере датчиков узнать нельзя. Продолжение
            // текущей фазы (как было) означало бы нагрев, начатый в неизвестный
            // момент, а это ровно та величина, которую правило [AUD-09c] и
            // пыталось ограничить — только ценой вечной блокировки.
            //
            // Холодный старт отличается: там о фазе сказать нечего вовсе
            // (реле выключено принудительно), поэтому решение принимает
            // backupEntryPhaseHeating() — фиксированный нагрев 30 мин.
            backupHeating_ = !fromFreeze && mrl::backupEntryPhaseHeating(relay_, lastTempValid_);

            const uint32_t entrySeconds = backupHeating_ ? backupHeatSeconds_
                                                        : backupCoolSeconds_;
            phaseDuration_ = fromFreeze && entrySeconds < TH_FREEZE_PAUSE_S
                                 ? TH_FREEZE_PAUSE_S : entrySeconds;
            LOG_I("SENSOR",
                  "relay was %s at loss -> entry phase %s for %u min %u s",
                  relay_ ? "ON (heating)" : "OFF (cooling)",
                  backupHeating_ ? "HEATING" : "COOLING",
                  (unsigned)(phaseDuration_ / 60), (unsigned)(phaseDuration_ % 60));

            // elapsedInPhase в таймер новой фазы не засчитывается: это время
            // уже учтено в оценке нагрева выше, а расписание новой фазы
            // начинается с нуля.
            phaseElapsed_  = 0;
            phaseStartMs_  = nowMs;
            phaseRunning_  = fromFreeze;
            backupSuspended_ = false;
            backupCycles_  = 0;
            cycleTrackingArmed_ = true;
            break;
        }

#if TH_FREEZE_PROTECT
        case THERMOSTAT_MODE_FREEZE: {
            LOG_W("FREEZE", "entered, room estimate %.2f C", freezeEstimate() / 100.0);
            fz::countEvent(freezeEntries_);
            freezeControl_.resetCold();
            cycleTrackingArmed_ = false;
            break;
        }
#endif

        case THERMOSTAT_MODE_SAFE: {

            LOG_E("SAFE", "SAFE MODE entered, relay forced OFF");
            LOG_E("SAFE", "reason: %s", reason ? reason : F(""));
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
//  [C-02] Нагрев не отменяется по устаревшему показанию
void Thermostat::handleBackupTick(uint32_t nowMs) {
    if (!settings().autoMode() || safety::locked()) {
        setRelay(false, nowMs);
        phaseRunning_ = false;
        backupSuspended_ = true;
        return;
    }

    if (phaseRunning_ && relay_ == backupHeating_) {
        phaseElapsed_ = (uint32_t)(nowMs - phaseStartMs_) / 1000UL;
        if (phaseElapsed_ < phaseDuration_) return;
        backupHeating_ = !backupHeating_;
        phaseDuration_ = backupHeating_ ? backupHeatSeconds_ : backupCoolSeconds_;
        backupCycles_++;
    }

#if TH_FREEZE_PROTECT
    if (backupHeating_ && freezeControl_.pauseRemaining(nowMs)) {
        phaseRunning_ = false;
        backupSuspended_ = true;
        return;
    }
#endif
    setRelay(backupHeating_, nowMs);
    // Start timing only after the requested phase has actually begun.
    phaseRunning_ = relay_ == backupHeating_;
    backupSuspended_ = !phaseRunning_;
    phaseElapsed_ = 0;
    phaseStartMs_ = nowMs;
}

#if TH_FREEZE_PROTECT

void Thermostat::calibrateFreeze(uint32_t nowMs, bool use0, bool use1, float filtered) {
    // Маска совпадает с агрегатом filtered этого тика. Вердикт или перепривязка
    // после расчёта агрегата могут сделать его непригодным для калибровки.
    if ((use0 && !channelUsable(0)) || (use1 && !channelUsable(1))) return;

    fz::Reference ref;
    ref.dsMask = flt::isFiniteValue(filtered) ? (use0 ? 1 : 0) | (use1 ? 2 : 0) : 0;
#if TH_BLE_USE
    ref.source = fz::referenceSource(ref.dsMask, blePreferredLive_);
#else
    ref.source = fz::referenceSource(ref.dsMask, false);
#endif
    bool fresh = false;
    float room = NAN;
    if (ref.source == fz::Source::Ds18b20) {
        const auto& s0 = sensors().info(0);
        const auto& s1 = sensors().info(1);
        bool live = false;
        float bleRoom = 0;
#if TH_BLE_USE
        live = blePreferredLive_;
        if (live) bleRoom = ble::service().preferredValue();
#endif
        if (!fz::consistentReference(ref.dsMask, s0.filtered, s1.filtered, live, bleRoom)) {
            freezeCalibration_.select({});
            fz::countEvent(freezeCalibration_.rejected);
            return;
        }
        if (use0) memcpy(ref.address, s0.rom, sizeof(s0.rom));
        if (use1) memcpy(ref.address + sizeof(s0.rom), s1.rom, sizeof(s1.rom));
        fresh = (!use0 || s0.lastOkMs == nowMs) && (!use1 || s1.lastOkMs == nowMs);
        room = filtered;
    }
#if TH_BLE_USE
    else if (ref.source == fz::Source::Ble) {
        ble::service().preferredMacCopy(ref.address);
        fresh = bleNewTick_;
        room = ble::service().preferredValue();
    }
#endif
    freezeCalibration_.select(ref);
    if (!fresh) return;
    if (flt::isFiniteValue(room)) freezeReference_ = static_cast<int32_t>(lroundf(room * 100.0f));
    if (!safety::locked()) {
        freezeCalibration_.observe(nowMs, uptimeSeconds_, freezeChip_, freezeReference_);
    }
}

int32_t Thermostat::freezeEstimate() const {
    return freezeCalibration_.estimate(freezeChip_, uptimeSeconds_);
}

void Thermostat::serviceFreezeRelay(uint32_t nowMs) {
    const bool active = mode_ == THERMOSTAT_MODE_FREEZE;
    const bool blocked = !settings().autoMode() || safety::locked();
    freezeControl_.interlock(nowMs, blocked, active);
    if (active && relay_ && (blocked || !freezeControl_.heatRemaining(nowMs))) {
        setRelay(false, nowMs);
    }
}

bool Thermostat::handleFreezeTick(uint32_t nowMs) {
    const bool active = mode_ == THERMOSTAT_MODE_FREEZE;
    const bool blocked = !settings().autoMode() || safety::locked();
    const auto estimate = freezeEstimate();
    const auto action = freezeControl_.transition(nowMs, active, relay_, blocked, estimate,
                                                  active && cycleHistory().hasEnoughForBackup());
    switch (action) {
        case fz::Action::Enter:
            enterMode(THERMOSTAT_MODE_FREEZE, nowMs, F("room estimate below freeze threshold"),
                      MODE_REASON_FREEZE);
            setRelay(true, nowMs);
            return true;
        case fz::Action::Heat:
            setRelay(true, nowMs);
            return true;
        case fz::Action::Safe:
        case fz::Action::Backup: {
            setRelay(false, nowMs);
            const auto* reason = estimate != fz::missing ?
                                 F("room estimate reached exit threshold") :
                                 F("chip temperature unavailable");
            LOG_W("FREEZE", "leaving: %s", reason);
            if (action == fz::Action::Backup) {
                enterMode(THERMOSTAT_MODE_SENSOR_BACKUP, nowMs, reason, MODE_REASON_READINGS_LOST);
            } else {
                enterMode(THERMOSTAT_MODE_SAFE, nowMs, reason, MODE_REASON_NO_HISTORY);
            }
            return true;
        }
        case fz::Action::Warm:
        case fz::Action::Invalid:
        case fz::Action::None:
            return active;
    }
    return active;
}

void Thermostat::saveFreezeCalibration() {
    if (mode_ != THERMOSTAT_MODE_NORMAL || safety::locked() ||
        !freezeCalibration_.shouldSave(uptimeSeconds_)) return;
    const bool saved = port::sysSaveFreezeOffset(static_cast<int16_t>(freezeCalibration_.active));
    freezeCalibration_.saveResult(uptimeSeconds_, saved);
    if (!saved) LOG_W("FREEZE", "NVS calibration save failed");
}

void Thermostat::publishFreezeSnapshot(uint32_t nowMs) {
    fz::Snapshot out;
    memcpy(out.bootId, freezeBootId_, sizeof(out.bootId));
    out.uptimeSeconds = uptimeSeconds_;
    out.mode = thermostatModeName(mode_);
    out.relay = relay_;
    out.autoMode = settings().autoMode();
    out.safetyLocked = safety::locked();
    out.coldTicks = freezeControl_.coldTicks;
    out.chip = freezeChip_;
    out.reference = freezeReference_;
    out.estimatedRoom = freezeEstimate();
    const bool warmup = uptimeSeconds_ < TH_FREEZE_WARMUP_S;
    const auto& cal = freezeCalibration_;
    out.source = cal.reference.source;
    out.dsMask = cal.reference.dsMask;
    out.windowId = cal.windowId;
    out.sampleCount = cal.window.count();
    out.candidate = cal.candidate;
    out.spread = cal.spread;
    out.active = cal.usableOffset(uptimeSeconds_);
    out.saved = cal.saved;
    if (out.active != fz::missing) out.origin = cal.learned ? "learned" : "nvs";
    if (cal.lastSave == fz::Calibration::Save::Error) out.saveStatus = "error";
    else if (cal.pending()) out.saveStatus = "pending";
    else if (cal.lastSave == fz::Calibration::Save::Ok) out.saveStatus = "ok";
    if (!warmup) {
        if (mode_ != THERMOSTAT_MODE_NORMAL) out.calibrationState = "inactive";
        else if (cal.reference.source == fz::Source::None) out.calibrationState = "waiting_reference";
        else if (!cal.window.valid()) out.calibrationState = "collecting";
        else if (cal.spread > TH_FREEZE_K_SPREAD_CENTI_C) out.calibrationState = "unstable";
        else out.calibrationState = "qualified";
    }
    out.lastPair = cal.lastPair;
    out.acceptedPairs = cal.accepted;
    out.rejectedPairs = cal.rejected;
    out.chipReadErrors = freezeChipErrors_;
    out.nvsSaveErrors = cal.saveErrors;
    out.freezeEntries = freezeEntries_;
    out.pulseStarts = freezeControl_.starts;
    out.pulseAborts = freezeControl_.aborts;
    out.relayOnSeconds = freezeControl_.heatingSeconds(nowMs);

    out.reason = nullptr;
    const bool active = mode_ == THERMOSTAT_MODE_FREEZE;
    const bool watching = mode_ == THERMOSTAT_MODE_SAFE || mode_ == THERMOSTAT_MODE_SENSOR_BACKUP;
    const uint32_t pause = freezeControl_.pauseRemaining(nowMs);
    if (active || watching) {
        out.phase = watching ? "watch" : "pause";
        if (!out.autoMode) out.reason = "manual";
        else if (out.safetyLocked) out.reason = "safety_lock";
        else if (recovering_) out.reason = "recovery";
        else if (warmup) out.reason = "warmup";
        else if (out.active == fz::missing) out.reason = "no_calibration";
        else if (out.chip == fz::missing) out.reason = "invalid_chip";
        else if (pause) out.reason = "cooldown";
        else if (watching && relay_) out.reason = "backup_heating";
        else if (watching && out.estimatedRoom >= TH_FREEZE_TRIGGER_CENTI_C) out.reason = "above_trigger";
        else if (watching) out.reason = "confirming_cold";

        if (active && (!out.autoMode || out.safetyLocked || recovering_)) out.phase = "suspended";
        else if (active && freezeControl_.heating) out.phase = "heating";
        const uint32_t remaining = active && freezeControl_.heating ?
                                   freezeControl_.heatRemaining(nowMs) : pause;
        if (remaining) out.remainingSeconds = (remaining + 999) / 1000;
    } else if (warmup) {
        out.reason = "warmup";
    }
    port::LockGuard guard;
    freezeSnapshot_ = out;
}

void Thermostat::freezeSnapshot(fz::Snapshot& out) const {
    port::LockGuard guard;
    out = freezeSnapshot_;
}
#endif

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
// TH_STUCK_CHECK_MS. Датчики были исправны: failCount, outOfRangeErrors и lossEvents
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
    //
    // [AUD-01] Игнорируемый канал правилом не отслеживается вовсе: для него
    // okX = false. Именно это структурно закрывает AUD-01 — пока канал
    // игнорирован, его замороженные показания не могут ни пройти проверку
    // роста, ни вернуть режим в NORMAL. Единая точка channelUsable() держит
    // одно правило для усреднения, детектора и восстановления.
    const bool  ok0 = channelUsable(0);
    const bool  ok1 = channelUsable(1);
    const float t0  = ok0 ? sensors().info(0).filtered : 0.0f;
    const float t1  = ok1 ? sensors().info(1).filtered : 0.0f;

    // [H-01] Порог длительности нагрева: 2 x медиана истории нагрева.
    //
    // Медиана, а не среднее: её невозможно сдвинуть одним выбросом, ровно как в
    // оценке длительности фазы [AUD-07]. История может быть пустой — тогда
    // порог равен нулю, то есть выключен, и поведение остаётся прежним.
    //
    // Смысл порога: проверка «реле включено, а температура не растёт» имеет
    // смысл только если реле включено дольше типичного цикла. На штатном
    // коротком цикле реле выключится раньше порога, а на инерционном объекте
    // типичный цикл длиннее окна — и там детектор не должен рубить нагрев,
    // который ещё не закончился.
    const uint32_t longRunMs = stk::longRunThresholdMs(
            cyc::cycleMedian(cycleHistory().heating(), cycleHistory().heatingCount()));

    const stk::Action act =
        stk::step(stuckState_, trackable, relay_, longRunMs, ok0, t0, ok1, t1, nowMs);

    switch (act) {
        case stk::ACT_NONE:
            // [AUD-02 14.10] В NORMAL по достоверному измерению запись
            // циклов обязана быть взведена ВСЕГДА, а не только после смены
            // режима. Флаг снимается на каждом тике проверки охлаждением,
            // а enterMode() при ложной тревоге выходит по `mode_ == mode` —
            // без этой строки флаг оставался снятым навсегда, и история
            // циклов (ею кормится SENSOR_BACKUP) молча голодала. Вне NORMAL
            // и без измерений правило флаг не трогает: там им владеет
            // enterMode(). Подробно — cycle_arm.h.
            cycleTrackingArmed_ = car::nextArmed(cycleTrackingArmed_, trackable, false);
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
            // SENSOR_BACKUP сместились бы вниз. Взвод обратно: на первом
            // тике ACT_NONE с достоверным измерением в NORMAL (ветка выше,
            // [AUD-02 14.10]) либо в enterMode() при смене режима.
            //
            // [BUG-039] Лог — только на переходе в фазу. Раньше строка
            // печаталась на каждом тике, то есть 900 одинаковых записей за
            // 15 минут: они топили в порту всё остальное (в том числе пары
            // !RELAY ON!/OFF! с той же неисправности) и ничего не добавляли.
            // Признак перехода — verifySinceMs, равный текущему времени: фаза
            // выставляет его один раз, при входе (stuck.h).
            if (stuckState_.verifySinceMs == nowMs) {
                LOG_W("SENSOR",
                      "stuck check: no rise over %u min while relay was ON "
                      "(base ch0 %.3f C, ch1 %.3f C) - forcing %u min of cooling to confirm",
                      (unsigned)(TH_STUCK_CHECK_MS / 60000UL),
                      (double)stuckState_.base0, (double)stuckState_.base1,
                      (unsigned)(TH_STUCK_VERIFY_MS / 60000UL));
            }
            cycleTrackingArmed_ = car::nextArmed(cycleTrackingArmed_, trackable, true);
            setRelay(false, nowMs);
            break;
        }

        case stk::ACT_IGNORE: {
            // [AUD-01] Каналы из verdictMask доказанно заморожены, а соседний
            // канал жив: он либо двигался при нагреве, либо отреагировал на
            // охлаждение. Отопление НЕ гасим — выводим замороженные каналы из
            // усреднения и детекции, а регулирование продолжаем по живому.
            //
            // Авто-снятия игнора нет (решение владельца): он держится до
            // замены датчика (onSensorRebound) или перезагрузки.
            const uint8_t mask = stuckState_.verdictMask;
            for (uint8_t ch = 0; ch < 2; ch++) {
                if (mask & (uint8_t)(1u << ch)) {
                    LOG_E("SENSOR",
                          "channel %u ignored: no rise while heating with a live "
                          "neighbor - ignored until sensor replaced or reboot",
                          (unsigned)ch);
                }
            }
            applyStuckVerdict(nowMs);
            break;
        }

        case stk::ACT_STUCK: {
            // Окно охлаждения вышло, температура не упала ни на порог.
            // Отслеживаемые каналы заморожены: показания не зависят ни от
            // нагрева, ни от охлаждения.
            LOG_E("SENSOR", "STUCK SENSOR: no rise while heating, no fall while cooling");
            LOG_E("SENSOR",
                  "stuck confirmed: no fall over %u min of forced cooling",
                  (unsigned)(TH_STUCK_VERIFY_MS / 60000UL));

            // [AUD-01] Решение владельца: залипание — не повод гасить
            // отопление, пока хоть один датчик жив. applyStuckVerdict() уводит
            // замороженные каналы в игнор и, если покрыты оба бита, входит в
            // дозированный режим; иначе режим не меняется и NORMAL продолжается
            // по живому каналу.
            applyStuckVerdict(nowMs);
            break;
        }
    }

    // Ложная тревога засчитывается самим правилом (stk::falseAlarms), лог
    // здесь: по нему видно, что пороги надо подбирать по фактическому
    // изменению температуры на стенде.
    if (stuckState_.falseAlarms > lastFalseAlarmLogged_) {
        lastFalseAlarmLogged_ = stuckState_.falseAlarms;
        LOG_W("SENSOR",
              "stuck check cleared: temperature fell during forced cooling "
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
            LOG_I("SENSOR", "sensors agree again, both channels in averaging");
        }
        return 0xFF;
    }

    if (!wasExcluded) {
        const float move0 = fabsf(t0 - divergence_.base0);
        const float move1 = fabsf(t1 - divergence_.base1);
        LOG_W("SENSOR",
              "sensors diverged for %u min: ch0 %.2f C (moved %.2f C), "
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
    setRelay(false, nowMs);
    phaseRunning_ = false;
#if TH_BLE_USE
    // При активном BLE «выборка» — это новое измерение датчика, а не тик
    // петли: при периоде 10–60 с пять тиков прошли бы за пять секунд и
    // вернули бы NORMAL по одному и тому же повтору.
    if (srcSel_.active == src::Kind::kBle) {
        if (!recovering_) {
            recovering_       = true;
            recoverySamples_  = 0;
            recoveryHasFirst_ = false;
            LOG_W("SENSOR", "BLE source detected again, waiting for stable readings");
            return;
        }

        if (!bleNewTick_) return;
        if (recoverySamples_ < 0xFF) recoverySamples_++;

        const float f = ble::service().preferredValue();
        if (!recoveryHasFirst_) {
            recoveryFirst_    = f;
            recoveryHasFirst_ = true;
            return;
        }
        if (fabsf(f - recoveryFirst_) > SENSOR_RECOVERY_STABLE_DT) {
            recoveryFirst_ = f;
            recoverySamples_ = 1;
            return;
        }
        if (recoverySamples_ < SENSOR_RECOVERY_SAMPLES) return;

        LOG_I("SENSOR", "BLE stable at %.2f C after %u samples, returning to NORMAL",
              (double)f, (unsigned)recoverySamples_);
        enterMode(THERMOSTAT_MODE_NORMAL, nowMs, F("sensors stable"),
                  MODE_REASON_RECOVERY_DONE);
        return;
    }
#endif

    if (!recovering_) {
        recovering_       = true;
        recoverySamples_  = 0;
        recoveryHasFirst_ = false;

        // [AUD-08] Явное состояние реле на время восстановления.
        //
        // Раньше здесь стоял только `return`, и реле оставалось ровно в том
        // состоянии, в каком его оставил аварийный режим: в SENSOR_BACKUP это
        // означало до потолка фазы непрерывного нагрева вслепую, и статус был
        // «восстановление датчиков» — то есть по внешнему виду всё выглядело
        // штатно. Ровно то же делает проверка охлаждением у stuck-детектора,
        // и по той же причине: измерений для оценки ещё нет, а греть по
        // устаревшей фазе нельзя.
        //
        // Через SENSOR_RECOVERY_SAMPLES (3 тика) реле снимет
        // enterMode(NORMAL) и регулятор продолжит работу по живым данным.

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
        LOG_W("SENSOR", "sensor detected again, waiting for stable readings");
        return;
    }

    // Достаточно ли последовательных валидных измерений?
    //
    // [AUD-01] Считаем только каналы, участвующие в регулировании: серия
    // игнорируемого (замороженного) канала не должна ни выбираться как best,
    // ни попадать в среднее — иначе он снова влияет на решение вернуться в
    // NORMAL, ровно через ту дверь, которую закрывает игнор.
    uint16_t best = 0;
    for (uint8_t i = 0; i < 2; i++) {
        if (channelUsable(i) && sensors().successStreak(i) > best) {
            best = sensors().successStreak(i);
        }
    }
    recoverySamples_ = (best > 0xFF) ? 0xFF : (uint8_t)best;

    if (best < SENSOR_RECOVERY_SAMPLES) return;

    // Проверка стабильности по отфильтрованному значению.
    const bool ok0 = channelUsable(0);
    const bool ok1 = channelUsable(1);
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

LOG_I("SENSOR", "sensors stable at %.2f C after %u samples, returning to NORMAL",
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

/**
 * Взвешенная оценка длительности фазы с учётом текущей незавершённой фазы в
 * NORMAL (нижняя граница, не выше потолка фазы). В SENSOR_BACKUP возвращает
 * оценку по завершённой истории: расписание там уже выбрано.
 */
uint32_t Thermostat::estimatedHeating() const {
    const uint32_t base = cycleHistory().estimatedHeating();
    if (mode_ == THERMOSTAT_MODE_NORMAL && relay_ && lastTempValid_) {
        return cyc::withPhaseFloor(base, seconds_, TH_BACKUP_MAX_HEAT_SECONDS);
    }
    return base;
}
uint32_t Thermostat::estimatedCooling() const {
    const uint32_t base = cycleHistory().estimatedCooling();
    if (mode_ == THERMOSTAT_MODE_NORMAL && !relay_ && lastTempValid_) {
        return cyc::withPhaseFloor(base, seconds_, TH_BACKUP_MAX_COOL_SECONDS);
    }
    return base;
}

// [AUD-02] Защёлка стоит, а снять её некому.
//
// Правило вынесено в mode_rule.h и проверяется нативным тестом: цена
// этого состояния — отопление, выключенное до перезагрузки питания.
bool Thermostat::latchWithoutData() const {
    return mrl::latchWithoutData(safety::relayForcedOff(), measuredFresh_);
}

} // namespace th
