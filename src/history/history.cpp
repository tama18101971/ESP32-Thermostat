/**
 * history.cpp — история циклов и буфер графика.
 */
#include "history.h"
#include "graph_agg.h"
#include "cycle_estimate.h"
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
    memset(heatingEnd_, 0, sizeof(heatingEnd_));
    memset(coolingEnd_,  0, sizeof(coolingEnd_));
    memset(heatingStart_, 0, sizeof(heatingStart_));
    memset(coolingStart_,  0, sizeof(coolingStart_));
    heatingCount_ = 0;
    coolingCount_  = 0;
    dirty_         = false;
    rejected_      = 0;
    lastAcceptedMs_ = 0;

    CycleHistoryPayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = CYCLE_HISTORY_VERSION;

    // [BUG-018] Версия проверяется наравне с длиной, иначе изменение
    // разметки CycleHistoryPayload прошло бы незаметно.
    //
    // [D-07] Версия записи поднята до 3 (добавлены моменты НАЧАЛА циклов).
    // Запись версии 2 короче, поэтому Storage::read() отбросила бы её по
    // длине и история началась бы с нуля — а этого не хочется: длительности
    // и моменты окончания в ней ценны, и SENSOR_BACKUP на них завязан.
    // Поэтому версия 2 читается ОТДЕЛЬНОЙ структурой и переносится построчно,
    // а отсутствующие начала остаются нулями, то есть «начало неизвестно» и
    // подставляется расчётное значение. Запись версии 1 (48 байт) по-прежнему
    // отбрасывается целиком: её отличают только этими же правилами.
    //
    // [SPEC §18] историю циклов НЕ сбрасываем при перезагрузке.
    if (storage().read(REC_CYCLE_HISTORY, &p, sizeof(p)) &&
        p.structureVersion == CYCLE_HISTORY_VERSION) {
        heatingCount_ = p.heatingCount;
        coolingCount_  = p.coolingCount;
        if (heatingCount_ > CYCLE_HISTORY_SIZE) heatingCount_ = CYCLE_HISTORY_SIZE;
        if (coolingCount_  > CYCLE_HISTORY_SIZE) coolingCount_ = CYCLE_HISTORY_SIZE;
        for (uint8_t i = 0; i < heatingCount_; i++) {
            heating_[i]      = p.heating[i];
            heatingEnd_[i]   = p.heatingEnd[i];
            heatingStart_[i] = p.heatingStart[i];
        }
        for (uint8_t i = 0; i < coolingCount_; i++) {
            cooling_[i]      = p.cooling[i];
            coolingEnd_[i]   = p.coolingEnd[i];
            coolingStart_[i] = p.coolingStart[i];
        }
        // [D-07] Ремонт устаревших записей: до исправления 10.10.2026 метка
        // начала ставилась только при включении реле, поэтому цикл ОХЛАЖДЕНИЯ
        // (он пишется при следующем включении) уходил в историю с началом,
        // равным концу. Настоящий цикл не короче TH_MIN_CYCLE_SECONDS (60 с),
        // значит у достоверной записи всегда start < end, и равенство —
        // почерк именно того дефекта. Обнуляем начало («начало неизвестно»),
        // и для него работает расчётный путь endEpoch минус длительность.
        // Санитайзер идемпотентен: у новой записи начало и конец снимаются с
        // РАЗНЫХ переходов реле, так что start == end невозможно.
        // Принятая граница: коррекция часов назад ровно на длительность цикла
        // неотличима от дефекта — такая устаревшая запись тоже получит
        // расчётное начало.
        uint8_t repaired = 0;
        for (uint8_t i = 0; i < heatingCount_; i++) {
            if (heatingStart_[i] != 0u && heatingStart_[i] == heatingEnd_[i]) {
                heatingStart_[i] = 0u;
                repaired++;
            }
        }
        for (uint8_t i = 0; i < coolingCount_; i++) {
            if (coolingStart_[i] != 0u && coolingStart_[i] == coolingEnd_[i]) {
                coolingStart_[i] = 0u;
                repaired++;
            }
        }
        if (repaired != 0u) {
            // Переписываем сразу, иначе ремонт повторялся бы на каждой
            // загрузке. Запись одна: циклы живут в памяти, формат у них общий.
            dirty_ = true;
            save();
            LOG_I("CYCLE", "repaired %u cycle starts recorded as start == end",
                  (unsigned)repaired);
        }
        LOG_I("CYCLE", "heating=%u cooling=%u",
              (unsigned)heatingCount_, (unsigned)coolingCount_);
    } else {
        // [D-07] Запись прежней версии (88 байт, начало вычислялось как
        // endEpoch минус длительность). Миграция построчная: длительности и
        // окончания переносятся, начала остаются нулями, то есть для них
        // продолжает работать расчётный путь.
        CycleHistoryPayloadV2 old;
        memset(&old, 0, sizeof(old));
        if (storage().read(REC_CYCLE_HISTORY, &old, sizeof(old)) &&
            old.structureVersion == 2u) {
            heatingCount_ = old.heatingCount > CYCLE_HISTORY_SIZE
                                ? CYCLE_HISTORY_SIZE : old.heatingCount;
            coolingCount_ = old.coolingCount  > CYCLE_HISTORY_SIZE
                                ? CYCLE_HISTORY_SIZE : old.coolingCount;
            for (uint8_t i = 0; i < heatingCount_; i++) {
                heating_[i]    = old.heating[i];
                heatingEnd_[i] = old.heatingEnd[i];
            }
            for (uint8_t i = 0; i < coolingCount_; i++) {
                cooling_[i]    = old.cooling[i];
                coolingEnd_[i] = old.coolingEnd[i];
            }
            // Начал в старой записи нет, поэтому переписываем её сразу: иначе
            // миграция повторялась бы при каждой загрузке. Запись одна, а не
            // пять: циклы живут в памяти, формат у них общий.
            dirty_ = true;
            save();
            LOG_I("CYCLE",
              "migrated v2 record, heating=%u cooling=%u"
              " (starts computed until rewritten)",
              (unsigned)heatingCount_, (unsigned)coolingCount_);
        } else if (storage().exists(REC_CYCLE_HISTORY)) {
            LOG_W("CYCLE", "old record format, history restarted");
        } else {
            LOG_W("CYCLE", "not found in NVS");
        }
    }

    lastSaveMs_ = millis();
}

