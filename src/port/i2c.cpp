/**
 * i2c.cpp — реализация port/i2c.h.
 *
 * Отличие платформ здесь ровно одно: предохранитель от зависшего SDA.
 * На ESP8266 это предел растяжения тактовой (setClockStretchLimit), потому что
 * у программного I2C нет другого способа прервать транзакцию. На ESP32 I2C
 * аппаратный и разрывает её сам, поэтому вместо предела растяжения
 * выставляется таймаут транзакции.
 *
 * Значение берётся из TH_I2C_STRETCH_LIMIT_US (config.h) в обоих случаях:
 * это одна и та же физическая величина «сколько ждать от зависшей шины»,
 * просто платформы называют её по-разному. Держать две разные константы
 * значило бы со временем разъехаться.
 */
#include "i2c.h"
#include "target.h"
#include "config.h"

#include <Wire.h>

namespace port {

#if defined(TH_PLATFORM_ESP8266)

void i2cBegin(int sdaPin, int sclPin, uint32_t clockHz) {
    Wire.begin(sdaPin, sclPin);
    Wire.setClock(clockHz);
    // Единственный предохранитель от зависшего SDA на ESP8266: у программного
    // I2C нет API таймаута транзакции. Значение задано явно, а не оставлено
    // умолчанию (1500 мкс), потому что умолчание не выдерживает растяжения
    // в 1 мс — а это ровно тот случай, для которого предохранитель и нужен.
    Wire.setClockStretchLimit(TH_I2C_STRETCH_LIMIT_US);
}

#else  // ESP32

void i2cBegin(int sdaPin, int sclPin, uint32_t clockHz) {
    Wire.begin(sdaPin, sclPin);
    Wire.setClock(clockHz);
    // Тот же предохранитель, другим механизмом: аппаратный I2C ESP32 сам
    // разрывает транзакцию по таймауту. Величина та же, что и предел
    // растяжения на ESP8266, — это одна физическая величина «сколько ждать
    // от зависшей шины», просто называется по-разному.
    Wire.setTimeOut((uint32_t)(TH_I2C_STRETCH_LIMIT_US / 1000u) + 1u);
}

#endif

bool i2cReadRegs(uint8_t devAddr, uint8_t reg, uint8_t* dst, size_t count) {
    if (count == 0) return true;
    Wire.beginTransmission(devAddr);
    Wire.write(reg);
    // endTransmission() возвращает 0 при успешном подтверждении. Второй
    // аргумент (stop) — true: за адресом регистра чтение продолжается с
    // того же адреса, и это поведение одинаково у обоих ядер.
    if (Wire.endTransmission(false) != 0) return false;

    const size_t got = Wire.requestFrom((int)devAddr, (int)count);
    if (got != count) return false;
    for (size_t i = 0; i < count; i++) {
        dst[i] = (uint8_t)Wire.read();
    }
    return true;
}

bool i2cWriteRegs(uint8_t devAddr, uint8_t reg, const uint8_t* src, size_t count) {
    if (count == 0) return true;
    Wire.beginTransmission(devAddr);
    Wire.write(reg);
    for (size_t i = 0; i < count; i++) {
        Wire.write(src[i]);
    }
    return Wire.endTransmission(true) == 0;
}

} // namespace port
