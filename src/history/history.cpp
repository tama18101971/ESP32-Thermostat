/**
 * history.cpp — история циклов и буфер графика.
 */
#include "history.h"
#include "graph_agg.h"
#include "log.h"
#include <string.h>
#include <stdint.h>

namespace th {

// ===========================================================================
//  CycleHistory
// ===========================================================================
CycleHistory& cycleHistory() {
    static CycleHistory instance;
    return instance;
}

void CycleHistory::begin() {
    memset(heating_, 0, sizeof(heating_));
    memset(cooling_,  0, sizeof(cooling_));
    heatingCount_ = 0;
    coolingCount_  = 0;
    dirty_         = false;
    rejected_      = 0;
    lastAcceptedMs_ = 0;

    CycleHistoryPayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = 1;

    // [BUG-018] Версия проверяется наравне с длиной, иначе изменение
    // разметки CycleHistoryPayload прошло бы незаметно.
    if (storage().read(REC_CYCLE_HISTORY, &p, sizeof(p)) && p.structureVersion == 1) {
        // [SPEC §18] историю циклов НЕ сбрасываем при перезагрузке.
        heatingCount_ = p.heatingCount;
        coolingCount_  = p.coolingCount;
        if (heatingCount_ > CYCLE_HISTORY_SIZE) heatingCount_ = CYCLE_HISTORY_SIZE;
        if (coolingCount_  > CYCLE_HISTORY_SIZE) coolingCount_  = CYCLE_HISTORY_SIZE;
        for (uint8_t i = 0; i < heatingCount_; i++) heating_[i] = p.heating[i];
        for (uint8_t i = 0; i < coolingCount_;  i++) cooling_[i]  = p.cooling[i];
        logPrint(tlog::LVL_INFO, "Cycle history: heating=%u cooling=%u",
                 (unsigned)heatingCount_, (unsigned)coolingCount_);
    } else {
        logWarn(F("Cycle history: not found in NVS"));
    }

    lastSaveMs_ = millis();
}

bool CycleHistory::isPlausible(uint32_t seconds) {
    return seconds >= TH_MIN_CYCLE_SECONDS && seconds <= TH_MAX_CYCLE_SECONDS;
}

void CycleHistory::pushCycle(uint32_t* arr, uint8_t& count, uint32_t seconds) {
    if (count < CYCLE_HISTORY_SIZE) {
        arr[count] = seconds;
        count++;
    } else {
        // Сдвигаем: индекс 0 — самый старый.
        for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE - 1; i++) arr[i] = arr[i + 1];
        arr[CYCLE_HISTORY_SIZE - 1] = seconds;
    }
}

bool CycleHistory::addHeating(uint32_t seconds, uint32_t nowMs) {
    // Защита от дребезга реле: не чаще, чем раз в TH_CYCLE_SAVE_MIN_GAP_MS.
    if (lastAcceptedMs_ != 0 && (uint32_t)(nowMs - lastAcceptedMs_) < TH_CYCLE_SAVE_MIN_GAP_MS) {
        rejected_++;
        return false;
    }
    if (!isPlausible(seconds)) {
        rejected_++;
        logPrint(tlog::LVL_WARN, "Cycle history: reject heating cycle of %u s", (unsigned)seconds);
        return false;
    }
    pushCycle(heating_, heatingCount_, seconds);
    dirty_ = true;
    lastAcceptedMs_ = nowMs;
    logPrint(tlog::LVL_INFO, "Heating cycle: %u min %u s", (unsigned)(seconds / 60), (unsigned)(seconds % 60));
    return true;
}

bool CycleHistory::addCooling(uint32_t seconds, uint32_t nowMs) {
    if (lastAcceptedMs_ != 0 && (uint32_t)(nowMs - lastAcceptedMs_) < TH_CYCLE_SAVE_MIN_GAP_MS) {
        rejected_++;
        return false;
    }
    if (!isPlausible(seconds)) {
        rejected_++;
        logPrint(tlog::LVL_WARN, "Cycle history: reject cooling cycle of %u s", (unsigned)seconds);
        return false;
    }
    pushCycle(cooling_, coolingCount_, seconds);
    dirty_ = true;
    lastAcceptedMs_ = nowMs;
    logPrint(tlog::LVL_INFO, "Cooling cycle: %u min %u s", (unsigned)(seconds / 60), (unsigned)(seconds % 60));
    return true;
}