bool CycleHistory::isPlausible(uint32_t seconds) {
    return seconds >= TH_MIN_CYCLE_SECONDS && seconds <= TH_MAX_CYCLE_SECONDS;
}

// [v3] Добавить цикл в три массива: длительность, начало и конец.
//
// [D-07] Массивов стало три, и сдвиг обязан быть один: индекс i должен
// означать один и тот же цикл во всех трёх, иначе в интерфейсе у duration
// разъедутся с датой начала и датой конца. Сдвигать по очереди нельзя —
// промежуточное состояние с рассогласованием попало бы в ту же функцию
// оценки фазы, если бы она была вызвана между шагами.
void CycleHistory::pushCycle(uint32_t* arr, uint32_t* starts, uint32_t* stamps,
                             uint8_t& count, uint32_t seconds,
                             uint32_t startStamp, uint32_t stamp) {
    if (count < CYCLE_HISTORY_SIZE) {
        arr[count]     = seconds;
        starts[count]  = startStamp;
        stamps[count]  = stamp;
        count++;
    } else {
        // Сдвигаем: индекс 0 — самый старый.
        for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE - 1; i++) {
            arr[i]     = arr[i + 1];
            starts[i]  = starts[i + 1];
            stamps[i]  = stamps[i + 1];
        }
        arr[CYCLE_HISTORY_SIZE - 1]     = seconds;
        starts[CYCLE_HISTORY_SIZE - 1] = startStamp;
        stamps[CYCLE_HISTORY_SIZE - 1] = stamp;
    }
}

