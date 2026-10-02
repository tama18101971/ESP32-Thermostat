/**
 * clock.h — часы устройства: RTC DS3231SN по I2C + синхронизация SNTP.
 *
 * Задача модуля — одна: знать время и честно говорить, откуда оно взято.
 *
 *   1. DS3231SN переживает обесточивание на батарейке, поэтому после
 *      перезагрузки без сети время известно сразу.
 *   2. SNTP приводит часы во вновь при поднятой сети: без него RTC за
 *      месяцы без питания расходится (а в RTC без батарейки время может
 *      стоять на 2000-м году). Заодно SNTP — источник верного времени для
 *      САМОГО ESP8266, у которого часов нет вовсе.
 *   3. Если нет ни RTC, ни сети — время неизвестно, и модуль так и говорит.
 *      Подставлять время «от включения питания» нельзя: 1970 год выглядит
 *      правдоподобно и попадает в журнал как достоверное значение.
 *
 * Чего модуль НЕ делает:
 *   * не пишет время в NVS. Часы переживают обесточивание в самом RTC, а
 *     запись на каждую синхронизацию — это износ Flash ради значения,
 *     которое и так сохраняется бесплатно [SPEC §16];
 *   * не ждёт сеть и не блокирует петлю: configTime() в ядре ESP8266
 *     запускает фонового SNTP-клиента, а чтение RTC занимает около
 *     миллисекунды раз в TH_RTC_POLL_MS;
 *   * не занимается часовыми поясами. Смещение к местному — настройка
 *     пользователя (utcOffsetMin), а не часы в RTC: там всегда UTC.
 */
#ifndef TH_CLOCK_H
#define TH_CLOCK_H

#include <Arduino.h>
#include "config.h"
#include "clock/ds3231_codec.h"

namespace th {

enum class ClockSource : uint8_t {
    kNone = 0,   // времени нет: ни RTC, ни SNTP
    kRtc  = 1,   // время взято из DS3231SN
    kSntp = 2    // время выставил SNTP (и, если есть RTC, записано туда)
};

const char* clockSourceName(ClockSource s);

struct ClockInfo {
    bool        valid       = false;   // системное время задано
    ClockSource source      = ClockSource::kNone;
    uint32_t    epochUtc    = 0;       // 0, если времени нет
    int32_t     utcOffsetMin = 0;      // из настроек, для отображения
    bool        rtcPresent  = false;   // модуль отвечает по I2C
    bool        rtcBadData  = false;   // отвечает, но дата в регистрах негодна
    bool        rtcOscStopped = false; // OSF: осциллятор стоял, время не гарантировано
    bool        rtcDriftValid = false;
    int32_t     rtcDriftSeconds = 0;   // RTC минус системное время, + = RTC впереди
    uint32_t    rtcReads    = 0;
    uint32_t    rtcErrors   = 0;
    uint32_t    rtcWrites   = 0;
    uint32_t    sntpAttempts = 0;
    uint32_t    sntpSets    = 0;       // сколько раз SNTP реально выставил время
    // График: привязка hourIdx к календарю. Без известного времени она
    // невозможна, и интерфейс обязан это знать, а не подставлять «N ч назад».
    bool        graphTimeKnown = false;
    uint32_t    graphBaseEpochHour = 0;
};

class Clock {
public:
    /** Поднимает шину I2C и читает RTC. Время выставляется сразу, если
     *  модуль ответил: термостату и журналу время нужно с первого тика. */
    void begin();

    /** Обслуживание из основного цикла: сверка RTC, перезапись часов по
     *  SNTP-времени, запуск синхронизации. Ни одного блокирующего ожидания. */
    void tick(uint32_t nowMs);

    // Вызываются из модуля web при подъёме и обрыве STA.
    void onNetworkUp();
    void onNetworkDown();

    void info(ClockInfo& out) const;
    bool timeValid() const { return valid_; }
    uint32_t epochUtc() const { return valid_ ? epochUtc_ : 0u; }

private:
    /** Чтение времени из RTC. Различаются три исхода: модуль ответил и
     *  время годно, модуль не ответил (провод/питание), модуль ответил, но
     *  регистры содержат мусор. */
    enum class RtcRead : uint8_t { kOk, kBusError, kBadData };
    RtcRead rtcRead(ds3231::DateTime& out);
    /** Запись времени в RTC (UTC) и снятие признака «осциллятор стоял». */
    bool rtcWrite(const ds3231::DateTime& dt);

    void rtcService(uint32_t nowMs);
    void sntpService(uint32_t nowMs);
    void onSystemTime(uint32_t epochUtc, uint32_t nowMs);
    void anchorGraph(int64_t epochUtc, uint32_t nowMs);

    bool     valid_        = false;
    ClockSource source_    = ClockSource::kNone;
    uint32_t epochUtc_     = 0;

    bool     rtcPresent_   = false;
    bool     rtcOscStopped_ = false;
    bool     rtcBadData_   = false;    // модуль отвечает, но дата негодна
    bool     rtcDriftValid_ = false;
    int32_t  rtcDriftSec_  = 0;
    uint32_t rtcReads_     = 0;
    uint32_t rtcErrors_    = 0;
    uint32_t rtcWrites_    = 0;

    uint32_t sntpAttempts_ = 0;
    uint32_t sntpSets_     = 0;

    bool     networkUp_    = false;
    uint32_t nextSntpMs_   = 0;
    uint32_t nextRtcMs_    = 0;

    // Предыдущее прочитанное системное время — по нему видно момент, когда
    // время появилось или было поправлено. Счётчик, а не флаг: поправок
    // может быть много (каждая синхронизация), и молчать о них нельзя.
    uint32_t lastSysEpoch_ = 0;
    bool     lastSysValid_ = false;
    uint32_t lastCheckMs_  = 0;   // millis() на момент последней сверки времени
};

Clock& clock();

} // namespace th

#endif // TH_CLOCK_H