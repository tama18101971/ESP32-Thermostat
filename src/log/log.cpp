/**
 * log.cpp — реализация диагностического вывода.
 */
#include "log.h"
#include "config.h"
#include <stdarg.h>

namespace tlog {

static Level g_level = LVL_INFO;

void begin() {
    Serial.begin(TH_SERIAL_BAUD);
    Serial.setTimeout(50);
    // Ограниченное ожидание готовности порта (не более 100 мс).
    // Никаких бесконечных блокировок в setup() быть не должно.
    uint32_t start = millis();
    while (!Serial && (millis() - start) < 100) {
        delay(1);
    }
    g_level = LVL_INFO;
}

void setLevel(Level lvl) { g_level = lvl; }
Level level()            { return g_level; }

void println(Level lvl, const __FlashStringHelper* msg) {
    if (lvl > g_level) return;
    Serial.println(msg);
}

void raw(const __FlashStringHelper* msg) {
    if (LVL_INFO > g_level) return;
    Serial.println(msg);
}

void printf(Level lvl, const char* fmt, ...) {
    if (lvl > g_level) return;
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Serial.println(buf);
}

} // namespace tlog
