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

#include <string.h>

// Системное время и NTP приходят через слой порта: на ESP8266 и ESP32 это
// разные API (configTime с тремя серверами против esp_sntp с одним), и
// различие не должно попадать в логику часов. Шина I2C — тоже через порт,
// потому что предел растяжения тактовой есть только у программного I2C
// ESP8266. Подробности в port/time.h и port/i2c.h.

#include "port/time.h"
#include "port/i2c.h"

#include <time.h>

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
//
// Транспорт вынесен в port::i2c.h: у ESP8266 он программный и предохраняется
// пределом растяжения тактовой, у ESP32 аппаратный и предохраняется таймаутом
// транзакции. Здесь остаётся только различение «не ответил» и «ответил
// негодным», потому что чинить эти два случая надо по-разному.
static bool i2cReadRegs(uint8_t reg, uint8_t* buf, size_t len) {
    if (!port::i2cReadRegs(TH_RTC_I2C_ADDR, reg, buf, len)) {
        logPrint(tlog::LVL_DEBUG, "RTC: I2C read of %u bytes failed (addr or bus)",
                 (unsigned)len);
        return false;
    }
    return true;
}

static bool i2cWriteRegs(uint8_t reg, const uint8_t* buf, size_t len) {
    if (!port::i2cWriteRegs(TH_RTC_I2C_ADDR, reg, buf, len)) {
        logPrint(tlog::LVL_DEBUG, "RTC: I2C write of %u bytes failed (addr or bus)",
                 (unsigned)len);
        return false;
    }
    return true;
}

Clock::RtcRead Clock::rtcRead(ds3231::DateTime& out) {
    uint8_t regs[8];
    if (!i2cReadRegs(ds3231::REG_SECOND, regs, sizeof(regs))) return RtcRead::kBusError;
    if (!ds3231::decode(regs, out)) {
        // [04.10.2026, стенд] Предупреждение печатается ОДИН раз, а не на
        // каждом чтении. Здесь это было единственное место в файле без
        // такого ограничения, и при негодной дате в журнал уходила строка
        // каждые TH_RTC_RETRY_MS — то есть на стенде с DS3231 без батарейки
        // «impossible date» повторялась весь сеанс и делала ненужный шум, в
        // котором тонуло всё остальное. Причину по-прежнему видно один раз,
        // а состояние видно в /api/status (rtcBadData) и в следующем
        // предупреждении вызывающего кода.
        if (!rtcReadWarned_) {
            rtcReadWarned_ = true;
            logWarn(F("RTC: registers hold impossible date/time, ignored"));
        }
        return RtcRead::kBadData;
    }
    rtcReadWarned_ = false;
    return RtcRead::kOk;
}