bool CycleHistory::addHeating(uint32_t seconds, uint32_t nowMs, uint32_t endEpochUtc,
                              uint32_t startEpochUtc) {
    // Защита от дребезга реле: не чаще, чем раз в TH_CYCLE_SAVE_MIN_GAP_MS.
    if (lastAcceptedMs_ != 0 && (uint32_t)(nowMs - lastAcceptedMs_) < TH_CYCLE_SAVE_MIN_GAP_MS) {
        rejected_++;
        return false;
    }
    if (!isPlausible(seconds)) {
        rejected_++;
        LOG_W("CYCLE", "reject heating cycle of %u s", (unsigned)seconds);
        return false;
    }
    // Длительность и её метка времени двигаются ВМЕСТЕ, одной операцией.
    // Две отдельные вставки сдвинули бы массивы неодинаково (и счётчик пришлось
    // бы двигать дважды), то есть рано или поздно расписались бы индексы.
    pushCycle(heating_, heatingStart_, heatingEnd_, heatingCount_, seconds,
              startEpochUtc, endEpochUtc);
    dirty_ = true;
    lastAcceptedMs_ = nowMs;
    // [AUD-07] Цикл честно записан, но автоматика всё равно не сможет его
    // повторить: потолок [BUG-008] короче. Молча обрезанная оценка
    // выглядит как «резервный режим сломался», поэтому предупреждение идёт
    // сразу — на стенде это видно по журналу, а не по факту «не греет».
    if (seconds > TH_BACKUP_MAX_HEAT_SECONDS) {
        LOG_W("CYCLE",
              "heating cycle %u s exceeds backup cap %u s: stored, but the "
              "backup automaton will never hold the relay on this long",
              (unsigned)seconds, (unsigned)TH_BACKUP_MAX_HEAT_SECONDS);
    }
    LOG_I("CYCLE", "heating: %u min %u s", (unsigned)(seconds / 60), (unsigned)(seconds % 60));
    return true;
}

bool CycleHistory::addCooling(uint32_t seconds, uint32_t nowMs, uint32_t endEpochUtc,
                              uint32_t startEpochUtc) {
    if (lastAcceptedMs_ != 0 && (uint32_t)(nowMs - lastAcceptedMs_) < TH_CYCLE_SAVE_MIN_GAP_MS) {
        rejected_++;
        return false;
    }
    if (!isPlausible(seconds)) {
        rejected_++;
        LOG_W("CYCLE", "reject cooling cycle of %u s", (unsigned)seconds);
        return false;
    }
    pushCycle(cooling_, coolingStart_, coolingEnd_, coolingCount_, seconds,
              startEpochUtc, endEpochUtc);
    dirty_ = true;
    lastAcceptedMs_ = nowMs;
    // [AUD-07] См. addHeating(): цикл длиннее потолка автоматики сохранён,
    // но оценка будет обрезана — предупреждаем сразу.
    if (seconds > TH_BACKUP_MAX_COOL_SECONDS) {
        LOG_W("CYCLE",
              "cooling cycle %u s exceeds backup cap %u s: stored, but the "
              "backup automaton will never hold the relay off this long",
              (unsigned)seconds, (unsigned)TH_BACKUP_MAX_COOL_SECONDS);
    }
    LOG_I("CYCLE", "cooling: %u min %u s", (unsigned)(seconds / 60), (unsigned)(seconds % 60));
    return true;
}