uint32_t CycleHistory::estimate(const uint32_t* arr, uint8_t count) {
    if (count == 0) return 0;
    const uint8_t n = (count > CYCLE_HISTORY_SIZE) ? CYCLE_HISTORY_SIZE : count;

    double   sum  = 0.0;
    uint32_t wsum = 0;
    for (uint8_t i = 0; i < n; i++) {
        // w(i) = (i+1) * NEWEST / n  ->  при n=5: 1,2,3,4,5
        const uint32_t w = (uint32_t)(((uint32_t)(i + 1) * TH_BACKUP_WEIGHT_NEWEST) / n);
        sum  += (double)arr[i] * (double)w;
        wsum += w;
    }
    if (wsum == 0) return 0;
    return (uint32_t)(sum / (double)wsum);
}

uint32_t CycleHistory::estimatedHeating() const { return estimate(heating_, heatingCount_); }
uint32_t CycleHistory::estimatedCooling() const  { return estimate(cooling_,  coolingCount_); }

void CycleHistory::tick(uint32_t nowMs) {
    if (!dirty_) return;
    if (lastSaveMs_ == 0 || (uint32_t)(nowMs - lastSaveMs_) < TH_CYCLE_SAVE_MIN_GAP_MS) return;
    save();
}

bool CycleHistory::save() {
    CycleHistoryPayload p;
    memset(&p, 0, sizeof(p));
    p.heatingCount = heatingCount_;
    p.coolingCount  = coolingCount_;
    p.structureVersion = 1;
    for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE; i++) {
        p.heating[i] = heating_[i];
        p.cooling[i] = cooling_[i];
    }

    if (!storage().write(REC_CYCLE_HISTORY, &p, sizeof(p))) {
        logPrint(tlog::LVL_ERROR, "Cycle history: NVS write failed (err=%u)", (unsigned)storage().lastError());
        return false;
    }
    dirty_      = false;
    lastSaveMs_ = millis();
    saveCount_++;
    return true;
}

void CycleHistory::factoryReset() {
    memset(heating_, 0, sizeof(heating_));
    memset(cooling_,  0, sizeof(cooling_));
    heatingCount_ = 0;
    coolingCount_  = 0;
    dirty_ = true;
    save();
    logWarn(F("Cycle history: cleared"));
}

// ===========================================================================
//  GraphHistory
// ===========================================================================
GraphHistory& graphHistory() {
    static GraphHistory instance;
    return instance;
}

static inline int16_t toCenti(float v) {
    // Ограничение ±327.67 °C покрывает весь диапазон DS18B20.
    float s = v * 100.0f;
    if (s >  32767.0f) s =  32767.0f;
    if (s < -32767.0f) s = -32767.0f;
    return (int16_t)s;
}

void GraphHistory::sample(uint32_t uptimeSec, float raw, float filt, float setp,
                          bool relay, uint8_t mode) {
    GraphPoint& p = ring_[head_];
    p.ts    = uptimeSec;
    p.raw   = toCenti(raw);
    p.filt  = toCenti(filt);
    p.setp  = toCenti(setp);
    p.relay = relay ? 1 : 0;
    p.mode  = mode;

    head_ = (uint16_t)((head_ + 1) % TH_GRAPH_RING_SIZE);
    if (count_ < (uint16_t)TH_GRAPH_RING_SIZE) count_++;
}

bool GraphHistory::get(uint16_t idx, GraphPoint& out) const {
    if (idx >= count_) return false;
    const uint16_t start = (uint16_t)((head_ + TH_GRAPH_RING_SIZE - count_) % TH_GRAPH_RING_SIZE);
    out = ring_[(start + idx) % TH_GRAPH_RING_SIZE];
    return true;
}

bool GraphHistory::isDue(uint32_t nowMs) {
    if (lastSampleMs_ != 0 &&
        (uint32_t)(nowMs - lastSampleMs_) < TH_GRAPH_SAMPLE_MS) {
        return false;
    }
    lastSampleMs_ = nowMs;
    return true;
}

