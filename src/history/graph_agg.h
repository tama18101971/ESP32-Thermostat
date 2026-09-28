#ifndef TH_GRAPH_AGG_H
#define TH_GRAPH_AGG_H

/**
 * graph_agg.h — ЧИСТАЯ арифметика часового агрегата графика [SPEC §13].
 *
 * Почему отдельный файл без Arduino.h и без зависимостей:
 *   агрегат — единственная часть новой подсистемы, которую можно проверить
 *   нативным тестом (test/test_algorithm_equivalence). Всё остальное
 *   (Storage, LittleFS, WebSocket) нативно не собирается.
 *
 *   Эти функции используются и прошивкой (src/history/history.cpp), и
 *   тестом. Именно это делает тест честным: он проверяет НАСТОЯЩИЙ код,
 *   а не его копию. Раньше логика была продублирована в тесте, и баг
 *   с hourIdx (= 0 у всех агрегатов) проходил тесты как зелёный.
 *
 * hourIdx — индекс часа ОТ БАЗОВОГО часа, не Unix-время: у ESP8266 нет
 * RTC, абсолютное время после перезагрузки неизвестно, а относительный
 * индекс переживает перезагрузку и однозначно задаёт порядок точек.
 */

#include <stdint.h>

namespace th {
namespace gagg {

/** Накопитель текущего часа. Только ОЗУ, без побочных эффектов. */
struct Accum {
    int32_t  sumCenti   = 0;   // сумма температур в сотых градуса
    int16_t  minCenti   = 0;
    int16_t  maxCenti   = 0;
    uint16_t relaySec   = 0;   // секунд работы реле в этом часу
    uint16_t samples    = 0;   // число валидных измерений
};

/** Температура → сотые градуса с насыщением (±327.67 °C). */
inline int16_t toCenti(float v) {
    float s = v * 100.0f;
    if (s >  32767.0f) s =  32767.0f;
    if (s < -32767.0f) s = -32767.0f;
    return (int16_t)s;
}

/** Признак «за час не было ни одного достоверного измерения».
 *  ±327.67 °C физически недостижимы для DS18B20 (-55…125 °C),
 *  поэтому значение однозначно и не конфликтует с реальной температурой. */
static const int16_t NO_DATA = (int16_t)-32768;

/** Добавить измерение в накопитель.
 *  @param dtSec  реальные секунды с предыдущего вызова, если реле включено.
 *  Время реле считается по dt, а НЕ по числу вызовов: accumulate()
 *  зовётся раз в секунду, но и по «раз в вызов» сумма теряла бы точность
 *  на границах часа. */
inline void accumulate(Accum& a, bool tempValid, float tempC,
                       bool relay, uint32_t dtSec) {
    if (tempValid) {
        const int16_t c = toCenti(tempC);
        if (a.samples == 0) { a.minCenti = c; a.maxCenti = c; }
        else {
            if (c < a.minCenti) a.minCenti = c;
            if (c > a.maxCenti) a.maxCenti = c;
        }
        a.sumCenti += c;
        if (a.samples < 0xFFFF) a.samples++;
    }
    if (relay && dtSec > 0) {
        const uint32_t room = (uint32_t)(0xFFFFu - a.relaySec);
        a.relaySec = (uint16_t)(a.relaySec + (dtSec < room ? dtSec : room));
    }
}

/** Свести накопитель в готовый агрегат. */
inline void close(const Accum& a, int16_t& minCenti, int16_t& maxCenti,
                  int16_t& avgCenti) {
    if (a.samples == 0) {
        minCenti = NO_DATA;
        maxCenti = NO_DATA;
        avgCenti = NO_DATA;
        return;
    }
    minCenti = a.minCenti;
    maxCenti = a.maxCenti;
    avgCenti = (int16_t)(a.sumCenti / (int32_t)a.samples);
}

/** hourIdx агрегата: базовый час + позиция в накапливаемой странице.
 *
 *  Именно здесь раньше стоял литерал 0 — все точки попадали на один X,
 *  и график вырождался в пустую сетку. Вынесено в функцию, чтобы это
 *  нельзя было повторить незаметно. */
inline uint16_t hourIndex(uint16_t baseHourIdx, uint16_t pageFill) {
    return (uint16_t)(baseHourIdx + pageFill);
}

} // namespace gagg
} // namespace th

#endif // TH_GRAPH_AGG_H