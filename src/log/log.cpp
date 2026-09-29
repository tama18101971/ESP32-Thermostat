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

// [A-L15] Бюджет НА ПРОХОД ПЕТЛИ.
//
// Ограничение выше действует на одну строку, а суммарного ограничения не
// было: обработчик, напечатавший двадцать строк подряд (неудачный запрос,
// отказы NVS, смена режима), держал порт по 40 мс каждую — то есть секунду
// и больше внутри одного прохода loop(). Тики датчиков при этом
// пропускаются, а запись в NVS успевает затянуться.
//
// Теперь сумма за проход ограничена. Окно «прохода» определяется временем:
// loopBegin() зовётся в начале каждого прохода, и если с начала окна
// прошло больше самого бюджета, значит предыдущий проход завершился и окно
// можно открыть заново. Отдельный счётчик вызовов не нужен и стоил бы
// изменений во всех местах вывода.
static const uint32_t TH_LOG_LOOP_BUDGET_MS = 80;
static uint32_t s_winStartMs = 0;   // начало текущего окна-прохода
static uint32_t s_winSpentMs = 0;   // израсходовано на строки в нём

/** Отметить начало нового прохода петли. */
void loopBegin() {
    const uint32_t now = millis();
    if (s_winStartMs == 0 ||
        (uint32_t)(now - s_winStartMs) > TH_LOG_LOOP_BUDGET_MS) {
        s_winStartMs = now;
        s_winSpentMs = 0;
    }
}

/** Исчерпан ли бюджет прохода. */
static bool budgetLeft() { return s_winSpentMs < TH_LOG_LOOP_BUDGET_MS; }

/** Зачесть потраченное на строку время. */
static void noteSpent(uint32_t startMs) {
    s_winSpentMs += (uint32_t)(millis() - startMs);
}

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
    if (budgetLeft() && portReady(TH_LOG_TX_BUDGET_MS)) {
        const uint32_t start = millis();
        Serial.println(text);
        noteSpent(start);
        return;
    }
    // Порт занят дольше бюджета или исчерпан бюджет прохода: сообщаем о
    // потере и НЕ ждём дальше. Префиксы короче 32 символов, поэтому
    // помещаются в освободившийся буфер.
    Serial.println(budgetLeft() ? F("[tlog] line dropped: port busy")
                                : F("[tlog] line dropped (loop budget)"));
}

/** Печать строки из ОЗУ (результат vsnprintf) с ограничением по времени. */
static void writeGuarded(const char* text) {
    if (!text) return;
    if (budgetLeft() && portReady(TH_LOG_TX_BUDGET_MS)) {
        const uint32_t start = millis();
        Serial.println(text);
        noteSpent(start);
        return;
    }
    Serial.println(budgetLeft() ? F("[tlog] line dropped: port busy")
                                : F("[tlog] line dropped (loop budget)"));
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