// Взвешенная оценка длительности фазы.
//
// Арифметика вынесена в cycle_estimate.h, чтобы нативный тест проверял тот
// же код, что работает в прошивке. Там же разбор [AUD-07]: без фильтра по
// медиане один цикл длиной в сутки раздувал оценку в 25 часов, и
// автоматика два часа подряд держала реле включённым вслепую. Здесь
// остаётся чистый вызов: сам отбрасываемый цикл пользователю по-прежнему
// виден в истории и в интерфейсе.
//
// Журнала здесь намеренно НЕТ. Первая версия писала «N s ignored as outlier»
// на каждом вызове, а estimate() дёргается из снимка состояния, то есть
// десятки раз в секунду: журнал забивался четырьмя строками вместо
// полезных сообщений, и разбор на стенде стал невозможен. Решение
// принимается из одних и тех же данных, значит повторять его вывод бессмысленно;
// предупреждение о выбросе идёт один раз в addHeating()/addCooling(), где
// цикл реально появляется.
uint32_t CycleHistory::estimate(const uint32_t* arr, uint8_t count) {
    return cyc::cycleEstimate(arr, count);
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
    p.structureVersion = CYCLE_HISTORY_VERSION;
    for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE; i++) {
        p.heating[i]      = heating_[i];
        p.cooling[i]      = cooling_[i];
        p.heatingEnd[i]   = heatingEnd_[i];
        p.coolingEnd[i]   = coolingEnd_[i];
        p.heatingStart[i] = heatingStart_[i];
        p.coolingStart[i] = coolingStart_[i];
    }

    if (!storage().write(REC_CYCLE_HISTORY, &p, sizeof(p))) {
        LOG_E("CYCLE", "NVS write failed (err=%u)", (unsigned)storage().lastError());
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
    memset(heatingEnd_, 0, sizeof(heatingEnd_));
    memset(coolingEnd_,  0, sizeof(coolingEnd_));
    memset(heatingStart_, 0, sizeof(heatingStart_));
    memset(coolingStart_,  0, sizeof(coolingStart_));
    heatingCount_ = 0;
    coolingCount_  = 0;
    dirty_ = true;
    save();
    LOG_W("CYCLE", "cleared");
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
    // Время хранится НОМЕРОМ пятиминутного слота (uint16), а не секундами —
    // см. GraphPoint в history.h. uptimeSec приходит от НАКОПИТЕЛЬНОГО
    // счётчика термостата (thermostat.cpp, [A-L11]), который переживает
    // переполнение millis(): иначе предел кольца остался бы 49.7 суток
    // независимо от типа поля.
    const uint16_t slot = (uint16_t)(uptimeSec / TH_GRAPH_SLOT_SEC);

    if (count_ > 0) {
        const uint16_t prev =
            ring_[(uint16_t)((head_ + TH_GRAPH_RING_SIZE - 1) % TH_GRAPH_RING_SIZE)].ts;
        if (slot < prev) {
            // Переполнение uint16-слота (65535 * 300 с = ~227 суток). Кольцо
            // сбрасывается: все его точки обязаны принадлежать ОДНОЙ эпохе,
            // иначе uptimeSec() посчитал бы старой части не ту базу. База при
            // этом сдвигается на 65536, поэтому отдаваемое время остаётся
            // непрерывным, а не «переезжает» на 227 суток назад.
            slotBase_ += 65536UL;
            head_  = 0;
            count_ = 0;
        } else if (slot == prev) {
            // uptimeSeconds_ отстал от millis-таймера сэмплирования (тик
            // ловит пропуски при подвисаниях петли), и этот слот уже занят.
            // Пропуск точки держит слоты СТРОГО растущими. «Дотянуть» до
            // prev + 1 нельзя: тогда ts ушёл бы в будущее относительно
            // uptimeSeconds_, и клиент нарисовал бы точку в будущем.
            return;
        }
    }

    GraphPoint& p = ring_[head_];
    p.ts    = slot;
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
    flashCount_    = 0;
    lastHourValid_ = false;
    baseEpochHour_ = 0;
    timeKnown_     = false;
    hourSaves_     = 0;
    writePage_     = 0;
    baseHourIdx_   = 0;

    loadPersisted();
    LOG_I("GRAPH", "%u persisted hours (%u in flash, %u pending)",
          (unsigned)outCount_, (unsigned)flashCount_, (unsigned)pageFill_);
}