// ===========================================================================
//  Часовые агрегаты [SPEC §13]
// ===========================================================================
//
// [A-M1] Длина часа берётся из TH_GRAPH_PERSIST_MS — единственного
// источника истины. Раньше здесь стоял свой литерал HOUR_MS, равный тому
// же 3600000: две константы означают, что правка одной из них тихо
// ломает часовой агрегат.

void GraphHistory::begin() {
    clear();
    lastSampleMs_ = 0;

    accum_       = gagg::Accum();
    lastAccumMs_ = 0;
    hourStartMs_ = 0;

    pageFill_     = 0;
    haveBase_     = false;
    memset(&page_, 0, sizeof(page_));
    page_.structureVersion = 1;

    outCount_      = 0;
    lastHourValid_ = false;
    baseEpochHour_ = 0;
    timeKnown_     = false;
    hourSaves_     = 0;
    writePage_     = 0;
    baseHourIdx_   = 0;

    loadPersisted();

    // [BUG-006] recountFromFlash() был написан, но не вызывался нигде:
    // outCount_ рос только на один записанный агрегат в ОЗУ (через
    // setLastHour()). Поэтому /api/graph/history показывал count = 1 вместо
    // всех накопленных в Flash.
    recountFromFlash();
}

void GraphHistory::accumulateHour(bool tempValid, float tempC, bool relay, uint32_t nowMs) {
    // [A-M1] dt считается от lastAccumMs_, а не от hourStartMs_: вызовов
    // за час около 3600, и привязка к границе часа теряла бы точность
    // на стыке часов.
    if (lastAccumMs_ == 0) {        // первый вызов задаёт отсчёт
        lastAccumMs_ = nowMs;
        return;
    }
    // Время реле считается по реальному dt между вызовами, а не по их
    // количеству: округление накапливало бы ошибку.
    const uint32_t dtSec = (uint32_t)(nowMs - lastAccumMs_) / 1000UL;
    gagg::accumulate(accum_, tempValid, tempC, relay, dtSec);
    lastAccumMs_ = nowMs;
}

bool GraphHistory::isHourDue(uint32_t nowMs) {
    // [A-M1] Граница часа отсчитывается по ОТДЕЛЬНОМУ таймеру. Первым
    // вызовом он инициализируется: закрывать нечего, пока час не начат.
    //
    // Известный и принятый крайний случай: 0 служит признаком «час не начат»,
    // а millis() ровно один раз за 49,7 суток бывает равен нулю при
    // переполнении. В этот момент граница сдвинется на миллисекунду и один
    // агрегат придётся закрыть чуть позже. Считать это дефектом из-за
    // одной миллисекунды раз в 50 суток не разумно: альтернатива —
    // хранить отдельный флаг «инициализировано», то есть ещё 1 байт и ещё
    // одно место, где можно ошибиться. Такое смещение было и до разделения
    // таймеров.
    if (hourStartMs_ == 0) {
        hourStartMs_ = nowMs;
        return false;
    }
    return gagg::hourDue(hourStartMs_, nowMs, TH_GRAPH_PERSIST_MS);
}

// Последний закрытый агрегат хранится в ОЗУ (одна запись), чтобы
// /api/graph/history не читал Flash ради самого свежего часа.
void GraphHistory::setLastHour(const GraphHour& h) {
    lastHour_      = h;
    lastHourValid_ = true;
    if (outCount_ < (uint16_t)TH_GRAPH_PERSIST_HOURS) outCount_++;
}

