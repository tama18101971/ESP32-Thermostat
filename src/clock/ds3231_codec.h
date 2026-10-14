#ifndef TH_DS3231_CODEC_H
#define TH_DS3231_CODEC_H

/**
 * ds3231_codec.h — ЧИСТАЯ логика часов DS3231SN: BCD, календарь, эпоха,
 *                  форматирование.
 *
 * Зачем отдельный файл без Arduino.h: ровно здесь решается, примут ли часы
 * мусор из регистров и какое число окажется в журнале и в интерфейсе. I2C —
 * единственная часть этой задачи, которую нельзя проверить на стенде, а всё
 * остальное проверяется нативным тестом (test/test_algorithm_equivalence).
 * Приём тот же, что в graph_agg.h и clamp.h: тест проверяет НАСТОЯЩИЙ код
 * прошивки, а не его копию.
 *
 * Время в RTC хранится ВСЕГДА в UTC. Смещение к местному — настройка
 * пользователя, см. TH_DEFAULT_UTC_OFFSET_MIN в config.h; здесь есть только
 * арифметика сдвига.
 *
 * Порядок регистров и битов — datasheet DS3231SN, таблица регистров.
 * Формат BCD (двоично-десятичный), 24-часовой по умолчанию.
 */

#include <stdint.h>
#include <stddef.h>