// [v2] Привязка hourIdx к календарю. [D-04] — с учётом фазы границы.
void GraphHistory::anchorToClock(int64_t epochUtc, int32_t offsetMin, uint32_t nowMs) {
    const int64_t localSec = epochUtc + (int64_t)offsetMin * 60LL;

    // Совмещение границы агрегата с границей часа календаря — только пока
    // граница ещё не задана. Позже сдвигать её нельзя: накопленные минуты
    // переехали бы в соседний агрегат.
    //
    // [D-04] Раньше граница выравнивалась по «прошло времени с начала часа»,
    // а база считалась как «текущий час минус номер». Эти два числа
    // согласуются только если выравнивание состоялось. Когда время
    // появлялось позже первой секунды работы (нет RTC, SNTP ответил через
    // минуту или через час), границы оставались от момента питания, а база
    // считалась по календарю — и все подписи оси уезжали на эту самую фазу.
    // Теперь база отсчитывается от фактического начала накапливаемого
    // агрегата, поэтому неверной может быть только граница (и она верна по
    // построению), а соответствие hourIdx ↔ календарь верно всегда.
    if (hourStartMs_ == 0) {
        int64_t intoHour = localSec % 3600LL;
        if (intoHour < 0) intoHour += 3600LL;
        hourStartMs_ = nowMs - (uint32_t)(intoHour * 1000LL);
    }

    // Возраст накапливаемого агрегата: граница уже задана (иначе выровнена
    // только что), а nowMs — текущий момент.
    const uint32_t bucketAgeSec = (nowMs - hourStartMs_) / 1000UL;

    baseEpochHour_ = gagg::anchorBaseEpochHour(localSec, bucketAgeSec,
                                               baseHourIdx_, pageFill_);
    timeKnown_     = true;

    LOG_I("GRAPH",
          "anchored to calendar (baseEpochHour=%lu, hourIdx next=%u,"
          " bucket age %u s)",
          (unsigned long)baseEpochHour_,
          (unsigned)((uint32_t)baseHourIdx_ + (uint32_t)pageFill_),
          (unsigned)bucketAgeSec);
}

// [AUD-06] Полный обход страниц: метаданные в ОЗУ + порядок по времени.
//
// Восемь чтений по 184 байта при старте — плата за то, что дальше
// /api/graph/history больше не перечитывает Flash на каждый элемент.
void GraphHistory::scanPages() {
    pageOrderCount_ = 0;
    flashCount_     = 0;

    for (uint8_t p = 0; p < TH_GRAPH_PAGE_COUNT; p++) {
        pages_[p].baseHourIdx = 0;
        pages_[p].count       = 0;

        GraphPage pg;
        memset(&pg, 0, sizeof(pg));
        if (!storage().read(graphPageType(p), &pg, sizeof(pg))) continue;
        if (pg.structureVersion != 1) continue;   // не наша версия
        if (pg.count == 0 || pg.count > TH_GRAPH_PAGE_HOURS) continue;

        pages_[p].baseHourIdx = pg.baseHourIdx;
        pages_[p].count       = pg.count;
        orderPage(p);
        flashCount_ = (uint16_t)(flashCount_ + pg.count);
    }

    if (flashCount_ > (uint16_t)TH_GRAPH_PERSIST_HOURS) {
        flashCount_ = (uint16_t)TH_GRAPH_PERSIST_HOURS;
    }
    outCount_ = (uint16_t)(flashCount_ + pageFill_);
}

// [AUD-06] Вставка номера страницы в порядок по убыванию часа.
// Восемь элементов — дешевле любой сортировки с выделением памяти.
void GraphHistory::orderPage(uint8_t p) {
    uint8_t i = pageOrderCount_;
    pageOrder_[i] = p;
    while (i > 0 && pages_[pageOrder_[i - 1]].baseHourIdx < pages_[p].baseHourIdx) {
        pageOrder_[i] = pageOrder_[i - 1];
        i--;
    }
    pageOrder_[i] = p;
    pageOrderCount_++;
}

