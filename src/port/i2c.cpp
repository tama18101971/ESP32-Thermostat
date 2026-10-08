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
#include "log.h"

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
    //
    // [FORMAT] Отказ шины журналируется ЗДЕСЬ, а не в ядре: у ESP32 Wire
    // печатает его сам в своём формате "[E][Wire.cpp:499]", который ломает
    // единый формат журнала (ядро отключено флагом CORE_DEBUG_LEVEL=0).
    // Один отказ = одна строка E [I2C] с адресом, регистром и кодом.
    const int err = (int)Wire.endTransmission(false);
    if (err != 0) {
        LOG_E("I2C", "endTransmission(0x%02X) err=%d (write reg=0x%02X)",
              devAddr, err, reg);
        return false;
    }

    const size_t got = Wire.requestFrom((int)devAddr, (int)count);
    if (got != count) {
        LOG_E("I2C", "requestFrom(0x%02X) got %u of %u B (reg=0x%02X)",
              devAddr, (unsigned)got, (unsigned)count, reg);
        return false;
    }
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
    const int err = (int)Wire.endTransmission(true);
    if (err != 0) {
        LOG_E("I2C", "endTransmission(0x%02X) err=%d (write reg=0x%02X n=%u)",
              devAddr, err, reg, (unsigned)count);
        return false;
    }
    return true;
}

} // namespace port
