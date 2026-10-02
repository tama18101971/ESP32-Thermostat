/**
 * clock.cpp — часы устройства: чтение/запись DS3231SN по I2C, фоновый SNTP,
 *             учёт расхождения RTC и системного времени.
 *
 * Порядок в петле значения не имеет, но внутри tick() он выбран так, чтобы
 * реакция была быстрой и без лишнего I2C:
 *   1) сверка системного времени (без I2C, раз в TH_CLOCK_TICK_MS);
 *   2) обслуживание RTC (I2C, раз в TH_RTC_POLL_MS);
 *   3) запуск синхронизации SNTP (только при поднятой сети и наступлении
 *      срока).
 */
#include "clock.h"

#include <Wire.h>
#include <time.h>
#include <sys/time.h>

#include "log.h"
#include "settings/clamp.h"
#include "settings/settings.h"
#include "history/history.h"

namespace th {

namespace {

// Границы «время настоящее». ESP8266 без выставленных часов отдаёт время от
// момента включения питания (millis()), то есть 1970 год и далее: такое
// значение правдоподобно выглядит в журнале, поэтому порог обязателен.
struct ClockBounds {
    int64_t minEpoch;
    int64_t maxEpoch;
};

ClockBounds clockBounds() {
    ds3231::DateTime lo;
    lo.year = TH_CLOCK_MIN_VALID_YEAR; lo.month = 1; lo.day = 1;
    lo.hour = 0; lo.minute = 0; lo.second = 0;
    ds3231::DateTime hi;
    hi.year = TH_CLOCK_MAX_VALID_YEAR; hi.month = 1; hi.day = 1;
    hi.hour = 0; hi.minute = 0; hi.second = 0;
    ClockBounds b;
    b.minEpoch = ds3231::epochFromUtc(lo);
    b.maxEpoch = ds3231::epochFromUtc(hi);
    return b;
}

bool epochLooksValid(int64_t epoch) {
    const ClockBounds b = clockBounds();
    return (epoch >= b.minEpoch) && (epoch < b.maxEpoch);
}

// Различие принципиально: «модуль не ответил» — это обрыв провода или
// пропало питание модуля, а «ответил, но время негодно» — это модуль есть,
// а его регистры содержат мусор (чаще всего часы стояли без батарейки и
// держат дату 2000 года). Оба случая означают «время неизвестно», но
// чинить их нужно по-разному: RtcRead объявлен в clock.h рядом с rtcRead().

} // namespace

const char* clockSourceName(ClockSource s) {
    switch (s) {
        case ClockSource::kRtc:  return "rtc";
        case ClockSource::kSntp: return "sntp";
        default:                 return "none";
    }
}

// ---------------------------------------------------------------------------
//  I2C: чтение и запись DS3231SN
// ---------------------------------------------------------------------------
//
// Транзакции короткие и с явной проверкой каждого результата. Никаких
// «повторим пару раз молча»: молчащий отказ I2C выглядел бы как «RTC не
// найден», а это разные неисправности — обрыв шины и отсутствующий модуль.
static bool i2cReadRegs(uint8_t reg, uint8_t* buf, size_t len) {
    Wire.beginTransmission(TH_RTC_I2C_ADDR);
    Wire.write(reg);
    const uint8_t sent = Wire.endTransmission(/*stop*/ (uint8_t)false);
    if (sent != 0) {
        logPrint(tlog::LVL_DEBUG, "RTC: write addr failed (err=%u)", (unsigned)sent);
        return false;
    }
    // Приведение к uint8_t для всех трёх аргументов обязательно: в Wire есть
// перегруки requestFrom(uint8_t, size_t, bool) и requestFrom(uint8_t,
// uint8_t, uint8_t), и без явных приведений вызов неоднозначен (предупреждение
// ISO C++ об этом прямо говорит).
const size_t got = Wire.requestFrom((uint8_t)TH_RTC_I2C_ADDR, (uint8_t)len,
                                     /*sendStop*/ (uint8_t)true);
    if (got != len) {
        logPrint(tlog::LVL_DEBUG, "RTC: short read %u of %u bytes", (unsigned)got, (unsigned)len);
        return false;
    }
    for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)Wire.read();
    return true;
}