bool Clock::rtcWrite(const ds3231::DateTime& dt) {
    // [D-10] Запись НЕ атомарна: восемь регистров пишутся одной транзакцией I2C,
    // а пропадание питания может оборвать её на любом байте. Часть времени при
    // этом остаётся от прошлой записи, а часть — новая, и такая смесь
    // «23:59 → 12:59» ПРОХОДИТ проверку как календарное время: неправдоподобной
    // дату отбросил бы декодер, а правдоподобную — нет. Пришлось бы год гадать,
    // откуда взялось время.
    //
    // Поэтому запись двухфазовая: сначала осознанно НЕГОДНОЕ состояние
    // (месяц 0 — такого месяца не бывает), затем настоящее время. Оборванная
    // запись оставляет модуль с заведомо нечитаемыми показаниями, которые
    // декодер отбросит, а следующая запись (не позже чем через
    // TH_RTC_RETRY_MS, потому что bad-data повторяется часто) вернёт часы в
    // строй. Неверное время при этом никогда не будет принято за прочитанное.
    uint8_t regs[8];
    ds3231::encode(dt, regs);
    uint8_t poison[8];
    memcpy(poison, regs, sizeof(poison));
    poison[5] = 0x00u;          // месяц 0: decode() обязан отвергнуть
    if (!i2cWriteRegs(ds3231::REG_SECOND, poison, sizeof(poison))) return false;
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
    port::i2cBegin(TH_RTC_SDA_PIN, TH_RTC_SCL_PIN, TH_I2C_CLOCK_HZ);

    ds3231::DateTime dt;
    const RtcRead boot = rtcRead(dt);
    if (boot == RtcRead::kBadData) {
        // [D-12] Модуль отвечает, а дата негодна — это надо сказать сразу, а не
        // через минуту, когда флаг выставит первый опрос. Иначе загрузка
        // выглядит так, будто RTC вовсе нет, и владелец ищет обрыв провода
        // вместо неверных показаний.
        rtcPresent_  = true;
        rtcBadData_  = true;
        logWarn(F("Clock: DS3231 answers at boot but holds an impossible date"));
    } else if (boot == RtcRead::kOk) {
        rtcPresent_ = true;
        const int64_t epoch = ds3231::epochFromUtc(dt);
        // [v3] Успешное чтение при загрузке — тоже чтение: иначе после
        // перезагрузки поле «последняя сверка RTC» показывало бы «никогда»,
        // хотя часы были только что прочитаны.
        lastRtcCheckUtc_ = (uint32_t)epoch;

        uint8_t status = 0;
        if (i2cReadRegs(ds3231::REG_STATUS, &status, 1) &&
            (status & ds3231::STATUS_OSF) != 0) {
            rtcOscStopped_ = true;
            logWarn(F("RTC: oscillator was stopped (no backup power?),"
                      " время считается недоверенным до синхронизации"));
        }

        // Часы приводятся к показаниям RTC сразу: дальше по петле
        // идут журнал, график и REST API, и им время нужно на первом же тике.
        // Если RTC остановился без батарейки, год в регистрах может быть
        // 2000-м — такое значение проверяется порогом и отбрасывается, а
        // подставлять его в часы нельзя: 2001 год правдоподобнее 1970-го,
        // но это всё равно не текущее время.
        if (epochLooksValid(epoch)) {
            port::timeSetSystem(epoch);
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
            // Дата календарная, но вне 2020..2100: модуль без батарейки мог
            // стоять десятилетия. Показания не принимаются, и признак виден
            // в интерфейсе, а не только в этом сообщении.
            rtcBadData_ = true;
            logPrint(tlog::LVL_WARN,
                     "Clock: RTC date %04u-%02u-%02u is out of range, time NOT taken",
                     (unsigned)dt.year, (unsigned)dt.month, (unsigned)dt.day);
        }
    } else {
        // Модуля может не быть вовсе — это не поломка устройства: без него
        // время берётся по SNTP, а если нет и сети, устройство живёт без
        // часов и говорит об этом.
        //
        // Чтение на старте — ПЕРВАЯ из TH_RTC_MAX_BUS_ATTEMPTS попыток:
        // rtcService доведёт счётчик до предела и выключит опрос, чтобы
        // отсутствующий модуль не сыпал ошибки Wire в журнал каждые
        // TH_RTC_RETRY_MS весь сеанс.
        rtcBusAttempts_ = 1;
        logPrint(tlog::LVL_WARN, "Clock: DS3231 not found on I2C (SDA=%d SCL=%d)",
                 TH_RTC_SDA_PIN, TH_RTC_SCL_PIN);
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
            onSystemTime((uint32_t)sys, nowMs, 0);
        } else {
            const int64_t expected = (int64_t)lastSysEpoch_ + (int64_t)((nowMs - lastCheckMs_) / 1000UL);
            const int64_t jump = sys - expected;
            if (jump > TH_CLOCK_JUMP_TOLERANCE_SEC ||
                jump < -TH_CLOCK_JUMP_TOLERANCE_SEC) {
                logPrint(tlog::LVL_INFO,
                         "Clock: time corrected by %+lld s (was %lu, now %lu)",
                         (long long)jump, (unsigned long)expected, (unsigned long)sys);
                onSystemTime((uint32_t)sys, nowMs, (int32_t)jump);
            } else {
                lastSysEpoch_ = (uint32_t)sys;
                valid_        = true;
                epochUtc_     = (uint32_t)sys;
            }
        }
    }
    lastCheckMs_ = nowMs;

    // --- 2) привязка графика ---
    //
    // Привязка нужна, когда время появилось впервые, и ещё когда сменилось
    // смещение к местному: подписи оси считаются в местном времени, и после
    // переезда устройства они обязаны пересчитаться, а не ждать следующей
    // правки часов [D-05].
    if (valid_ && (!graphHistory().timeKnown() ||
                   graphAnchorOffset_ != (int32_t)settings().utcOffsetMin())) {
        anchorGraph((int64_t)epochUtc_, nowMs);
    }

    // --- 3) RTC ---
    rtcService(nowMs);

    // --- 4) SNTP ---
    sntpService(nowMs);

    // --- 5) Ответ SNTP, который не вызвал скачка системного времени ---
    //
    // [v3] Найдено на стенде. Существующий признак синхронизации — расхождение
    // системного времени с ходом millis() — молчит, когда ответ сервера
    // СОВПАДАЕТ с тем, что уже стояло. Для устройства с исправным RTC это
    // обычный случай, а не редкий: время уже верное, скачок не нужен, и
    // устройство считалось бы «никогда не синхронизированным» — то есть в
    // интерфейсе висело бы «NTP: не было» при работающем NTP и вечно
    // повторялся бы запрос.
    //
    // Признак ответа — sntp_get_current_timestamp(): значение, измеренное
    // сервером. Проверено на стенде, что оно UTC-эпоха без смещения (в
    // заголовке SDK написано «GMT+8» — это неверно) и что оно меняется при
    // каждом ответе.
    if (sntpPending_ && valid_) {
        const uint32_t stamp = port::timeSntpStamp();
        if (!epochLooksValid((int64_t)stamp)) {
            // Сервер ответил неправдоподобной датой — такой ответ хуже
            // отсутствия ответа, и принимать его нельзя. Остаёмся в ожидании.
            // Молча проглотили бы и выставили бы 1970 год.
            if (stamp != sntpStampAtRequest_) {
                sntpStampAtRequest_ = stamp;
                logWarn(F("Clock: SNTP answered with an implausible date, ignored"));
            }
        } else if (stamp != sntpStampAtRequest_) {
            sntpStampAtRequest_ = stamp;
            const int32_t diff = (int32_t)((int64_t)stamp - (int64_t)epochUtc_);
            if (diff > TH_CLOCK_JUMP_TOLERANCE_SEC ||
                diff < -TH_CLOCK_JUMP_TOLERANCE_SEC) {
                // Сервер ответил другим временем и ядро его НЕ применило.
                // Полагаться на «ядро применит» здесь нельзя: тогда клиент
                // молчал бы и время осталось бы неверным до следующей
                // попытки. Выставляем сами.
                onSystemTime(stamp, nowMs, diff);
                logPrint(tlog::LVL_INFO, "Clock: time set from SNTP answer, %+ld s",
                         (long)diff);
            } else {
                // Сервер подтвердил наше время. Это полноценная
                // синхронизация: поправки нет, и это тоже надо зафиксировать,
                // иначе источник навсегда остался бы «RTC».
                onSntpConfirmed(stamp, nowMs);
            }
        }
    }
}

