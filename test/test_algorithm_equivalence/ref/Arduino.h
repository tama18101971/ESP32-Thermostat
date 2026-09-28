/*
 * Arduino.h — минимальная заглушка для нативных (native) тестов.
 *
 * Нужна, чтобы ОРИГИНАЛЬНЫЕ исходники GyverRelay и GyverFilters
 * (скопированные в ./ref без единой правки) компилировались на хосте.
 *
 * Ключевая деталь: millis() возвращает УПРАВЛЯЕМОЕ значение g_fakeMillis.
 * Это позволяет сравнивать не только compute(dt), но и полный путь
 * getResult() оригинальной библиотеки с getResultAt() нашего порта,
 * подавая обоим одну и ту же последовательность моментов времени.
 */
#ifndef TH_TEST_ARDUINO_H
#define TH_TEST_ARDUINO_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

/* Управляемое время для обоих вариантов регулятора. */
extern uint32_t g_fakeMillis;

static inline uint32_t millis()      { return g_fakeMillis; }
static inline uint32_t micros()      { return g_fakeMillis * 1000u; }
static inline void     delay(uint32_t) {}
static inline void     yield_() {}

typedef bool     boolean;
typedef uint8_t  byte;

#define HIGH 1
#define LOW  0
#define INPUT  0
#define OUTPUT 1
#define INPUT_PULLUP 2

#define F(x) (x)
#define PROGMEM
#define PSTR(x) (x)
#define pgm_read_byte(addr)  (*(const uint8_t *)(addr))

class __FlashStringHelper;
#define FPSTR(pstr_pointer) (reinterpret_cast<const __FlashStringHelper *>(pstr_pointer))

/* Минимальный String, достаточный для заголовков библиотек. */
class __FlashStringHelper;
#ifndef TH_TEST_NO_STRING
#include <string>
class String : public std::string {
public:
    String() {}
    String(const char* s) : std::string(s ? s : "") {}
    String& operator=(const char* s) { std::string::operator=(s ? s : ""); return *this; }
};
#endif

void pinMode(int, int);
void digitalWrite(int, int);
int  digitalRead(int);

#endif /* TH_TEST_ARDUINO_H */