static bool i2cWriteRegs(uint8_t reg, const uint8_t* buf, size_t len) {
    Wire.beginTransmission(TH_RTC_I2C_ADDR);
    Wire.write(reg);
    for (size_t i = 0; i < len; i++) Wire.write(buf[i]);
    const uint8_t sent = Wire.endTransmission(/*stop*/ (uint8_t)true);
    if (sent != 0) {
        logPrint(tlog::LVL_DEBUG, "RTC: write failed (err=%u)", (unsigned)sent);
        return false;
    }
    return true;
}

Clock::RtcRead Clock::rtcRead(ds3231::DateTime& out) {
    uint8_t regs[8];
    if (!i2cReadRegs(ds3231::REG_SECOND, regs, sizeof(regs))) return RtcRead::kBusError;
    if (!ds3231::decode(regs, out)) {
        logWarn(F("RTC: registers hold impossible date/time, ignored"));
        return RtcRead::kBadData;
    }
    return RtcRead::kOk;
}

bool Clock::rtcWrite(const ds3231::DateTime& dt) {
    uint8_t regs[8];
    ds3231::encode(dt, regs);
    if (!i2cWriteRegs(ds3231::REG_SECOND, regs, sizeof(regs))) return false;

    // Управляющий регистр: снять «осциллятор выключен». Бит выставляют
    // только вручную, но оставленный означает «время не идёт вообще»,
    // и прочитать его состояние как «часы работают» нельзя.
    uint8_t ctl = 0;
    if (i2cReadRegs(ds3231::REG_CONTROL, &ctl, 1)) {
        const uint8_t want = (uint8_t)(ctl & (uint8_t)~ds3231::CONTROL_EOSC);
        if (want != ctl) i2cWriteRegs(ds3231::REG_CONTROL, &want, 1);
    }

    // Статусный регистр: снять OSF. Пока часы стояли, их показания не
    // достоверны; после записи верного времени признак потерял смысл, но
    // оставить его — значит при следующей перезагрузке время снова будет
    // объявлено недостоверным, хотя часы уже идут.
    uint8_t status = 0;
    if (i2cReadRegs(ds3231::REG_STATUS, &status, 1)) {
        const uint8_t want = (uint8_t)(status & (uint8_t)~ds3231::STATUS_OSF);
        if (want != status) i2cWriteRegs(ds3231::REG_STATUS, &want, 1);
    }

    // Время записано и часы идут — признак остановленного осциллятора снят.
    // Держать его после успешной записи было бы враньём в обратную сторону.
    rtcOscStopped_ = false;
    rtcBadData_    = false;
    return true;
}