// [AUD-05] Дописать накопленную неполную страницу перед перезагрузкой.
//
// Пишет только когда есть что писать, поэтому безопасный вызов «на всякий
// случай» не стоит лишней записи в Flash. Страница при этом остаётся
// «полной» с точки зрения кода: pageFill_ обнуляется, и следующий агрегат
// начнёт новую страницу с честным hourIdx = base + count, а не base + 18 —
// иначе после каждой перезагрузки в истории зияла бы дыра в 18 часов.
bool GraphHistory::flushPending() {
    if (pageFill_ == 0) return false;
    const uint16_t written = pageFill_;
    if (!flushPage()) {
        LOG_E("GRAPH", "flush pending FAILED");
        return false;
    }
    LOG_I("GRAPH", "flushed %u pending hours to Flash before restart",
          (unsigned)written);
    return true;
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
//
// [AUD-06] outCount_ здесь НЕ растёт. Закрытый агрегат — это последний
// элемент накапливаемой страницы page_, и он и так входит в outCount_ через
// pageFill_. Раньше счётчик увеличивался в двух местах (здесь и по факту
// записи страницы), из-за чего он не сходился с реальным числом доступных
// агрегатов, и persistedGet() отдавал за прочитанную старьёй следующую
// страницу.
void GraphHistory::setLastHour(const GraphHour& h) {
    lastHour_      = h;
    lastHourValid_ = true;
}

bool GraphHistory::persistedGet(uint16_t idx, GraphHour& out) const {
    if (idx >= outCount_) return false;

    // ------------------------------------------------------------------------
    // [AUD-06] Сначала накапливаемая страница: она всегда самая свежая, и
    // лежит в ОЗУ, а не в Flash. Её агрегаты в файле ещё не записаны, и
    // раньше на её месте persistedGet() продолжал обход страниц Flash — то
    // есть отдавал за прочитанное то, чего в истории ещё нет.
    // ------------------------------------------------------------------------
    if (idx >= flashCount_) {
        const uint16_t inPage = (uint16_t)(idx - flashCount_);
        if (inPage >= pageFill_) return false;
        out = page_.h[inPage];
        return true;
    }

    // Остальное читаем из Flash на лету. В ОЗУ копии нет намеренно:
    // 144 агрегата по 10 байт съедали 1.4 КБ DRAM, которого не хватало
    // стеку (см. комментарий у полей класса).
    //
    // [AUD-06] Число чтений Flash на элемент: ОДНО, а не до восьми.
    //
    // Страницы лежат в Flash по типам записей REC_GRAPH_P0..P7, но
    // заполняются по кругу, поэтому «тип записи P3» ничего не говорит о
    // времени. Свежесть каждой страницы лежит в её собственном
    // baseHourIdx; pageOrder_ построен по нему (от свежей к старой) при
    // загрузке и после каждой записи.
    //
    // Счётчик wanted идёт по ПОРЯДКОВЫМ номерам агрегатов, а не по часам:
    // сравнивать idx с baseHourIdx нельзя (это была ошибка BUG-007, которую
    // маскировал отключённый BUG-006 — при outCount_ == 0 до сюда не
    // доходили вовсе).
    uint16_t wanted = idx;
    for (uint8_t k = 0; k < pageOrderCount_; k++) {
        // Обход от самой старой страницы к самой свежей: pageOrder_[0] —
        // самая свежая, а idx = 0 — самый старый агрегат.
        const uint8_t p    = pageOrder_[pageOrderCount_ - 1 - k];
        const uint8_t have = pages_[p].count;
        if (have == 0) continue;
        if (wanted >= have) {
            wanted = (uint16_t)(wanted - have);
            continue;
        }

        GraphPage pg;
        memset(&pg, 0, sizeof(pg));
        if (!storage().read(graphPageType(p), &pg, sizeof(pg))) return false;
        if (pg.structureVersion != 1) return false;
        if (wanted >= pg.count) return false;   // метаданные устарели
        out = pg.h[wanted];
        return true;
    }
    return false;
}

void GraphHistory::tick(uint32_t nowMs) {
    if (!isHourDue(nowMs)) return;

    // A previously full page can remain buffered after an I/O failure.
    if (pageFill_ >= TH_GRAPH_PAGE_HOURS) flushPage();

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
        // [AUD-06] Агрегат стал доступен для чтения — он в накопленной
        // странице, и servedGet/persistedGet отдадут его из ОЗУ.
        outCount_ = (uint16_t)(flashCount_ + pageFill_);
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
        LOG_E("GRAPH", "NVS write failed (err=%u)",
              (unsigned)storage().lastError());
        // [AUD-015] Метаданные кольца при отказе НЕ трогаем: страница остаётся
        // в ОЗУ, при следующей попытке запишем её снова. Раньше снятие вклада
        // старой страницы делалось ДО записи, поэтому при отказе кольцо уже
        // не совпадало с Flash, а pageFill_ оставался полным — и все
        // последующие часовые агрегаты молча терялись до успешной записи.
        return false;
    }

    // Запись удалась — теперь можно менять метаданные кольца.
    //
    // [AUD-06] Перезаписываемая страница может уже числиться в кольце —
    // так бывает, когда пишется поверх самой старой. Её прежний вклад
    // снимается, иначе страница была бы учтена дважды: и по старым
    // метаданным, и по новым.
    for (uint8_t k = 0; k < pageOrderCount_; k++) {
        if (pageOrder_[k] != target) continue;
        flashCount_ = (uint16_t)(flashCount_ - pages_[target].count);
        for (uint8_t j = k + 1; j < pageOrderCount_; j++) {
            pageOrder_[j - 1] = pageOrder_[j];
        }
        pageOrderCount_--;
        break;
    }

    // Метаданные только что записанной страницы обновляем сразу, иначе
    // persistedGet() продолжил бы считать по устаревшим pages_ и отдал бы
    // индекс, которого в Flash уже нет.
    pages_[target].baseHourIdx = baseHourIdx_;
    pages_[target].count       = page_.count;
    orderPage(target);
    flashCount_ = (uint16_t)(flashCount_ + page_.count);
    if (flashCount_ > (uint16_t)TH_GRAPH_PERSIST_HOURS) {
        flashCount_ = (uint16_t)TH_GRAPH_PERSIST_HOURS;
    }

    writePage_   = (uint8_t)((writePage_ + 1) % TH_GRAPH_PAGE_COUNT);
    baseHourIdx_ = (uint16_t)(baseHourIdx_ + pageFill_);
    pageFill_    = 0;
    page_.count  = 0;
    hourSaves_++;
    // Страница ушла в Flash, накопленной больше нет: доступно ровно
    // столько, сколько лежит в Flash.
    outCount_    = flashCount_;
    LOG_I("GRAPH", "page %u saved (%u hours available)",
          (unsigned)target, (unsigned)outCount_);
    return true;
}