// Ответ SNTP, подтвердивший уже верное системное время.
//
// Отдельная функция, а не onSystemTime(), потому что ЭТО НЕ ЕСТЬ
// «время появилось или было исправлено»: время уже было верным, скачка не
// было. Но источник после такого ответа — SNTP, а не RTC, иначе устройство,
// и работающее в сети продолжает называть RTC основным источником, а это
// неправда: подтверждает время именно сервер.
void Clock::onSntpConfirmed(uint32_t epochUtc, uint32_t nowMs) {
    lastCheckMs_    = nowMs;
    source_         = ClockSource::kSntp;
    sntpSets_++;
    lastNtpSyncUtc_ = epochUtc;
    lastCorrectionSec_ = 0;
    sntpPending_    = false;
    // Системное время НЕ трогаем: оно уже равно ответу в пределах
    // TH_CLOCK_JUMP_TOLERANCE_SEC, и «подгонка» здесь была бы движением
    // на 1-2 секунды без причины — а именно такие скачки портят график по
    // времени и расписание.

    char stamp[20];
    ds3231::formatLocal((int64_t)epochUtc, settings().utcOffsetMin(), stamp, sizeof(stamp));
    logPrint(tlog::LVL_INFO, "Clock: NTP confirmed the time, %s", stamp);
}