// ---------------------------------------------------------------------------
//  begin()
// ---------------------------------------------------------------------------
void Clock::begin() {
    Wire.begin(TH_RTC_SDA_PIN, TH_RTC_SCL_PIN);
    Wire.setClock(TH_I2C_CLOCK_HZ);
    Wire.setClockStretchLimit(TH_I2C_STRETCH_LIMIT_US);

    ds3231::DateTime dt;
    if (rtcRead(dt) == RtcRead::kOk) {
        rtcPresent_ = true;
        const int64_t epoch = ds3231::epochFromUtc(dt);

        uint8_t status = 0;
        if (i2cReadRegs(ds3231::REG_STATUS, &status, 1) &&
            (status & ds3231::STATUS_OSF) != 0) {
            rtcOscStopped_ = true;
            logWarn(F("RTC: oscillator was stopped (no backup power?),"
                      " время считается недоверенным до синхронизации"));
        }

        // Часы ESP8266 приводятся к показаниям RTC сразу: дальше по петле
        // идут журнал, график и REST API, и им время нужно на первом же тике.
        // Если RTC остановился без батарейки, год в регистрах может быть
        // 2000-м — такое значение проверяется порогом и отбрасывается, а
        // подставлять его в часы нельзя: 2001 год правдоподобнее 1970-го,
        // но это всё равно не текущее время.
        if (epochLooksValid(epoch)) {
            struct timeval tv;
            tv.tv_sec  = (time_t)epoch;
            tv.tv_usec = 0;
            settimeofday(&tv, nullptr);
            valid_    = true;
            source_   = ClockSource::kRtc;
            epochUtc_ = (uint32_t)epoch;
            lastSysEpoch_ = (uint32_t)epoch;
            lastSysValid_ = true;

            char stamp[20];
            ds3231::formatLocal(epoch, settings().utcOffsetMin(), stamp, sizeof(stamp));
            logPrint(tlog::LVL_INFO, "Clock: time from RTC, %s (utcOffset=%+d min)",
                     stamp, (int)settings().utcOffsetMin());
        } else {
            logWarn(F("Clock: RTC holds an impossible date, time NOT taken from it"));
        }
    } else {
        // Модуля может не быть вовсе — это не поломка устройства: без него
        // время берётся по SNTP, а если нет и сети, устройство живёт без
        // часов и говорит об этом.
        logWarn(F("Clock: DS3231 not found on I2C (SDA=D2 SCL=D1)"));
    }
}

// ---------------------------------------------------------------------------
//  tick()
// ---------------------------------------------------------------------------
void Clock::tick(uint32_t nowMs) {
    // --- 1) системное время: появилось или было поправлено ---
    //
    // Поправка определяется СРАВНЕНИЕМ с тем, сколько секунд прошло по
    // millis(), а не по разнице двух соседних чтений time(). Разница соседних
    // чтений ничего не говорит: если петля простояла 4 секунды (OTA-загрузка,
    // стирание сектора), разница равна 4 и это НЕ поправка часов. Признак
    // «время выставил SNTP» обязан отличаться от «петля стояла», иначе в
    // журнале появится ложная правка времени в момент, когда время никто не
    // трогал.
    const int64_t sys = (int64_t)time(nullptr);
    const bool sysOk = epochLooksValid(sys);

    if (sysOk) {
        if (!lastSysValid_) {
            // Время появилось впервые. Источник — SNTP: RTC выставляет время
            // сам в begin() и тогда lastSysValid_ уже истинно, то есть сюда
            // попадает только путь от сетевого источника.
            onSystemTime((uint32_t)sys, nowMs);
        } else {
            const int64_t expected = (int64_t)lastSysEpoch_ + (int64_t)((nowMs - lastCheckMs_) / 1000UL);
            const int64_t jump = sys - expected;
            if (jump > TH_CLOCK_JUMP_TOLERANCE_SEC ||
                jump < -TH_CLOCK_JUMP_TOLERANCE_SEC) {
                logPrint(tlog::LVL_INFO,
                         "Clock: time corrected by %+lld s (was %lu, now %lu)",
                         (long long)jump, (unsigned long)expected, (unsigned long)sys);
                onSystemTime((uint32_t)sys, nowMs);
            } else {
                lastSysEpoch_ = (uint32_t)sys;
                valid_        = true;
                epochUtc_     = (uint32_t)sys;
            }
        }
    }
    lastCheckMs_ = nowMs;

    // --- 2) привязка графика, если время появилось, а привязки ещё нет ---
    //
    // Отдельно от onSystemTime(), потому что при загрузке с работающим RTC
    // время выставляется в begin(), до того как graphHistory::begin() сбросил
    // привязку. Без этой проверки календарная подпись оси осталась бы
    // недоступной ровно в том случае, когда часы есть, — то есть всегда.
    if (valid_ && !graphHistory().timeKnown()) {
        anchorGraph((int64_t)epochUtc_, nowMs);
    }

    // --- 3) RTC ---
    rtcService(nowMs);

    // --- 4) SNTP ---
    sntpService(nowMs);
}

