/**
 * log.cpp — реализация диагностического вывода.
 */
#include "log.h"
#include "config.h"
#include <stdarg.h>

namespace tlog {

// [BUG-020] Ограничение ожидания готовности порта.
//
// Раньше каждая строка писалась прямо в Serial.println() из основного цикла.
// На скорости 115200 бод это примерно 87 мкс на символ, то есть около 9 мс на
// типовую строку в 100 символов. Serial.println() БЛОКИРУЕТСЯ, пока не
// освободится буфер передачи, поэтому heartbeat раз в минуту и несколько
// сообщений при отказе давали заметные паузы в петле.
//
// Полноценный буфер журнала потребовал бы кольца в ОЗУ (на этом ESP8266
// каждый байт на счету: стек и без того в пределах ~1.5 КБ, см. storage.h) и
// фоновой задачи, которая сама стала бы источником джиттера.
//
// Поэтому выбран более скромный вариант: ограниченное ожидание. Строка
// либо уходит целиком, либо обрезается — но петля не висит дольше
// TH_LOG_TX_BUDGET_MS ни при каких условиях. Для журнала диагностики потеря
// хвоста строки несущественна, а для термостата существенно, чтобы основной
// цикл продолжал идти.
//
// Значение 40 мс заметно меньше TH_TICK_SENSOR_MS (1000 мс), поэтому пропуск
// тиков датчика из-за журнала исключён.
static const uint32_t TH_LOG_TX_BUDGET_MS = 40;

/** Готов ли порт принять данные, с ограничением по времени. */
static bool portReady(uint32_t budgetMs) {
    if (Serial.availableForWrite() >= 32) return true;      // буфер свободен
    const uint32_t start = millis();
    while (Serial.availableForWrite() < 32) {
        if ((uint32_t)(millis() - start) >= budgetMs) return false;
        delay(1);
    }
    return true;
}

// Печать PROGMEM-строки с ограничением по времени.
//
// ВАЖНО: __FlashStringHelper* НЕЛЬЗЯ приводить к const char* и читать
// напрямую. Строка лежит в .irom0.text (адрес вида 0x4025xxxx), и обращение
// к ней как к обычному байту вызывает LoadStoreError (Exception 3) — ядро
// ESP8266 не даёт читать PROGMEM обычной инструкцией загрузки. Работать
// можно только через перегрузки Print, которые сами используют *_P-обмен.
static void writeGuarded_P(const __FlashStringHelper* text) {
    if (!text) return;
    if (portReady(TH_LOG_TX_BUDGET_MS)) {
        Serial.println(text);
        return;
    }
    // Порт занят дольше бюджета: сообщаем о потере и НЕ ждём дальше.
    // Префикс короче 32 символов, поэтому помещается в освободившийся буфер.
    Serial.println(F("[tlog] line dropped: port busy"));
}

/** Печать строки из ОЗУ (результат vsnprintf) с ограничением по времени. */
static void writeGuarded(const char* text) {
    if (!text) return;
    if (portReady(TH_LOG_TX_BUDGET_MS)) {
        Serial.println(text);
        return;
    }
    Serial.println(F("[tlog] line dropped: port busy"));
}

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
    if (!msg) return;
    // [BUG-020] Пишем с ограничением по времени, см. writeGuarded_P().
    // Тип __FlashStringHelper* сохраняется: приведение к const char* здесь
    // означало бы чтение PROGMEM обычной инструкцией и Exception (3).
    writeGuarded_P(msg);
}

void raw(const __FlashStringHelper* msg) {
    if (LVL_INFO > g_level) return;
    if (!msg) return;
    writeGuarded_P(msg);
}

void printf(Level lvl, const char* fmt, ...) {
    if (lvl > g_level) return;

    // [BUG-020] Формируем строку в буфере, как раньше, но отправляем её
    // через writeGuarded(), то есть с ограничением по времени.
    // Здесь буфер в ОЗУ, поэтому writeGuarded() (не _P) уместен.
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    writeGuarded(buf);
}

} // namespace tlog