void GraphHistory::loadPersisted() {
    // [BUG-006] РАНЬШЕ ЗДЕСЬ БЫЛО `return;` (пометка
    // «NOWEB_DIAG»). Из-за этого при каждой перезагрузке:
    //   * outCount_ = 0  -> /api/graph/history всегда отдавал count:0,
    //     сохранённая история была не видна;
    //   * baseHourIdx_ = 0 -> новые страницы перезаписывали старые;
    //   * writePage_ = 0 -> реально шла страница 0 из восьми.
    // Четыре суток из 6 были недостижимы.
    //
    // Свежесть страницы определяется по baseHourIdx, а НЕ по порядку типов
    // записей: страницы пишутся по кругу, и «последняя записанная» не
    // обязана быть самой новой по часам.
    //
    // [AUD-06] Один обход делает всё сразу: заполняет pages_, строит
    // pageOrder_ и считает outCount_. Раньше здесь было ДВА полных обхода
    // (этот плюс recountFromFlash() в begin()), итого 16 чтений по 184
    // байта на холодном ESP — при включённом реле и смонтированной LittleFS
    // это десятки миллисекунд, в течение которых термостат ещё не работал.
    scanPages();

    if (pageOrderCount_ == 0) {
        LOG_W("GRAPH", "no persisted hours yet");
        writePage_   = 0;
        baseHourIdx_ = 0;
        haveBase_    = false;
        return;
    }

    // [D-06] Переполнение hourIdx. Счётчик часов — uint16, то есть через
    // 65536 часов (7 лет 6 месяцев непрерывной работы) он возвращается к
    // нулю. Пока этого не случилось, порядок страниц по убыванию номера часа
    // совпадает с порядком по времени; после переполнения — перестаёт, и
    // интерфейс нарисовал бы шестисуточную историю в перепутанном порядке.
    //
    // Разбираться с этим «умно» нечем: восстановить hourIdx старых агрегатов
    // после переполнения невозможно (индекс 17 может быть и 17-м часом первой
    // страницы, и 65 553-м часом седьмой), а выдумывать продолжение нельзя —
    // это выдуманная история в графике.
    //
    // Поэтому единственное честное поведение при переполнении — начать
    // суточные агрегаты заново, сказав об этом вслух. Теряются максимум
    // шесть суток агрегатов (их всё равно не показывают), уставка, датчики,
    // настройки, расписание и история циклов не страдают: они лежат в других
    // записях.
    if (pageOrderCount_ >= 2) {
        const uint16_t newestBase = pages_[pageOrder_[0]].baseHourIdx;
        const uint16_t oldestBase = pages_[pageOrder_[pageOrderCount_ - 1]].baseHourIdx;
        if (newestBase < oldestBase) {
            LOG_W("GRAPH", "hourIdx wrapped, hourly aggregates restarted from scratch");
            forgetPersistedPages();
            writePage_   = 0;
            baseHourIdx_ = 0;
            haveBase_    = false;
            return;
        }
    }

    // Самая свежая страница — pageOrder_[0], самая старая —
    // pageOrder_[pageOrderCount_ - 1]. Следующая запись идёт в свободный
    // слот, пока кольцо не полное, и поверх самой старой — когда полное
    // (правило в gagg::nextWritePage, [BUG-066]); hourIdx продолжается с
    // конца самой свежей.
    //
    // [BUG-066] Раньше здесь стояло «(oldest + 1) % COUNT», и это затирало
    // НЕ самую старую страницу: в полном кольце — вторую по старшинству, в
    // неполном — возможно занятую. Самая старая страница не заменялась
    // никогда, после неё оставалась дыра, а свежие часы терялись без
    // перезагрузки — «график 6 сут» показывал всё меньше данных.
    const uint8_t newest = pageOrder_[0];
    writePage_   = gagg::nextWritePage(pageOrder_, pageOrderCount_,
                                       (uint8_t)TH_GRAPH_PAGE_COUNT);
    // [AUD-05] + pages_[newest].count, а НЕ + TH_GRAPH_PAGE_HOURS: страница
    // могла быть дописана неполной (flushPending() перед перезагрузкой), и
    // прибавка полной страницы вставляла бы в историю дыру в 18 часов.
    baseHourIdx_ = (uint16_t)(pages_[newest].baseHourIdx + pages_[newest].count);
    haveBase_    = true;

LOG_I("GRAPH", "%u persisted hours, newest base=%u, next page %u",
          (unsigned)flashCount_, (unsigned)pages_[newest].baseHourIdx,
          (unsigned)writePage_);
}

void GraphHistory::forgetPersistedPages() {
    for (uint8_t p = 0; p < TH_GRAPH_PAGE_COUNT; p++) {
        pages_[p].baseHourIdx = 0;
        pages_[p].count       = 0;
    }
    pageOrderCount_ = 0;
    flashCount_     = 0;
    outCount_       = 0;
    pageFill_       = 0;
    lastHourValid_  = false;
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