// Момент, когда системное время появилось или было поправлено.
void Clock::onSystemTime(uint32_t epochUtc, uint32_t nowMs) {
    valid_        = true;
    epochUtc_     = epochUtc;
    lastSysEpoch_ = epochUtc;
    lastSysValid_ = true;
    lastCheckMs_  = nowMs;
    source_       = ClockSource::kSntp;
    sntpSets_++;

    char stamp[20];
    ds3231::formatLocal((int64_t)epochUtc, settings().utcOffsetMin(), stamp, sizeof(stamp));
    logPrint(tlog::LVL_INFO, "Clock: time set by %s, %s",
             clockSourceName(source_), stamp);

    // Пока часы не подтверждены ничем, весь разбор (в том числе график)
    // идёт по времени «от включения питания». Как только появилось настоящее
    // время, привязку надо обновить немедленно, а не через минуту.
    rtcDriftValid_ = false;
    nextRtcMs_ = nowMs;
    anchorGraph((int64_t)epochUtc, nowMs);
}

// ---------------------------------------------------------------------------
//  RTC: сверка и перезапись часов
// ---------------------------------------------------------------------------
void Clock::rtcService(uint32_t nowMs) {
    if (nextRtcMs_ != 0 && (int32_t)(nowMs - nextRtcMs_) < 0) return;
    nextRtcMs_ = nowMs + TH_RTC_POLL_MS;

    ds3231::DateTime dt;
    const Clock::RtcRead res = rtcRead(dt);
    rtcReads_++;

    if (res != RtcRead::kOk) {
        rtcErrors_++;
        if (res == RtcRead::kBusError) {
            if (rtcPresent_) {
                rtcPresent_ = false;
                logWarn(F("Clock: DS3231 stopped answering (check I2C wiring)"));
            }
            // Модуль мог быть воткнут позже: следующая попытка через
            // TH_RTC_RETRY_MS, а не через полный период опроса.
            nextRtcMs_ = nowMs + TH_RTC_RETRY_MS;
        } else {
            // Модуль отвечает, но дата негодна: чинить надо его содержимое
            // (уточнить время на стенде или дождаться SNTP), а не провода.
            // Попытку повторяем часто: как только SNTP даст время, часы будут
            // переписаны и модуль оживёт.
            if (!rtcBadData_) {
                rtcBadData_ = true;
                logWarn(F("Clock: DS3231 answers but holds impossible date"));
            }
            nextRtcMs_ = nowMs + TH_RTC_RETRY_MS;
        }
        return;
    }

    rtcBadData_ = false;
    if (!rtcPresent_) {
        rtcPresent_ = true;
        logPrint(tlog::LVL_INFO, "Clock: DS3231 answering again after %u errors",
                 (unsigned)rtcErrors_);
    }

    const int64_t rtcEpoch = ds3231::epochFromUtc(dt);
    if (!epochLooksValid(rtcEpoch)) {
        // Дата формально корректна (календарь существует), но это не
        // сегодняшний день: так ведёт себя RTC без батарейки, который стоял
        // с прошлого включения питания.
        if (!rtcBadData_) {
            rtcBadData_ = true;
            logWarn(F("Clock: DS3231 date is plausible but stale, waiting for SNTP"));
        }
        return;
    }
    if (!valid_) return;                 // сверять не с чем: время ещё неизвестно

    const int64_t sys = (int64_t)epochUtc_;
    const int32_t drift = (int32_t)(rtcEpoch - sys);
    rtcDriftSec_    = drift;
    rtcDriftValid_  = true;

    const int32_t limit = (int32_t)TH_RTC_WRITE_DRIFT_SEC;
    if (drift >= limit || drift <= -limit) {
        // RTC впереди или позади системного времени настолько, что оставить
        // его нельзя: при следующем обесточивании время продолжится именно
        // от него. Пишем системное (оно только что подтверждено SNTP).
        ds3231::DateTime now;
        ds3231::dateTimeFromEpoch(sys, now);
        if (rtcWrite(now)) {
            rtcWrites_++;
            logPrint(tlog::LVL_INFO,
                     "Clock: RTC corrected, drift %+ld s (was %s)",
                     (long)drift, clockSourceName(source_));
        } else {
            rtcErrors_++;
            logWarn(F("Clock: RTC write failed"));
        }
    }
}

