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
    // [v3] Когда состоялись последние события с часами. Интерфейс обязан
    // показывать их рядом с источником: «NTP» без даты последней синхронизации
    // означает «когда-то», а владелец именно в этой строке ищет ответ, если
    // часы ушли. 0 = события не было.
    uint32_t    lastNtpSyncUtc = 0;    // последний УСПЕШНЫй set от SNTP
    uint32_t    lastRtcCheckUtc = 0;   // последнее успешное чтение RTC
    uint32_t    lastRtcWriteUtc = 0;   // последняя запись времени в RTC
    // [v3] Величина последней правки системного времени, секунды. Именно та
    // поправка, которую видно в журнале как «time corrected by N s». Знак
    // совпадает со знаком исправления: положительное — часы перевели вперёд.
    int32_t     lastCorrectionSeconds = 0;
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

    /**
     * [D-02] Время пригодно для ПРИНЯТИЯ РЕШЕНИЙ, а не только для показа.
     *
     * Время, взятое из RTC с признаком «осциллятор останавливался», правдоподобно
     * и при этом заведомо неверно: без батарейки часы стоят с момента последнего
     * питания, и это может быть год назад. Показывать такую дату можно (она
     * честно помечена в интерфейсе), но действовать по ней — нельзя: расписание
     * выбрало бы точку по неверной минуте суток, и отопление пошло бы не по
     * расписанию, молча.
     *
     * Поэтому доверие отдельное от наличия времени:
     *   * SNTP подтвердил время недавно — доверяем, независимо от RTC;
     *   * RTC без признака остановки — доверяем (часы шли на батарейке);
     *   * RTC с признаком остановки — НЕ доверяем до первой синхронизации.
     *
     * SNTP подтверждение доверено не дольше TH_SNTP_TRUST_MAX_AGE_SEC.
     * После этого расписание ждёт нового подтверждения, даже если часы
     * продолжают идти и остаются пригодны для отображения.
     */
    bool timeTrusted() const {
        if (!valid_) return false;
        if (source_ == ClockSource::kSntp) {
            if (lastNtpSyncUtc_ == 0u) return false;
            const uint32_t age = epochUtc_ - lastNtpSyncUtc_;
            return age <= TH_SNTP_TRUST_MAX_AGE_SEC;
        }
        return source_ == ClockSource::kRtc && !rtcOscStopped_;
    }

    uint32_t epochUtc() const { return valid_ ? epochUtc_ : 0u; }

private:
    /** Чтение времени из RTC. Различаются три исхода: модуль ответил и
     *  время годно, модуль не ответил (провод/питание), модуль ответил, но
     *  регистры содержат мусор. */
    enum class RtcRead : uint8_t { kOk, kBusError, kBadData };
    RtcRead rtcRead(ds3231::DateTime& out);
    /** Запись времени в RTC (UTC) и снятие признака «осциллятор стоял».
     *  Двухфазная: сначала негодное состояние, затем верное время — см. .cpp. */
    bool rtcWrite(const ds3231::DateTime& dt);

    void rtcService(uint32_t nowMs);
    void sntpService(uint32_t nowMs);
    /** Ответ SNTP подтвердил уже верное время: скачка нет, поправки нет,
     *  но источником становится SNTP, а не RTC. */
    void onSntpConfirmed(uint32_t epochUtc, uint32_t nowMs);
    /** jumpSeconds — величина поправки для журнала и снимка; 0 = время
     *  появилось впервые, а не было исправлено. */
    void onSystemTime(uint32_t epochUtc, uint32_t nowMs, int32_t jumpSeconds);
    void anchorGraph(int64_t epochUtc, uint32_t nowMs);

    bool     valid_        = false;
    ClockSource source_    = ClockSource::kNone;
    uint32_t epochUtc_     = 0;

    bool     rtcEverDetected_ = false;  // После первого ответа сохраняем восстановление связи.
    bool     rtcPresent_   = false;
    bool     rtcOscStopped_ = false;
    bool     rtcBadData_   = false;    // модуль отвечает, но дата негодна
    bool     rtcDriftValid_ = false;
    // Предупреждение о негодной дате уже напечатано. Отдельный флаг, а не
    // rtcBadData_: он принадлежит вызывающему коду и означает «состояние
    // замечено», а этот — «строка в журнале уже была», иначе при негодной дате
    // в журнал уходила бы строка каждые TH_RTC_RETRY_MS.
    bool     rtcReadWarned_ = false;
    // Неудачных обращений к шине (kBusError) ПОДРЯД. Ноль после любого
    // ответа модуля; чтение в begin() засчитывается как первая попытка.
    uint8_t  rtcBusAttempts_ = 0;
    int32_t  rtcDriftSec_  = 0;
    uint32_t rtcReads_     = 0;
    uint32_t rtcErrors_    = 0;
    uint32_t rtcWrites_    = 0;

    uint32_t sntpAttempts_ = 0;
    uint32_t sntpSets_     = 0;
    // «Мы спросили и ответа ещё нет». Ставится ТОЛЬКО там, где вопрос
    // действительно задан: в sntpService() при configTime() и в onNetworkUp().
    // Изначально ЛОЖНО, и это не формальность: при `true` от рождения
    // прошивка подтверждала синхронизацию ДО первого запроса. Причина —
    // sntp_get_current_timestamp() без клиента SNTP возвращает ход
    // СИСТЕМНЫХ часов, он совпадает с epochUtc_, разница нулевая, и в журнал
    // писалось «NTP confirmed the time» при любом состоянии сети.
    // Найдено на стенде: подтверждение приходило раньше первого запроса.
    bool     sntpPending_  = false;
    // Значение sntp_get_current_timestamp() на момент последнего запроса.
    // Ответом считается значение, ОТЛИЧАЮЩЕЕСЯ от него: само lwip
    // подставляет полученное время и в системные часы, поэтому сравнение
    // с системным временем всегда давало бы «равно» и ответа не было видно
    // никогда.
    uint32_t sntpStampAtRequest_ = 0;
    uint32_t lastNtpSyncUtc_  = 0;
    uint32_t lastRtcCheckUtc_ = 0;
    uint32_t lastRtcWriteUtc_ = 0;
    int32_t  lastCorrectionSec_ = 0;

    bool     networkUp_    = false;
    uint32_t nextSntpMs_   = 0;
    uint32_t nextRtcMs_    = 0;
    // Смещение, которым была посчитана последняя привязка графика к календарю.
    // Смена часового пояса обязана перепривязать её заново, иначе подписи
    // графика остались бы в старом смещении до следующей правки часов [D-05].
    int32_t  graphAnchorOffset_ = 0x7FFFFFFF;   // «не привязывано ни разу»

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
