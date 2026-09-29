/**
 * log.h — компактный диагностический вывод в Serial.
 *
 * Требование [SPEC §24]: подробный лог состояния термостата.
 * Строки собираются вручную (без String), чтобы не фрагментировать кучу
 * на ESP8266 во время работы регулятора.
 *
 * Пространство имён называется tlog, а не log, потому что math.h уже
 * объявляет глобальную функцию log() — пересечение привело бы к ошибке
 * компиляции при включении <math.h> в filters.h.
 */
#ifndef TH_LOG_H
#define TH_LOG_H

#include <Arduino.h>

namespace tlog {

enum Level : uint8_t {
    LVL_NONE  = 0,
    LVL_ERROR = 1,
    LVL_WARN  = 2,
    LVL_INFO  = 3,
    LVL_DEBUG = 4
};

void begin();
void setLevel(Level lvl);
Level level();

/** [A-L15] Отметить начало нового прохода петли: открывает окно, в котором
 *  суммарное время вывода ограничено. Вызывается из loop() перед работой. */
void loopBegin();

/** Печатает строку с переводом строки, если lvl <= текущего уровня. */
void println(Level lvl, const __FlashStringHelper* msg);

/** printf-подобный вывод. Используется только для событий, не в горячем цикле. */
void printf(Level lvl, const char* fmt, ...);

void raw(const __FlashStringHelper* msg);

} // namespace tlog

// Короткие макросы для читаемости кода.
#define logPrint(lvl, ...) ::tlog::printf(lvl, __VA_ARGS__)
#define logError(msg) ::tlog::println(::tlog::LVL_ERROR, msg)
#define logWarn(msg)  ::tlog::println(::tlog::LVL_WARN,  msg)
#define logInfo(msg)  ::tlog::println(::tlog::LVL_INFO,  msg)
#define logDebug(msg) ::tlog::println(::tlog::LVL_DEBUG, msg)

#endif // TH_LOG_H