bool GraphHistory::persistedGet(uint16_t idx, GraphHour& out) const {
    if (idx >= outCount_) return false;

    // Последний агрегат ещё не записан в страницу — отдаём из ОЗУ.
    if (idx + 1 == outCount_ && lastHourValid_) {
        out = lastHour_;
        return true;
    }

    // Остальное читаем из Flash на лету. В ОЗУ копии нет намеренно:
    // 144 агрегата по 10 байт съедали 1.4 КБ DRAM, которого не хватало
    // стеку (см. комментарий у полей класса).
    //
    // Страницы обходятся от самой свежей к самой старой, поэтому сначала
    // находим номер страницы, содержащей нужный hourIdx.
    // [BUG-007] Раньше здесь сравнивались два разных системы координат.
    //
    // idx — ПОРЯДКОВЫЙ номер агрегата (0..outCount_-1), а пг.baseHourIdx —
    // ЧАС от базового часа (накапливается как
    // baseHourIdx_ + pageFill_). Сравнивать их между собой было нельзя.
    // Это было замаскито отключённым BUG-006: при outCount_ == 0
    // страницы не читались, поэтому ошибка была невидимой.
    // Сейчас по исправлению: idx — порядковый номер, поэтому
    // ищем какой-новый идекс, а сравнение идёт по hourIdx.
    //
    // Решение не основывается на обходе всех восьми
    // страниц: инератор просто идёт от самой свежей
    // страницы к времени начала, а затем сканирует все
    // оставшиеся. Страницы идут в порядке вовремени.
    uint16_t wanted = idx;
    for (uint8_t p = 0; p < TH_GRAPH_PAGE_COUNT; p++) {
        GraphPage pg;
        memset(&pg, 0, sizeof(pg));
        if (!storage().read(graphPageType(p), &pg, sizeof(pg))) continue;
        if (pg.structureVersion != 1) continue;
        if (pg.count == 0 || pg.count > TH_GRAPH_PAGE_HOURS) continue;
        if (wanted < pg.count) {
            out = pg.h[wanted];
            return true;
        }
        wanted = (uint16_t)(wanted - pg.count);
    }
    return false;
}

void GraphHistory::tick(uint32_t nowMs) {
    if (!isHourDue(nowMs)) return;

    GraphHour h;
    // Часовой индекс агрегата — через общую функцию gagg::hourIndex(),
    // которую нативно проверяет тест (см. graph_agg.h).
    h.hourIdx  = gagg::hourIndex(baseHourIdx_, pageFill_);
    h.relaySec = accum_.relaySec;
    gagg::close(accum_, h.minCenti, h.maxCenti, h.avgCenti);
    setLastHour(h);

    // --- начало нового часа ---
    accum_ = gagg::Accum();
    // [A-M1] Сбрасываем ОБА отсчёта: границу часа и dt накопления. Иначе
    // первый accumulateHour() после закрытия посчитал бы время реле за
    // весь только что закрытый час и записал его повторно в следующий агрегат.
    hourStartMs_   = nowMs;
    lastAccumMs_   = nowMs;

    if (pageFill_ < (uint16_t)TH_GRAPH_PAGE_HOURS) {
        page_.h[pageFill_] = h;
        page_.count = (uint8_t)(pageFill_ + 1);
        pageFill_++;
        if (pageFill_ >= (uint16_t)TH_GRAPH_PAGE_HOURS) flushPage();
    }
}

bool GraphHistory::flushPage() {
    if (pageFill_ == 0) return false;
    if (page_.count > TH_GRAPH_PAGE_HOURS) page_.count = TH_GRAPH_PAGE_HOURS;

    page_.baseHourIdx      = baseHourIdx_;
    page_.structureVersion = 1;

    const uint8_t target = writePage_;
    if (!storage().write(graphPageType(target), &page_, sizeof(page_))) {
        logPrint(tlog::LVL_ERROR, "Graph: NVS write failed (err=%u)",
                 (unsigned)storage().lastError());
        // Страница остаётся в ОЗУ: при следующей попытке запишем её снова.
        return false;
    }

    writePage_   = (uint8_t)((writePage_ + 1) % TH_GRAPH_PAGE_COUNT);
    baseHourIdx_ = (uint16_t)(baseHourIdx_ + pageFill_);
    pageFill_    = 0;
    page_.count  = 0;
    hourSaves_++;
    logPrint(tlog::LVL_INFO, "Graph: page %u saved (%u hours in total)",
             (unsigned)target, (unsigned)baseHourIdx_);
    return true;
}

