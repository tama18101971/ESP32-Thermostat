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
#include <stddef.h>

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

/** [A-M1] Пришла ли граница часа.
 *
 *  Вынесено в чистую функцию, потому что условие «прошёл ли час» — это
 *  ровно то место, где нужна автоматическая проверка: в самом GraphHistory
 *  оно смешивалось с отсчётом dt для накопления, и из-за этого
 *  isHourDue() никогда не срабатывала (см. комментарий в history.h).
 *
 *  startMs == 0 означает «час ещё не начат»: границы не было, закрывать
 *  нечего. Разность берётся как беззнаковая — millis() переполняется
 *  каждые 49,7 суток, и знаковое сравнение там недопустимо. */
inline bool hourDue(uint32_t startMs, uint32_t nowMs, uint32_t hourMs) {
    if (startMs == 0) return false;
    return (uint32_t)(nowMs - startMs) >= hourMs;
}

/** [D-04] Календарный час, соответствующий hourIdx = 0.
 *
 *  localSec     — местное время (UTC + смещение) в момент привязки, сек;
 *  bucketAgeSec — сколько секунд накапливается ТЕКУЩИЙ агрегат.
 *  hourIdx = 0 соответствует не текущему часу календаря, а началу того
 *  агрегата, который накапливается прямо сейчас.
 *
 *  Почему нельзя проще («текущий час минус номер»). Границы агрегатов не
 *  обязаны совпадать с границами часов календаря: если время появилось не с
 *  первой секунды работы (нет RTC, SNTP ответил через минуту — или через
 *  час), границы остаются от момента включения питания. Тогда «текущий час
 *  минус hourIdx» подписал бы все точки неверно, причём ОДИНАКОВО и
 *  неверно: смещение постоянное, и глаз его не ловит.
 *
 *  Поэтому фаза учитывается явно: начало накапливаемого агрегата по
 *  календарю = localSec − bucketAgeSec, и база отсчитывается от него.
 *
 *  @return Unix-час начала отсчёта (как и hourIdx, уходит в uint32).
 */
inline uint32_t anchorBaseEpochHour(int64_t localSec, uint32_t bucketAgeSec,
                                    uint16_t baseHourIdx, uint8_t pageFill) {
    int64_t bucketStart = localSec - (int64_t)bucketAgeSec;
    if (bucketStart < 0) bucketStart = 0;
    const uint32_t bucketStartHour = (uint32_t)(bucketStart / 3600);
    const uint32_t nextIdx = (uint32_t)baseHourIdx + (uint32_t)pageFill;
    // Вычитание беззнаковое и намеренно без «защиты»: nextIdx ограничен
    // uint16 (не больше 65535), а Unix-час сегодняшнего дня — около 5·10^5,
    // то есть поделённая отрицательным числом база невозможна. Если формат
    // hourIdx когда-нибудь расширят, здесь появится ошибка — и это правильно:
    // молчаливый переход к 2000 году заметен, а переполнение — нет.
    return bucketStartHour - nextIdx;
}

/** [A-M2] Сортировка пары «ключ → индекс» по ключу.
 *
 *  Сортируются ИНДЕКСЫ, а не данные: самих агрегатов в ОЗУ нет (они читаются
 *  из Flash по запросу), и копия 144 * 10 байт означала бы 1.4 КБ DRAM при
 *  бюджете стека ~1.5 КБ. Ключи переставляются вместе с индексами — иначе
 *  индекс перестал бы указывать на свой ключ.
 *
 *  Нужна потому, что страницы пишутся кольцом (writePage_ = (p+1) % 8), а
 *  чтение идёт по типам записей REC_GRAPH_P0..P7: после первого оборота
 *  (8 * 18 ч ≈ 6 суток) массив выдавался НЕ по времени. Интерфейс соединяет
 *  точки линией в порядке массива, то есть рисовал зигзаг через всю
 *  историю.
 *
 *  После вызова key[i] — ключ i-й записи в НОВОМ порядке, idx[i] — её
 *  позиция в исходном массиве. Устойчива: одинаковые ключи сохраняют
 *  исходный порядок.
 *
 *  Сортировка вставками: 144 элемента ≈ 10 тыс. операций, дешевле любого
 *  выделения памяти.
 *  @param n сколько элементов сортировать. */
inline void sortByKey(uint16_t* idx, uint16_t* key, uint16_t n) {
    for (uint16_t i = 1; i < n; i++) {
        const uint16_t vi = idx[i];
        const uint16_t vk = key[i];
        uint16_t       j  = i;
        while (j > 0 && key[j - 1] > vk) {
            idx[j] = idx[j - 1];
            key[j] = key[j - 1];
            j--;
        }
        idx[j] = vi;
        key[j] = vk;
    }
}

} // namespace gagg
} // namespace th

#endif // TH_GRAPH_AGG_H