// Момент, когда системное время появилось или было поправлено.
void Clock::onSystemTime(uint32_t epochUtc, uint32_t nowMs, int32_t jumpSeconds) {
    valid_        = true;
    epochUtc_     = epochUtc;
    lastSysEpoch_ = epochUtc;
    lastSysValid_ = true;
    lastCheckMs_  = nowMs;
    source_       = ClockSource::kSntp;
    sntpSets_++;
    // [v3] Последняя успешная синхронизация и величина поправки. Обе нужны
    // интерфейсу: без даты источник «SNTP» означал бы «когда-то», а без
    // величины поправки журнал «часы уехали на 2 часа» остался бы без
    // подтверждения.
    lastNtpSyncUtc_    = epochUtc;
    lastCorrectionSec_ = jumpSeconds;
    // [v3] Ответ получен: срок до следующей попытки снова становится штатным
    // шестичасовым. Пока флаг стоит, sntpService() повторяет запрос через
    // TH_SNTP_CONFIRM_RETRY_MS — то есть промах стоит пяти минут, а не суток.
    sntpPending_        = false;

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
    // Опрос отключён: TH_RTC_MAX_BUS_ATTEMPTS попыток подряд прошли без
    // ответа. Ранний выход ДО обращения к шине — на этом борту главное:
    // каждая попытка печатала ошибку Wire, и журнальный шум был целью
    // отключения, а не побочным эффектом.
    if (rtcPollOff_) return;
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
            // TH_RTC_RETRY_MS, а не через полный период опроса. Но не
            // бесконечно: TH_RTC_MAX_BUS_ATTEMPTS неудач подряд (счётчик
            // начался чтением в begin()) — опрос выключается до перезагрузки,
            // иначе плата без модуля каждые TH_RTC_RETRY_MS сыпала бы в
            // журнал ошибку Wire весь сеанс.
            if (++rtcBusAttempts_ >= TH_RTC_MAX_BUS_ATTEMPTS) {
                rtcPollOff_ = true;
                logPrint(tlog::LVL_WARN,
                         "Clock: DS3231 not answering after %u attempts,"
                         " I2C polling OFF until reboot",
                         (unsigned)rtcBusAttempts_);
                return;
            }
            nextRtcMs_ = nowMs + TH_RTC_RETRY_MS;
        } else {
            // Модуль отвечает — шина исправна, счётчик неудач не его дело.
            rtcBusAttempts_ = 0;
            // Модуль отвечает, но дата негодна: чинить надо его содержимое
            // (уточнить время на стенде или дождаться SNTP), а не провода.
            // Попытку повторяем часто: как только SNTP даст время, часы будут
            // переписаны и модуль оживёт.
            if (!rtcBadData_) {
                rtcBadData_ = true;
                logWarn(F("Clock: DS3231 answers but holds impossible date"));
            }
            // [04.10.2026, стенд] Обещание выше ДОЛЖНО было выполняться
            // здесь, а возвратом из ветки — не выполнялось. Перезапись стояла
            // только ниже, после УСПЕШНОГО чтения и проверки «правдоподобно, но
            // устарело», а успешного чтения при негодной дате не бывает по
            // определению: декодер её отбросил. То есть на модуле без
            // батарейки, который при включении показывает нечитаемую дату,
            // запись не выполнялась НИКОГДА.
            //
            // Замерено на стенде NodeMCU v2 (DS3231 без батарейки): за 261
            // чтение rtcWrites = 0, rtcErrors = 261. То есть RTC не был ни
            // разу заполнен, и обещание «как только SNTP даст время, модуль
            // оживёт» оказалось неверным.
            //
            // Чем это плохо на самом деле: RTC — резерв, и он был резервом
            // пустым. Пока SNTP доступен, время есть; если сети нет или сервер
            // не отвечает, устройство остаётся без времени, хотя по замыслу
            // должно было получить его от модуля.
            //
            // Запись здесь безопасна тем же, чем безопасна запись «устаревшей»
            // даты: rtcWrite() двухфазовая (сначала заведомо нечитаемое
            // состояние, потом настоящее время), поэтому оборванная запись
            // оставляет модуль нечитаемым, что и так является исходным
            // состоянием. Условие то же самое — писать только когда системное
            // время достоверно, иначе записать было бы нечего.
            if (valid_) {
                ds3231::DateTime now;
                ds3231::dateTimeFromEpoch((int64_t)epochUtc_, now);
                if (rtcWrite(now)) {
                    rtcWrites_++;
                    lastRtcWriteUtc_ = epochUtc_;
                    rtcDriftValid_  = false;
                    logPrint(tlog::LVL_INFO,
                             "Clock: RTC held impossible date, time written from %s",
                             clockSourceName(source_));
                } else {
                    logWarn(F("Clock: RTC write failed (was holding impossible date)"));
                }
            }
            nextRtcMs_ = nowMs + TH_RTC_RETRY_MS;
        }
        return;
    }

    rtcBadData_ = false;
    rtcBusAttempts_ = 0;           // модуль ответил — счётчик неудач сброшен
    if (!rtcPresent_) {
        rtcPresent_ = true;
        logPrint(tlog::LVL_INFO, "Clock: DS3231 answering again after %u errors",
                 (unsigned)rtcErrors_);
    }
    // [v3] Последнее УСПЕШНОЕ чтение. Именно успешное, а не последнее
    // попытка: интерфейс показывает это рядом с «RTC status», и смешивать
    // «модуль ответил» с «модуль не ответил» здесь нельзя.
    lastRtcCheckUtc_ = (uint32_t)ds3231::epochFromUtc(dt);

    const int64_t rtcEpoch = ds3231::epochFromUtc(dt);
    if (!epochLooksValid(rtcEpoch)) {
        // Дата формально корректна (календарь существует), но это не
        // сегодняшний день: так ведёт себя RTC без батарейки, который стоял
        // с прошлого включения питания.
        if (!rtcBadData_) {
            rtcBadData_ = true;
            logWarn(F("Clock: DS3231 date is plausible but stale, waiting for SNTP"));
        }
        // Перезапись нужна именно здесь, а не только при сверке дрейфа.
        // Протухшая дата — это не расхождение с системным временем, а
        // полное отсутствие времени, и до записи она останется прежней:
        // RTC без батарейки держит её с прошлого включения, поэтому при
        // следующем обесточивании устройство снова окажется без часов, а
        // ожидание этого не предотвращает. Ранний выход делал часы
        // одноразовыми: SNTP выставил системное время, а модуль остался
        // пустым, и OSF так и не снимался.
        if (valid_) {
            ds3231::DateTime now;
            ds3231::dateTimeFromEpoch((int64_t)epochUtc_, now);
            if (rtcWrite(now)) {
                rtcWrites_++;
                lastRtcWriteUtc_ = epochUtc_;
                rtcDriftValid_ = false;
                logPrint(tlog::LVL_INFO, "Clock: RTC was stale, time written from %s",
                         clockSourceName(source_));
            } else {
                rtcErrors_++;
                logWarn(F("Clock: RTC write failed"));
            }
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
            lastRtcWriteUtc_ = (uint32_t)sys;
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

    // Срок до следующей попытки выбирается по ТРЁМ состояниям, а не по двум.
    //
    //   времени нет            -> часто: это единственный способ его получить;
    //   время есть, но подтверждения ещё не было
    //                          -> TH_SNTP_CONFIRM_RETRY_MS;
    //   время есть и есть
    //   успешная синхронизация -> раз в TH_SNTP_SYNC_PERIOD_MS.
    //
    // [v3] Найдено на стенде: варианта «время есть» раньше не было, поэтому
    // промах SNTP при живом RTC означал следующую попытку через 6 часов —
    // устройство оставалось на точности RTC до конца суток. Признак
    // «попытка не подтвердилась» — это sntpPending_ без единого
    // sntpSets_: configTime() не сообщает о провале, молчит и не отвечает.
    //
    // [D-01] «Ещё не было подтверждения» — это не только sntpPending_. ПЕРВАЯ
    // попытка после загрузки тоже ещё не подтверждена, и её промах стоил 6 часов
    // вместо пяти минут: sntpPending_ в этот момент ещё false, а lastNtpSyncUtc_
    // равен нулю. То есть ровно та конфигурация, ради которой всё это писалось
    // (живой RTC, сеть поднялась сразу, NTP-сервер в эту секунду не ответил),
    // синхронизировалась медленнее всех остальных.
    uint32_t delayMs;
    if (!valid_) {
        delayMs = TH_SNTP_RETRY_MS;
    } else if (sntpPending_ || lastNtpSyncUtc_ == 0u) {
        // Ответа пока нет: configTime() о провале не сообщает — он молчит.
        // Сравнение счётчиков (attempts > sets) здесь НЕ годилось: при
        // ПЕРВОЙ попытке оба нулевые, и флаг выдавал 6 часов — то есть ровно
        // тот дефект, ради устранения которого код и написан. Признак
        // «ждём» инициализируется ИСТИННЫМ: до первого подтверждения
        // неизвестно, синхронизировались мы или нет.
        delayMs = TH_SNTP_CONFIRM_RETRY_MS;
    } else {
        delayMs = TH_SNTP_SYNC_PERIOD_MS;
    }
    nextSntpMs_ = nowMs + delayMs;
    sntpAttempts_++;
    sntpPending_ = true;   // результата ещё нет; снимется по ответу сервера
    // Отметка для сравнения: ответом считается значение, ОТЛИЧАЮЩЕЕСЯ от
    // этого. Само lwip подставляет полученное время и в системные часы, так
    // что сравнение с системным временем дало бы «равно» всегда.
    sntpStampAtRequest_ = port::timeSntpStamp();

    // Запрос уходит в фон: ожидания внутри нет, а результат обнаруживается в
    // tick() по тому, что измеренная сервером метка отличается от метки
    // момента запроса. Список серверов и порядок перебора живут в порту,
    // потому что на ESP32 configTime() умеет только один сервер, а отказоустойчивость
    // из трёх нужна и там — см. port/time.h.
    static const char* const kServers[] = {
        TH_NTP_SERVER_1, TH_NTP_SERVER_2, TH_NTP_SERVER_3
    };
    port::timeRequestSntp(kServers, sizeof(kServers) / sizeof(kServers[0]));

    logPrint(tlog::LVL_INFO, "Clock: SNTP requested (%u), next in %lu s, stamp now %lu",
             (unsigned)sntpAttempts_, (unsigned long)(delayMs / 1000UL),
             (unsigned long)sntpStampAtRequest_);
}

void Clock::anchorGraph(int64_t epochUtc, uint32_t nowMs) {
    const int32_t offsetMin = sclamp::utcOffsetMin(settings().utcOffsetMin());
    graphHistory().anchorToClock(epochUtc, offsetMin, nowMs);
    graphAnchorOffset_ = offsetMin;
}

void Clock::onNetworkUp() {
    networkUp_ = true;
    // Сеть поднялась — синхронизацию надо запустить сейчас, а не ждать
    // остаток шестичасового срока: после перезагрузки это единственный
    // способ узнать время, если RTC недоступен или его время стояло.
    nextSntpMs_ = 0;
    // Ответ предыдущей попытки, если он не пришёл до обрыва, больше не
    // имеет значения: sntpService() перезадаст отметку под новый запрос.
    sntpPending_        = false;
    sntpStampAtRequest_ = 0;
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
    out.lastNtpSyncUtc     = lastNtpSyncUtc_;
    out.lastRtcCheckUtc    = lastRtcCheckUtc_;
    out.lastRtcWriteUtc    = lastRtcWriteUtc_;
    out.lastCorrectionSeconds = lastCorrectionSec_;
    out.graphTimeKnown = graphHistory().timeKnown();
    out.graphBaseEpochHour = graphHistory().baseEpochHour();
}

Clock& clock() {
    static Clock instance;
    return instance;
}

} // namespace th