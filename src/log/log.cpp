/**
 * log.cpp — реализация диагностического вывода.
 *
 * Формат строки: "L <время 14> [MODULE] - текст". Поле времени — либо
 * "ДД.ММ ЧЧ:ММ:СС" (когда часы заданы), либо "up Ч:ММ:СС.мс" (uptime).
 * Вся строка собирается в ОДИН буфер и уходит одним Serial.println():
 * на ESP32 логи могут вызываться из обработчиков AsyncTCP (другая задача),
 * и двухчастная запись рвала бы строки.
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

// ---------------------------------------------------------------------------
//  Префикс строки: время и модуль
// ---------------------------------------------------------------------------

static TimeSourceFn s_timeSource = nullptr;

static Level g_level = LVL_INFO;

void setTimeSource(TimeSourceFn fn) { s_timeSource = fn; }

/** Дни-с-эпохи → {год, месяц, день}. Алгоритм Говарда Хиннанта
 *  (civil_from_days), без таблиц и strftime: у ESP8266 их нет, а своя
 *  таблица месяцев стоила бы flash. */
static void civilFromDays(int64_t z, int& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);            // [0, 146096]
    const unsigned yoe = (doe - doe / 1460 + doe / 36524
                          - doe / 146096) / 365;                  // [0, 399]
    y = (int)yoe + (int)era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100); // [0, 365]
    const unsigned mp = (5 * doy + 2) / 153;                      // [0, 11]
    d = doy - (153 * mp + 2) / 5 + 1;                             // [1, 31]
    m = mp < 10 ? mp + 3 : mp - 9;                                // [1, 12]
    if (m <= 2) y += 1;
}

/** "ДД.ММ ЧЧ:ММ:СС" в местном времени (UTC + offsetMin). */
static void formatStamp(const Stamp& st, char* out) {
    const int64_t local = (int64_t)st.epochUtc + (int64_t)st.offsetMin * 60;
    int64_t day = local / 86400;
    const int64_t tod = local % 86400;
    if (tod < 0) { day -= 1; }   // отрицательное смещение к западу
    int y;
    unsigned mo, d;
    civilFromDays(day, y, mo, d);
    const unsigned hh = (unsigned)(tod / 3600);
    const unsigned mm = (unsigned)((tod % 3600) / 60);
    const unsigned ss = (unsigned)(tod % 60);
    out[0] = (char)('0' + d / 10);
    out[1] = (char)('0' + d % 10);
    out[2] = '.';
    out[3] = (char)('0' + mo / 10);
    out[4] = (char)('0' + mo % 10);
    out[5] = ' ';
    out[6] = (char)('0' + hh / 10);
    out[7] = (char)('0' + hh % 10);
    out[8] = ':';
    out[9] = (char)('0' + mm / 10);
    out[10] = (char)('0' + mm % 10);
    out[11] = ':';
    out[12] = (char)('0' + ss / 10);
    out[13] = (char)('0' + ss % 10);
    out[14] = '\0';
}

/** "up Ч:ММ:СС.мс" от включения питания. */
static void formatUptime(char* out) {
    const uint32_t ms = millis();
    const uint32_t h = ms / 3600000UL;
    const uint32_t rem = ms % 3600000UL;
    const uint32_t m = rem / 60000UL;
    const uint32_t s = (rem / 1000UL) % 60UL;
    const uint32_t f = rem % 1000UL;
    snprintf(out, 20, "up %lu:%02lu:%02lu.%03lu",
             (unsigned long)h, (unsigned long)m,
             (unsigned long)s, (unsigned long)f);
}

/** Символ уровня для префикса. */
static char levelChar(Level lvl) {
    switch (lvl) {
        case LVL_ERROR: return 'E';
        case LVL_WARN:  return 'W';
        case LVL_INFO:  return 'I';
        case LVL_DEBUG: return 'D';
        default:        return '?';
    }
}

/** Собрать строку целиком в buf и отправить одним println. */
static void emit(Level lvl, const char* mod, const char* fmt, va_list ap) {
    if (lvl > g_level) return;

    char buf[192];
    size_t n = 0;

    buf[n++] = levelChar(lvl);
    buf[n++] = ' ';

    // Поле времени, фиксированная ширина 14.
    Stamp st;
    bool haveTime = false;
    if (s_timeSource && s_timeSource(st)) haveTime = st.valid;
    if (haveTime) {
        char timeField[15];
        formatStamp(st, timeField);
        memcpy(buf + n, timeField, 14);
        n += 14;
    } else {
        char timeField[20];
        formatUptime(timeField);
        const size_t tl = strlen(timeField);
        memcpy(buf + n, timeField, tl);
        n += tl;
        // Добить пробелами до ширины 14, чтобы столбец не «прыгал» при
        // переходе uptime → дата (после 10 часов uptime длиннее — рост
        // допускается: ветка встречается только без RTC/сети).
        while (n < 2 + 14) buf[n++] = ' ';
    }
    buf[n++] = ' ';

    // Модуль в скобках, дополненный до ширины 6.
    buf[n++] = '[';
    size_t mi = 0;
    if (mod) {
        const size_t ml = strlen(mod);
        for (; mi < ml && mi < 6; ++mi) buf[n++] = mod[mi];
    }
    while (mi < 6) { buf[n++] = ' '; ++mi; }
    buf[n++] = ']';
    buf[n++] = ' ';
    buf[n++] = '-';
    buf[n++] = ' ';

    // [BUG-020] Формируем строку в буфере, как раньше, но отправляем её
    // через writeGuarded(), то есть с ограничением по времени. Буфер в ОЗУ,
    // поэтому writeGuarded() (не _P) уместен. vsnprintf обрезает молча —
    // это задокументированное ограничение (см. log.h).
    vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    writeGuarded(buf);
}

void begin() {
#if TH_SERIAL_RX_BUF > 0
    // Ставится ДО begin(): при отсутствии _uart сеттер только запоминает
    // размер, и uart_init аллоцирует сразу TH_SERIAL_RX_BUF байт вместо
    // дефолтных 256 — см. обоснование у TH_SERIAL_RX_BUF в config.h.
    Serial.setRxBufferSize(TH_SERIAL_RX_BUF);
#endif
    Serial.begin(TH_SERIAL_BAUD);
    Serial.setTimeout(50);
    // Ограниченное ожидание готовности порта (не более 100 мс).
    // Никаких бесконечных блокировок в setup() быть не должно.
    uint32_t start = millis();
    while (!Serial && (millis() - start) < 100) {
        delay(1);
    }
    // [DEBUG] Сборка с TH_DEBUG_LOG=1 включает debug-вывод с самого старта.
#ifdef TH_DEBUG_LOG
    g_level = LVL_DEBUG;
#else
    g_level = LVL_INFO;
#endif
}

void setLevel(Level lvl) { g_level = lvl; }
Level level()            { return g_level; }

void raw(const __FlashStringHelper* msg) {
    if (LVL_INFO > g_level) return;
    if (!msg) return;
    writeGuarded_P(msg);
}

void printf(Level lvl, const char* mod, const char* fmt, ...) {
    if (lvl > g_level) return;
    va_list ap;
    va_start(ap, fmt);
    emit(lvl, mod, fmt, ap);
    va_end(ap);
}

} // namespace tlog