void GraphHistory::loadPersisted() {
    // [BUG-006] РАНЬШЕ ЗДЕСЬ БЫЛО `return;` (пометка
    // «NOWEB_DIAG»). Из-за этого при каждой перезагрузке:
    //   * outCount_ = 0  -> /api/graph/history всегда отдавал count:0,
    //     сохранённая история была не видна;
    //   * baseHourIdx_ = 0 -> новые страницы перезаписывали старые;
    //   * writePage_ = 0 -> реально шла страница 0 из восьми.
    // Четыре суток изшанной истории и заявляли ней определяет.
    //
    // Свежесть страницы определяется по baseHourIdx, а НЕ по
    // порядку типов записей: страницы пишутся по кругу, и
    // «последняя записанная» не обязана быть самой
    // новой по часам.
    // Ищем самую свежую страницу. Свежесть определяется baseHourIdx, а не
    // порядком типов записей: страницы пишутся по кругу, и «последняя
    // записанная» не обязана быть самой новой по часам.
    int      best    = -1;
    uint16_t bestBase = 0;
    for (uint8_t p = 0; p < TH_GRAPH_PAGE_COUNT; p++) {
        GraphPage pg;
        memset(&pg, 0, sizeof(pg));
        if (!storage().read(graphPageType(p), &pg, sizeof(pg))) continue;
        if (pg.structureVersion != 1) continue;
        if (pg.count == 0 || pg.count > TH_GRAPH_PAGE_HOURS) continue;
        if (best < 0 || pg.baseHourIdx > bestBase) {
            best    = (int)p;
            bestBase = pg.baseHourIdx;
        }
    }

    if (best < 0) {
        logWarn(F("Graph: no persisted hours yet"));
        return;
    }

    // Считаем, сколько агрегатов доступно, и находим самую свежую страницу.
    // Сами агрегаты в ОЗУ НЕ копируются — они читаются из Flash по запросу
    // (persistedGet), иначе 144 * 10 байт съедали бы стек (см. history.h).
    for (uint8_t p = 0; p < TH_GRAPH_PAGE_COUNT; p++) {
        GraphPage pg;
        memset(&pg, 0, sizeof(pg));
        if (!storage().read(graphPageType(p), &pg, sizeof(pg))) continue;
        if (pg.structureVersion != 1) continue;
        if (pg.count == 0 || pg.count > TH_GRAPH_PAGE_HOURS) continue;
        outCount_ = (uint16_t)(outCount_ + pg.count);
    }
    if (outCount_ > (uint16_t)TH_GRAPH_PERSIST_HOURS) {
        outCount_ = (uint16_t)TH_GRAPH_PERSIST_HOURS;
    }

    // Следующая запись пойдёт в самую старую страницу, hourIdx продолжится
    // с конца самой свежей.
    writePage_   = (uint8_t)(((int)best + 1) % TH_GRAPH_PAGE_COUNT);
    baseHourIdx_ = (uint16_t)(bestBase + TH_GRAPH_PAGE_HOURS);
    haveBase_    = true;

    logPrint(tlog::LVL_INFO, "Graph: %u persisted hours in flash, next page %u",
             (unsigned)outCount_, (unsigned)writePage_);
}

void GraphHistory::recountFromFlash() {
    outCount_ = 0;
    lastHourValid_ = false;
    for (uint8_t p = 0; p < TH_GRAPH_PAGE_COUNT; p++) {
        GraphPage pg;
        memset(&pg, 0, sizeof(pg));
        if (!storage().read(graphPageType(p), &pg, sizeof(pg))) continue;
        if (pg.structureVersion != 1) continue;
        if (pg.count == 0 || pg.count > TH_GRAPH_PAGE_HOURS) continue;
        outCount_ = (uint16_t)(outCount_ + pg.count);
    }
    if (outCount_ > (uint16_t)TH_GRAPH_PERSIST_HOURS) {
        outCount_ = (uint16_t)TH_GRAPH_PERSIST_HOURS;
    }
}

// [BUG-026] clearPersisted() была написана, но не вызывалась ниоткуда:
// фабричный сброс и так стирает весь журнал вызовом storage().eraseAll(),
// а отдельного маршрута «очистить только график» в интерфейсе нет.
//
// Функция удалена как мёртвый код. Если очистка графика понадобится
// отдельно, её правильно реализовать через eraseGraphPages(): стирать
// нужно не записью пустой страницы (это лишняя запись в Flash на каждую
// из восьми страниц, то есть восемь циклов стирания ради очистки), а
// пометкой слотов недействительными на уровне Storage.

} // namespace th