namespace th {
namespace ds3231 {

struct DateTime {
    uint16_t year;    // полный год, 2000..2099
    uint8_t  month;   // 1..12
    uint8_t  day;     // 1..31
    uint8_t  hour;    // 0..23
    uint8_t  minute;  // 0..59
    uint8_t  second;  // 0..59
};

// ---------------------------------------------------------------------------
//  Карта регистров
// ---------------------------------------------------------------------------
enum Register : uint8_t {
    REG_SECOND = 0x00,
    REG_MINUTE = 0x01,
    REG_HOUR   = 0x02,
    REG_DAY    = 0x03,   // день недели, устройство его не использует
    REG_DATE   = 0x04,
    REG_MONTH  = 0x05,
    REG_YEAR   = 0x06,
    REG_CONTROL = 0x0E,
    REG_STATUS  = 0x0F
};

enum RegisterBit : uint8_t {
    // Регистр часов: 1 = 12-часовой формат. В 12-часовом режиме старший
    // бит часа (HOUR_PM) значит PM, иначе AM. Прошивка всегда пишет
    // 24-часовой формат, а читать умеет оба: если модуль выставлен
    // вручную в 12-часовом виде, это не повод объявлять время негодным.
    HOUR_12H  = 0x40,
    HOUR_PM   = 0x20,
    // Регистр месяца: 1 = век 21-й, то есть год 2100 + yy, а не 2000 + yy.
    MONTH_CENTURY = 0x20,
    // Статус: 1 = осциллятор останавливался (питание пропало без батареи),
    // и показания нельзя считать достоверными без сверки.
    STATUS_OSF = 0x80,
    // Управление: 1 = осциллятор ВЫКЛЮЧЕН. Такое состояние часы создаёт
    // только сам человек, но оставленный бит означает «время не идёт вообще»,
    // поэтому при первом обращении бит снимается.
    CONTROL_EOSC = 0x80
};

// ---------------------------------------------------------------------------
//  BCD
// ---------------------------------------------------------------------------
inline uint8_t bcdToBin(uint8_t bcd) {
    return (uint8_t)(((bcd >> 4) * 10u) + (bcd & 0x0Fu));
}

inline uint8_t binToBcd(uint8_t v) {
    return (uint8_t)(((v / 10u) << 4) | (v % 10u));
}

// BCD корректен, только если каждая тетрада — десятичная цифра. 0x5A не
// является числом: такой байт — признак мусора в регистре, а не времени.
inline bool bcdValid(uint8_t bcd) {
    return ((bcd >> 4) <= 0x09u) && ((bcd & 0x0Fu) <= 0x09u);
}

// ---------------------------------------------------------------------------
//  Календарь (григорианский, без часовых поясов)
// ---------------------------------------------------------------------------
// Реализация daysFromCivil/civilFromDays — стандартный алгоритм Howard
// Hinnant (public domain): работает с proleptic-григорианским календарём без
// таблиц и без деления с целой частью «по-русски», то есть одинаково и на
// ESP8266, и на стенде.

inline bool isLeapYear(uint16_t y) {
    return (y % 4u == 0u) && ((y % 100u != 0u) || (y % 400u == 0u));
}

inline uint8_t daysInMonth(uint16_t y, uint8_t m) {
    switch (m) {
        case 1: case 3: case 5: case 7: case 8: case 10: case 12: return 31;
        case 4: case 6: case 9: case 11: return 30;
        case 2:  return isLeapYear(y) ? 29u : 28u;
        default: return 0u;
    }
}

/** Дней от 1970-01-01 до указанной даты. */
inline int32_t daysFromCivil(int32_t y, uint8_t m, uint8_t d) {
    // Всё в int32: месяц приводится к int, потому что в формуле он участвует
    // со знаком (m - 3 для марта и далее). Приведение к uint8_t здесь дало бы
    // 253 вместо -3, и арифметика разъехалась бы на 256 месяцев.
    const int32_t mm = (int32_t)m;
    const int32_t dd = (int32_t)d;
    int32_t yy = y;
    yy -= (mm <= 2) ? 1 : 0;
    const int32_t era = (yy >= 0 ? yy : yy - 399) / 400;
    const int32_t yoe = yy - era * 400;                                  // 0..399
    const int32_t doy = (153 * (mm + (mm > 2 ? -3 : 9)) + 2) / 5 + dd - 1;
    const int32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;           // 0..146096
    return era * 146097 + doe - 719468;
}

/** Обратное преобразование: дни от 1970-01-01 -> календарная дата. */
inline void civilFromDays(int32_t z, DateTime& out) {
    z += 719468;
    const int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int32_t doe = z - era * 146097;                                // 0..146096
    const int32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int32_t y   = yoe + era * 400;
    const int32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int32_t mp  = (5 * doy + 2) / 153;                              // 0..11
    const int32_t d   = doy - (153 * mp + 2) / 5 + 1;
    const int32_t m   = mp + ((mp < 10) ? 3 : -9);
    out.year  = (uint16_t)(y + ((m <= 2) ? 1 : 0));
    out.month = (uint8_t)m;
    out.day   = (uint8_t)d;
}

// ---------------------------------------------------------------------------
//  Проверка и перевод в эпоху
// ---------------------------------------------------------------------------
// DS3231 держит год 2000..2099, и проверка заодно отсекает мусор: год 0 или
// 65535 не является «календарным», даже если формально влезает в два байта.
inline bool dateTimeValid(const DateTime& dt) {
    if (dt.year < 2000u || dt.year > 2099u) return false;
    if (dt.month < 1u || dt.month > 12u) return false;
    if (dt.day < 1u || dt.day > daysInMonth(dt.year, dt.month)) return false;
    if (dt.hour > 23u) return false;
    if (dt.minute > 59u) return false;
    if (dt.second > 59u) return false;
    return true;
}

/** Секунды с 1970-01-01T00:00:00Z. Поле должно быть проверено dateTimeValid(). */
inline int64_t epochFromUtc(const DateTime& dt) {
    const int64_t days = (int64_t)daysFromCivil((int32_t)dt.year, dt.month, dt.day);
    return days * 86400LL
         + (int64_t)dt.hour * 3600LL
         + (int64_t)dt.minute * 60LL
         + (int64_t)dt.second;
}

inline bool dateTimeFromEpoch(int64_t epoch, DateTime& out) {
    int64_t days = epoch / 86400LL;
    int64_t rem  = epoch % 86400LL;
    if (rem < 0) { rem += 86400LL; days -= 1; }
    civilFromDays((int32_t)days, out);
    out.hour   = (uint8_t)(rem / 3600);
    out.minute = (uint8_t)((rem % 3600) / 60);
    out.second = (uint8_t)(rem % 60);
    return true;
}

/** Секунды с 1970-01-01 в местном времени по фиксированному смещению. */
inline int64_t localSeconds(int64_t epochUtc, int32_t offsetMin) {
    return epochUtc + (int64_t)offsetMin * 60LL;
}

// ---------------------------------------------------------------------------
//  Регистры DS3231 <-> DateTime
// ---------------------------------------------------------------------------
//
// Чтение. Семь байт начиная с REG_SECOND, в порядке:
// секунды, минуты, часы, день недели, дата, месяц, год.
//
// [AUD-06 14.10] Раньше здесь были ВОСЕМЬ байт, и восьмым оказался регистр
// 0x07 — Alarm-1 Seconds, настройка будильника, а не показания часов. Его
// не-BCD значение (биты будильника не обязаны быть BCD) превращало
// РАБОЧИЙ RTC в kBadData: без сети часы объявлялись мёртвыми, и расписание
// уходило в no-time. Поэтому восьмой байт не читается и не проверяется —
// его судьбу решает тот, кто его пишет. Читает ровно 7 байт Clock::rtcRead();
// encode() по-прежнему заполняет 8-й байт нулём — это хвост двухфазовой
// записи, путь записи AUD-06 не трогает.
//
// Возвращает false на ЛЮБОЙ негодности, и вызывающий обязан это учитывать:
// подставленное «похожее на время» значение хуже отсутствия времени, потому
// что оно неотличимо от достоверного.
inline bool decode(const uint8_t* regs, DateTime& out) {
    for (uint8_t i = 0; i < 7u; i++) {
        if (!bcdValid(regs[i])) return false;
    }

    DateTime dt;
    dt.second = bcdToBin((uint8_t)(regs[0] & 0x7Fu));   // бит 7 = CH, счёт часов
    dt.minute = bcdToBin((uint8_t)(regs[1] & 0x7Fu));
    dt.day    = bcdToBin((uint8_t)(regs[4] & 0x3Fu));   // 6 бит: 1..31
    dt.month  = bcdToBin((uint8_t)(regs[5] & 0x1Fu));   // 5 бит: 1..12
    dt.year   = (uint16_t)(2000u + bcdToBin((uint8_t)(regs[6] & 0xFFu)));
    if (regs[5] & MONTH_CENTURY) dt.year = (uint16_t)(dt.year + 100u);

    const uint8_t rawHour = (uint8_t)(regs[2] & 0x7Fu);
    if (regs[2] & HOUR_12H) {
        // 12-часовой формат: 1..12, 12 = полночь при AM и полдень при PM.
        // Приведение к 24 часам обязано быть явным, иначе «12 AM» — это
        // либо полночь, либо полдень, и ошибка в одном случае из двенадцати
        // невидима глазом, но сдвигает всё расписание суточного цикла.
        const uint8_t h12 = bcdToBin((uint8_t)(rawHour & 0x1Fu));
        if (h12 < 1u || h12 > 12u) return false;
        const bool pm = (regs[2] & HOUR_PM) != 0;
        dt.hour = (uint8_t)(pm ? (h12 == 12u ? 12u : h12 + 12u)
                               : (h12 == 12u ? 0u : h12));
    } else {
        dt.hour = bcdToBin(rawHour);
    }

    if (!dateTimeValid(dt)) return false;
    out = dt;
    return true;
}

// Запись. Всегда 24-часовой формат и век 2000-х: устройство не нуждается в
// 12-часовом виде, а смешивать форматы в одном модуле нельзя.
inline void encode(const DateTime& dt, uint8_t* regs) {
    regs[0] = binToBcd(dt.second);              // CH = 0
    regs[1] = binToBcd(dt.minute);
    regs[2] = binToBcd(dt.hour);                // 12h = 0, PM = 0
    regs[3] = 0x01u;                             // день недели: значение не важно
    regs[4] = binToBcd(dt.day);
    regs[5] = binToBcd(dt.month);               // CENTURY = 0
    regs[6] = binToBcd((uint8_t)(dt.year - 2000u));
    regs[7] = 0x00u;
}

// ---------------------------------------------------------------------------
//  Форматирование
// ---------------------------------------------------------------------------
// Пишется вручную, а не snprintf: буфер лога в проекте режется молча на 192
// байтах (см. log.cpp), и любая вспомогательная строка формата здесь была бы
// лишней. Возвращает длину без завершающего нуля.
inline size_t put2(char* out, uint8_t v) {
    out[0] = (char)('0' + (char)(v / 10u));
    out[1] = (char)('0' + (char)(v % 10u));
    return 2;
}

inline size_t put4(char* out, uint16_t v) {
    put2(out, (uint8_t)(v / 100u));
    put2(out + 2, (uint8_t)(v % 100u));
    return 4;
}

/** "YYYY-MM-DD HH:MM:SS" — 19 символов. */
inline size_t formatUtc(int64_t epochUtc, char* out, size_t cap) {
    if (!out || cap < 20u) return 0;
    DateTime dt;
    dateTimeFromEpoch(epochUtc, dt);
    size_t n = 0;
    n += put4(out + n, dt.year);
    out[n++] = '-';
    n += put2(out + n, dt.month);
    out[n++] = '-';
    n += put2(out + n, dt.day);
    out[n++] = ' ';
    n += put2(out + n, dt.hour);
    out[n++] = ':';
    n += put2(out + n, dt.minute);
    out[n++] = ':';
    n += put2(out + n, dt.second);
    out[n] = '\0';
    return n;
}

/** То же в местном времени по фиксированному смещению offsetMin. */
inline size_t formatLocal(int64_t epochUtc, int32_t offsetMin, char* out, size_t cap) {
    return formatUtc(localSeconds(epochUtc, offsetMin), out, cap);
}

} // namespace ds3231
} // namespace th

#endif // TH_DS3231_CODEC_H