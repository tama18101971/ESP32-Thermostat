/**
 * ble/ble_atc.h — разбор рекламы LYWSD03MMC с прошивкой ATC.
 *
 * ЧИСТЫЙ заголовок: не тянет Arduino/BLE, время и адрес передаются
 * аргументами. Поэтому правила разбора проверяются нативным тестом
 * (test/test_ble_adv) тем же кодом, что работает в прошивке.
 *
 * Поддерживаются два формата одного производителя:
 *
 *   Custom (pvvx, по умолчанию): AD len 0x12 (18), всего 19 Б, UUID 0x181A,
 *     MAC[6] LSB-first, температура int16 LE x0.01, влажность uint16 LE x0.01,
 *     напряжение uint16 LE мВ, заряд uint8 %, счётчик uint8, флаги uint8.
 *
 *   ATC (atc1441): AD len 0x10 (16), всего 17 Б, MAC[6] MSB-first,
 *     температура int16 LE x0.1, влажность uint8 %, заряд uint8 %,
 *     напряжение uint16 LE мВ, счётчик uint8.
 *
 * MAC в пакете ОБЯЗАН совпасть с адресом рекламы: без этой проверки любое
 * устройство с похожей структурой AD могло бы подсунуть чужие показания.
 */
#ifndef TH_BLE_ATC_H
#define TH_BLE_ATC_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "config.h"

namespace th {
namespace ble {

enum class AtcFormat : uint8_t {
    kNone   = 0,
    kCustom = 1,
    kAtc    = 2
};

enum class ParseStatus : uint8_t {
    kOk = 0,
    kNotAtc,       ///< нет AD-структуры 0x16/UUID 0x181A
    kBadLength,    ///< структура выходит за границу или длина не 18/16
    kMacMismatch,  ///< MAC из пакета не совпал с адресом рекламы
    kOutOfRange    ///< температура/влажность вне правдоподобного диапазона
};

/** Разобранное измерение. Температура и влажность — в сотых. */
struct AtcReading {
    uint8_t    mac[6];        ///< канон MSB-first (как печатается)
    AtcFormat  format = AtcFormat::kNone;
    int16_t    tempCenti = 0;      ///< °C x100
    uint16_t   humidityCenti = 0;  ///< % x100
    uint16_t   voltageMv = 0;      ///< 0 = неизвестно
    uint8_t    battery = 0xFF;     ///< 0..100, 0xFF = неизвестно
    uint8_t    counter = 0;        ///< счётчик измерения
    int8_t     rssi = 0;
    uint8_t    addrType = 0;
};

/** Сравнить два MAC-адреса (6 байт). */
inline bool macEqual(const uint8_t a[6], const uint8_t b[6]) {
    return memcmp(a, b, 6) == 0;
}

inline void macCopy(uint8_t dst[6], const uint8_t src[6]) {
    memcpy(dst, src, 6);
}

/**
 * Разобрать рекламу.
 *
 * @param adv      полезная нагрузка рекламы (AD-структуры)
 * @param len      длина нагрузки, байт
 * @param advMac   адрес рекламодателя, MSB-first
 * @param out      результат; заполняется только при kOk
 */
inline ParseStatus parseAtc(const uint8_t* adv, size_t len,
                            const uint8_t advMac[6], AtcReading& out) {
    if (!adv || !advMac) return ParseStatus::kNotAtc;

    size_t i = 0;
    while (i < len) {
        const uint8_t adLen = adv[i];
        if (adLen == 0) break;                    // конец AD-структур
        if ((size_t)adLen + 1 > len - i) return ParseStatus::kBadLength;

        const uint8_t* ad = adv + i;              // [len][type][data...]
        const size_t   adTotal = (size_t)adLen + 1;

        // 0x16 = Service Data, 16-bit UUID. Нас интересует только 0x181A.
        if (adLen >= 4 && ad[1] == 0x16 && ad[2] == 0x1A && ad[3] == 0x18) {
            AtcFormat fmt;
            if (adLen == 18)      fmt = AtcFormat::kCustom;
            else if (adLen == 16) fmt = AtcFormat::kAtc;
            else                  return ParseStatus::kBadLength;

            AtcReading r{};   // value-init: mac обнуляется, поля — NSDMI
            r.format = fmt;

            // MAC: Custom — LSB-first, ATC — MSB-first.
            if (fmt == AtcFormat::kCustom) {
                for (uint8_t b = 0; b < 6; b++) r.mac[b] = ad[9 - b];
            } else {
                for (uint8_t b = 0; b < 6; b++) r.mac[b] = ad[4 + b];
            }
            if (!macEqual(r.mac, advMac)) return ParseStatus::kMacMismatch;

            int16_t rawTemp;
            memcpy(&rawTemp, ad + 10, sizeof(rawTemp));

            uint16_t humCenti = 0;
            if (fmt == AtcFormat::kCustom) {
                uint16_t rawHum;
                memcpy(&rawHum, ad + 12, sizeof(rawHum));
                humCenti = rawHum;
                r.tempCenti = rawTemp;
                uint16_t mv;
                memcpy(&mv, ad + 14, sizeof(mv));
                r.voltageMv = (mv == 0 || mv == 0xFFFF) ? 0 : mv;
                r.battery   = (ad[16] <= 100) ? ad[16] : 0xFF;
                r.counter   = ad[17];
            } else {
                humCenti = (uint16_t)ad[12] * 100u;
                // int16 x0.1 °C -> сотые. Переполнение невозможно: диапазон
                // правдоподобности отсекается ниже, а int16*10 в int32.
                r.tempCenti = (int16_t)((int32_t)rawTemp * 10);
                r.battery   = (ad[13] <= 100) ? ad[13] : 0xFF;
                uint16_t mv;
                memcpy(&mv, ad + 14, sizeof(mv));
                r.voltageMv = (mv == 0 || mv == 0xFFFF) ? 0 : mv;
                r.counter   = ad[16];
            }

            const float tempC = (float)r.tempCenti * 0.01f;
            if (rawTemp == INT16_MIN ||
                tempC < TH_BLE_TEMP_MIN_C || tempC > TH_BLE_TEMP_MAX_C) {
                return ParseStatus::kOutOfRange;
            }
            if (humCenti > 10000u) return ParseStatus::kOutOfRange;

            r.humidityCenti = humCenti;
            r.addrType = 0;   // заполняет драйвер
            r.rssi     = 0;   // заполняет драйвер
            out = r;
            return ParseStatus::kOk;
        }

        i += adTotal;
    }
    return ParseStatus::kNotAtc;
}

} // namespace ble
} // namespace th

#endif // TH_BLE_ATC_H