// ---------------------------------------------------------------------------
//  SNTP
// ---------------------------------------------------------------------------
void Clock::sntpService(uint32_t nowMs) {
    if (!networkUp_) return;
    if (nextSntpMs_ != 0 && (int32_t)(nowMs - nextSntpMs_) < 0) return;

    // Срок до следующей попытки: пока времени нет — часто (это единственный
    // способ его получить), после получения — раз в TH_SNTP_SYNC_PERIOD_MS.
    nextSntpMs_ = nowMs + (valid_ ? TH_SNTP_SYNC_PERIOD_MS : TH_SNTP_RETRY_MS);
    sntpAttempts_++;

    // configTime() в ядре 3.1.2 останавливает прежний клиент SNTP, задаёт
    // серверы и запускает новый. Ожидания внутри нет: обмен идёт в фоне,
    // а результат обнаруживается в tick() по тому, что системное время
    // разошлось с ходом millis() больше чем на TH_CLOCK_JUMP_TOLERANCE_SEC.
    //
    // Второй аргумент (смещение) намеренно 0: ядро применяет его к
    // localtime(), а местное время в проекте считается самостоятельно из
    // настройки utcOffsetMin. Если бы здесь стояло смещение, часы и
    // настройка разошлись бы на глаз: в /api/status было бы одно, в
    // localtime() другое.
    configTime(0, 0, TH_NTP_SERVER_1, TH_NTP_SERVER_2, TH_NTP_SERVER_3);
    logPrint(tlog::LVL_INFO, "Clock: SNTP requested (%u), waiting",
             (unsigned)sntpAttempts_);
}

void Clock::anchorGraph(int64_t epochUtc, uint32_t nowMs) {
    const int32_t offsetMin = sclamp::utcOffsetMin(settings().utcOffsetMin());
    const int64_t localSec = ds3231::localSeconds(epochUtc, offsetMin);
    graphHistory().anchorToClock((uint32_t)(localSec / 3600LL),
                                 (uint32_t)((localSec % 3600LL) * 1000LL),
                                 nowMs);
}

void Clock::onNetworkUp() {
    networkUp_ = true;
    // Сеть поднялась — синхронизацию надо запустить сейчас, а не ждать
    // остаток шестичасового срока: после перезагрузки это единственный
    // способ узнать время, если RTC недоступен или его время стояло.
    nextSntpMs_ = 0;
}

void Clock::onNetworkDown() {
    networkUp_ = false;
}

// ---------------------------------------------------------------------------
//  Снимок для интерфейса
// ---------------------------------------------------------------------------
void Clock::info(ClockInfo& out) const {
    out.valid          = valid_;
    out.source         = source_;
    out.epochUtc       = valid_ ? epochUtc_ : 0u;
    out.utcOffsetMin   = sclamp::utcOffsetMin(settings().utcOffsetMin());
    out.rtcPresent     = rtcPresent_;
    out.rtcBadData     = rtcBadData_;
    out.rtcOscStopped  = rtcOscStopped_;
    out.rtcDriftValid  = rtcDriftValid_;
    out.rtcDriftSeconds = rtcDriftSec_;
    out.rtcReads       = rtcReads_;
    out.rtcErrors      = rtcErrors_;
    out.rtcWrites      = rtcWrites_;
    out.sntpAttempts   = sntpAttempts_;
    out.sntpSets       = sntpSets_;
    out.graphTimeKnown = graphHistory().timeKnown();
    out.graphBaseEpochHour = graphHistory().baseEpochHour();
}

Clock& clock() {
    static Clock instance;
    return instance;
}

} // namespace th