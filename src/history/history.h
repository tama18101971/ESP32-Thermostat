/**
 * history.h — история циклов нагрева/остывания и буфер графика.
 *
 * ---------------------------------------------------------------------------
 *  ИСТОРИЯ ЦИКЛОВ
 * ---------------------------------------------------------------------------
 *  Каждый ЗАВЕРШЁННЫЙ цикл фиксируется один раз:
 *      RELAY ON  -> RELAY OFF  :  длительность нагрева  -> heating[]
 *      RELAY OFF -> RELAY ON  :  длительность остывания -> cooling[]
 *  Незавершённый цикл ( reboot в середине нагрева ) НЕ записывается
 *  [SPEC §4]. Его длительность хранится отдельно (RuntimePayload) и
 *  показывается в UI как "прерванный цикл", но в статистику не идёт.
 *
 *  Взвешенное среднее для резервного режима [SPEC §5]:
 *      вес(i) = (i + 1) * TH_BACKUP_WEIGHT_NEWEST / N
 *  При N = 5 получаются веса 1,2,3,4,5 (старый...новый).
 *  При N < 5 newest всегда получает вес 5, что соответствует
 *  "последние циклы важнее".
 *
 *  Защита от износа Flash [SPEC §17]:
 *      * запись только при завершении полного цикла;
 *      * не чаще одного раза в TH_CYCLE_SAVE_MIN_GAP_MS;
 *      * циклы короче TH_MIN_CYCLE_SECONDS и длиннее TH_MAX_CYCLE_SECONDS
 *        не сохраняются вовсе (защита от дребезга реле).
 *
 * ---------------------------------------------------------------------------
 *  ГРАФИК: 24 ЧАСА В ОЗУ + 7 СУТОК В FLASH
 * ---------------------------------------------------------------------------
 *  Два уровня по разным причинам:
 *
 *  1) Кольцо в ОЗУ: TH_GRAPH_RING_SIZE точек с шагом TH_GRAPH_SAMPLE_MS
 *     (=5 мин) => ровно 24 часа. Нужно для плавного графика с видимыми
 *     пиками нагрева. В Flash эти точки НЕ пишутся: 5-минутная запись
 *     дала бы ~290 записей в сутки ради данных, которые восстанавливаются
 *     из часовых агрегатов.
 *
 *  2) Часовые агрегаты в NVS: по TH_GRAPH_PERSIST_HOURS (=144, 6 суток)
 *     записей типа REC_GRAPH_HOUR, каждая по 16 байт. Даёт историю,
 *     переживающую перезагрузку, без ощутимого износа Flash [SPEC §13].
 *
 *  Защита от износа [SPEC §17]:
 *      * агрегат пишется не чаще раза в TH_GRAPH_PERSIST_MS (1 час);
 *      * в Flash уходит только ЗАВЕРШЁННЫЙ час, а не накапливаемые втихом;
 *      * если достоверных измерений не набралось (samples == 0),
 *        запись всё равно делается с samples = 0, чтобы в кольце не
 *        осталось HOLE и график не «рвался» назад во времени.
 */

#ifndef TH_HISTORY_H
#define TH_HISTORY_H

#include <Arduino.h>
#include "config.h"
#include "storage/storage.h"
#include "graph_agg.h"

namespace th {

// ---------------------------------------------------------------------------
//  История циклов
// ---------------------------------------------------------------------------
class CycleHistory {
public:
    void begin();

    /**
     * Добавить завершённый цикл. Возвращает false, если цикл отброшен
     * как недостоверный (слишком короткий/длинный) или чаще минимального
     * интервала. Отброшенный цикл тоже не попадает в статистику.
     *
     * [v3] endEpochUtc — момент ОКОНЧАНИЯ цикла в Unix-времени (UTC) либо
     * 0, если время неизвестно. Начало не передаётся: оно равно
     * endEpochUtc - seconds, и хранить его отдельно было бы пятнадцатью
     * лишними байтами на запись.
     *
     * Время — ДОПОЛНЕНИЕ. Ни одна функция оценки длительности фазы (а на них
     * держится SENSOR_BACKUP) не читает и не изменит этот параметр: цикл без
     * времени останется в истории ровно так же полноценным, как цикл с ним.
     */
/**
 * [D-07] Завершённый цикл: длительность из millis(), начало и конец по
 * календарю. Начало передаётся отдельно, а не вычисляется из длительности:
 * правка часов посреди цикла сдвинула бы вычисленное начало на величину этой
 * правки.
 */
bool addHeating(uint32_t seconds, uint32_t nowMs, uint32_t endEpochUtc,
                uint32_t startEpochUtc);
bool addCooling(uint32_t seconds, uint32_t nowMs, uint32_t endEpochUtc,
                uint32_t startEpochUtc);

    bool hasEnoughForBackup() const {
        return heatingCount_ >= TH_MIN_CYCLES_FOR_BACKUP
            && coolingCount_  >= TH_MIN_CYCLES_FOR_BACKUP;
    }

    /** Взвешенная оценка длительности фазы, сек (с ограничением выбросов, потолком
     *  и нижней границей по последнему завершённому нагреву). 0 = данных нет. */
    uint32_t estimatedHeating() const;
    uint32_t estimatedCooling() const;

    uint32_t lastHeating() const { return heatingCount_ ? heating_[heatingCount_ - 1] : 0; }
    uint32_t lastCooling() const { return coolingCount_  ? cooling_[coolingCount_ - 1]  : 0; }

    uint8_t heatingCount() const { return heatingCount_; }
    uint8_t coolingCount()  const { return coolingCount_;  }

    const uint32_t* heating() const { return heating_; }
    const uint32_t* cooling()  const { return cooling_;  }

/**
 * [v3] Момент окончания i-го цикла, epoch UTC. 0 = время на тот момент
 * было неизвестно (устройство работало без RTC и без сети).
 *
 * Отдельные массивы, а не поля в структуре цикла: массивы длительностей
 * heating_/cooling_ читает взвешенная оценка фазы, и менять их тип
 * означало бы тронуть код, на котором держится SENSOR_BACKUP. Время
 * добавлено рядом и ничего в них не меняет.
 */
const uint32_t* heatingEnd() const { return heatingEnd_; }
const uint32_t* coolingEnd()  const { return coolingEnd_;  }

/**
 * [D-07] Момент НАЧАЛА i-го цикла (фазы), epoch UTC.
 *
 * Хранится отдельно, а не вычисляется как «конец минус длительность»: между
 * началом и концом фазы часы могли быть поправлены (SNTP с расхождением в
 * минуты), и вычисление сдвинуло бы дату начала ровно на величину правки —
 * цикл длиной 20 минут выглядел бы как идущий с 19:56 до 20:14. Записывается
 * при переходе реле (включение — начало нагрева, выключение — начало
 * охлаждения), переживает пропадание питания вместе с RuntimePayload и лежит
 * в той же записи NVS, что длительности.
 *
 * Ноль означает «начало неизвестно»: так у записей прежней версии (миграция
 * построчная), у устаревших записей start == end (ремонт при загрузке,
 * history.cpp) и у циклов, начавшихся до первой синхронизации. Для них
 * действует расчётный путь, а интерфейс показывает прочерк там, где его нет.
 */
uint32_t heatingStart(uint8_t idx) const {
    if (idx >= CYCLE_HISTORY_SIZE) return 0u;
    if (heatingStart_[idx] != 0u) return heatingStart_[idx];
    return startEpoch(heating_, heatingEnd_, idx);
}
uint32_t coolingStart(uint8_t idx) const {
    if (idx >= CYCLE_HISTORY_SIZE) return 0u;
    if (coolingStart_[idx] != 0u) return coolingStart_[idx];
    return startEpoch(cooling_, coolingEnd_, idx);
}

    /** Отложенная запись в NVS. Вызывается из основного цикла. */
    void tick(uint32_t nowMs);
    bool save();

    void factoryReset();

    bool dirty() const { return dirty_; }
    uint32_t lastSaveMs() const { return lastSaveMs_; }
    uint32_t saveCount() const { return saveCount_; }
    uint32_t rejected() const { return rejected_; }

private:
    static void  pushCycle(uint32_t* arr, uint32_t* starts, uint32_t* stamps,
                           uint8_t& count, uint32_t seconds,
                           uint32_t startStamp, uint32_t stamp);
    static uint32_t estimate(const uint32_t* arr, uint8_t count, uint32_t cap);
    static bool  isPlausible(uint32_t seconds);
    /** Расчётное начало цикла = конец минус длительность. Запасной путь для
     *  записей прежней версии и для циклов без записанного начала. */
    static uint32_t startEpoch(const uint32_t* lenArr,
                               const uint32_t* endArr, uint8_t idx) {
        if (idx >= CYCLE_HISTORY_SIZE) return 0u;
        const uint32_t end = endArr[idx];
        if (end == 0u) return 0u;              // время на тот момент не знали
        const uint32_t len = lenArr[idx];
        return (end > len) ? (end - len) : 0u; // защита от «неправдоподобного»
    }

    uint32_t heating_[CYCLE_HISTORY_SIZE] = {0};
    uint32_t cooling_[CYCLE_HISTORY_SIZE]  = {0};
    // [v3] Моменты окончания в Unix-времени, параллельно массивам выше.
    uint32_t heatingEnd_[CYCLE_HISTORY_SIZE] = {0};
    uint32_t coolingEnd_[CYCLE_HISTORY_SIZE]  = {0};
    // [D-07] Моменты начала. Параллельны остальным и двигаются вместе с ними:
    // рассинхронизация индексов здесь дала бы в истории дату чужого цикла.
    uint32_t heatingStart_[CYCLE_HISTORY_SIZE] = {0};
    uint32_t coolingStart_[CYCLE_HISTORY_SIZE]  = {0};
    uint8_t  heatingCount_ = 0;
    uint8_t  coolingCount_  = 0;

    bool     dirty_       = false;
    uint32_t lastSaveMs_  = 0;
    uint32_t lastSaveAttemptMs_ = 0;
    bool     saveFailed_ = false;
    uint32_t saveCount_   = 0;
    uint32_t rejected_    = 0;
    uint32_t lastAcceptedMs_ = 0;
};

CycleHistory& cycleHistory();

// ---------------------------------------------------------------------------
//  Буфер графика
// ---------------------------------------------------------------------------
struct GraphPoint {
    // Время точки — НОМЕР пятиминутного слота с момента загрузки:
    // uptimeSeconds / TH_GRAPH_SLOT_SEC. Раньше здесь были секунды от millis()
    // (uint32): кольцо умирало вместе с переполнением millis() на ~49.7 сутках,
    // а поле занимало 4 байта. uint16 слотов даёт ~227 суток (65535 * 300 с),
    // а 4 -> 2 байта на точку возвращают 576 Б DRAM (статика и куча на ESP8266
    // делят одну память). В секунды слот разворачивает streamGraphStep()
    // (x TH_GRAPH_SLOT_SEC), поэтому формат ответа не меняется.
    uint16_t ts;      // слот времени: uptimeSeconds / TH_GRAPH_SLOT_SEC
    int16_t  raw;     // температура * 100
    int16_t  filt;    // фильтрованная * 100
    int16_t  setp;    // уставка * 100
    uint8_t  relay;   // 1 = реле включено
    uint8_t  mode;    // ThermostatMode
};

class GraphHistory {
public:
    void begin();

    /**
     * Дописать накопленную неполную страницу в Flash  [AUD-05].
     *
     * Зачем. Часовой агрегат попадает в страницу только когда страница
     * заполнена целиком (TH_GRAPH_PAGE_HOURS = 18 ч), и до этого он лежит
     * в одном поле ОЗУ. Питание пропало — и до 18 часов агрегатов нет ни
     * в Flash, ни в /api/graph/history. Восстановить их после загрузки
     * неоткуда: часы на ESP8266 обнуляются, и hourIdx без базы не
     * восстановить в принципе.
     *
     * Вызывается перед любой перезагрузкой (перезагрузка из интерфейса,
     * успешная прошивка). При обычной работе не вызывается: писать
     * страницу каждый час нельзя, это и есть тот износ, ради которого
     * страницы и введены.
     *
     * @return true, если что-то записано.
     */
    bool flushPending();

    /** Сколько агрегатов лежит в накопленной странице, ещё не записанной. */
    uint8_t pendingHours() const { return pageFill_; }

    void sample(uint32_t uptimeSec, float raw, float filt, float setp, bool relay, uint8_t mode);

    /** Число точек в кольце (не больше capacity()). */
    uint16_t count() const { return count_; }
    uint16_t capacity() const { return (uint16_t)TH_GRAPH_RING_SIZE; }

    /** idx = 0 — самая старая точка в кольце, count()-1 — самая свежая. */
    bool get(uint16_t idx, GraphPoint& out) const;

    /** Слот остаётся доступен для записи до первого достоверного измерения. */
    bool needsSample(uint32_t uptimeSec) const {
        return count_ == 0 || uptimeSec / TH_GRAPH_SLOT_SEC > lastSlot_;
    }

    /** Абсолютный uptime точки в секундах: (база переполнений + слот) * слот.
     *
     *  База растёт на 65536 при каждом переполнении uint16-слота (раз в
     *  ~227 суток), поэтому отдаваемое время НЕПРЕРЫВНО и совпадает с
     *  накопительным uptimeSeconds термостата: клиент считает возраст точки
     *  как `uptimeSeconds - ts` (data32/graph.js) и после переполнения не
     *  уезжает на 227 суток в прошлое. Формат ответа не меняется — это те же
     *  секунды uptime. */
    uint32_t uptimeSec(const GraphPoint& p) const {
        return ((lastSlot_ & kSlotBaseMask) + (uint32_t)p.ts) * TH_GRAPH_SLOT_SEC;
    }

    void clear() { count_ = 0; head_ = 0; lastSlot_ = 0; }

    // ------------------------------------------------------------------
    //  Часовые агрегаты в Flash [SPEC §13]
    // ------------------------------------------------------------------
    //
    //  Схема: агрегаты накапливаются в ОЗУ по одному в час, складываются
    //  в страницу на TH_GRAPH_PAGE_HOURS агрегатов, и страница целиком
    //  уходит в NVS. Страницы кольцевые — когда все TH_GRAPH_PAGE_COUNT
    //  заняты, перезаписывается самая старая.
    //
    //  Итог: 1 запись в Flash на 18 часов (~1,3 в сутки) и глубина
    //  TH_GRAPH_PAGE_COUNT * TH_GRAPH_PAGE_HOURS = 144 часа.
    //
    //  ВАЖНО: hourIdx считается ОТ БАЗОВОГО часа (baseHourIdx_), который
    //  задаётся при первой записи. Без RTC абсолютное время после
    //  перезагрузки неизвестно, а hourIdx переживает перезагрузку и
    //  однозначно задаёт порядок агрегатов.

    /** Накапливает измерение в текущий часовой агрегат (только ОЗУ). */
    void accumulateHour(bool tempValid, float tempC, bool relay, uint32_t nowMs);

    /** Сколько секунд реле включено в накапливаемом часу. */
    bool isHourDue(uint32_t nowMs);

    /** Закрывает час и, если страница заполнена, пишет её в NVS. */
    void tick(uint32_t nowMs);

    /** [v2] Привязать hourIdx к календарю.
     *
     *  epochUtc — системное время UTC, offsetMin — смещение к местному.
     *  Задаёт соответствие
     *      календарный час = baseEpochHour() + hourIdx
     *  и, пока граница агрегата ещё не задана, совмещает её с границей часа
     *  календаря.
     *
     *  Фаза учитывается явно [D-04]: база отсчитывается от начала
     *  НАКАПЛИВАЕМОГО агрегата, а не от текущего часа. Иначе при появлении
     *  времени не на первой секунде работы (нет RTC, SNTP ответил позже) все
     *  подписи оси уехали бы ровно на ту фазу, с которой шли границы агрегатов.
     *
     *  Привязка не пишется в NVS намеренно: hourIdx и так переживает
     *  перезагрузку, а при каждом старте привязка восстанавливается заново из
     *  текущего времени и текущего hourIdx. Запись в Flash на каждую
     *  перезагрузку ради значения, которое восстанавливается бесплатно,
     *  противоречит [SPEC §16].
     */
    void anchorToClock(int64_t epochUtc, int32_t offsetMin, uint32_t nowMs);

    /** Число агрегатов, доступных для чтения (из Flash + текущая страница). */
    uint16_t persistedCount() const { return outCount_; }
    /** Агрегат по индексу, 0 = самый старый. false = индекса нет.
     *  Читает из NVS; в ОЗУ держится только последний агрегат. */
    bool     persistedGet(uint16_t idx, GraphHour& out) const;

    uint32_t persistCount()   const { return hourSaves_; }
    uint32_t baseEpochHour()  const { return baseEpochHour_; }
    bool     timeKnown()      const { return timeKnown_; }
    // [BUG-026] clearPersisted() удалён как мёртвый код: он нигде не
    // вызывался, поскольку factory reset стирает журнал целиком через
    // Storage::eraseAll().

private:
    void loadPersisted();
    /** Пишет накопленную страницу в NVS и начинает новую. */
    bool flushPage();
    /** Запоминает последний закрытый агрегат (единственный, что лежит в ОЗУ). */
    void setLastHour(const GraphHour& h);

    // --- метаданные страниц [AUD-06] ---
    //
    // Раньше persistedGet() обходил ВСЕ восемь страниц на КАЖДЫЙ индекс:
    //   for (p = 0; p < 8; p++) { read(); validate(); if (idx < pg.count) return; }
    // То есть на 144 агрегата ответа это до 144 * 8 полных чтений по 184
    // байта из Flash с проверкой CRC. Каждое чтение — ожидание готовности
    // шины, и весь этот объём приходился на один HTTP-запрос.
    //
    // Теперь базовый час и число агрегатов каждой страницы лежат в ОЗУ
    // (8 * 3 = 24 байта + 8 байт на порядок) и заполняются один раз при
    // загрузке и после каждой записи. persistedGet() читает из Flash
    // ровно ОДНУ страницу — ту, в которой лежит запрошенный индекс.
    //
    // Попутно устранена вторая половина дефекта: страницы пишутся кольцом
    // (writePage_ = (p+1) % 8), а читались по номерам типов записей
    // REC_GRAPH_P0..P7. После первого оборота (~6 суток) и после любой
    // перезагрузки массив выдавался НЕ по времени, и интерфейс соединял
    // точки линией в порядке массива — то есть рисовал зигзаг через всю
    // историю. Теперь pageOrder_ хранит номера страниц от самой свежей к
    // самой старой, и persistedGet() обходит их именно в этом порядке.
    struct PageMeta {
        uint16_t baseHourIdx;   // hourIdx первого агрегата страницы
        uint8_t  count;         // сколько агрегатов записано
    };
    PageMeta   pages_[TH_GRAPH_PAGE_COUNT];
    // Номера страниц по убыванию baseHourIdx: [0] — самая свежая.
    uint8_t    pageOrder_[TH_GRAPH_PAGE_COUNT];
    uint8_t    pageOrderCount_ = 0;
    /** Пересобрать pages_/pageOrder_/outCount_ из Flash. */
    void scanPages();
    /** [D-06] Забыть сохранённые агрегаты: применяется при переполнении
     *  hourIdx, когда порядок страниц перестаёт означать порядок по времени.
     *  Только ОЗУ — перезапись слотов в Flash здесь была бы восемью лишними
     *  циклами стирания; слоты и так перезапишутся за 6 суток работы. */
    void forgetPersistedPages();
    /** Вставить страницу в pageOrder_ по убыванию часа. */
    void orderPage(uint8_t p);

    GraphPoint ring_[TH_GRAPH_RING_SIZE];
    // ВАЖНО: head_/count_ — uint16_t, а не uint8_t. Ёмкость кольца 288
    // больше 255, и при uint8_t счётчик молча застревал бы на 255,
    // теряя почти 3 часа истории. Модуль web печатает count в JSON,
    // поэтому здесь достаточно uint16_t, а не полного size_t.
    uint16_t   head_         = 0;   // индекс следующей записи
    uint16_t   count_        = 0;

    // Полный номер последнего сохранённого слота. Старшие биты общие для
    // всех точек кольца и восстанавливают время из 16-битной метки.
    static constexpr uint32_t kSlotBaseMask = 0xFFFF0000u;
    uint32_t   lastSlot_     = 0;

    // --- накопление текущего часа ---
    // Логика накопления вынесена в graph_agg.h, чтобы её проверял
    // нативный тест: копия логики в тесте проходила бы, даже когда
    // реальный код сломан.
    //
    // [A-M1] ДВА таймера, а не один. Раньше lastHourMs_ обслуживал
    // несовместимые задачи: accumulateHour() обновляла его КАЖДУЮ секунду
    // (из него считается dt для времени реле), а isHourDue() требовала от
    // него дельты не меньше часа. Разница никогда не набиралась, tick()
    // не срабатывал НИКОГДА, setLastHour()/flushPage() не вызывались, и
    // /api/graph/history отдавал count:0 — шесть суток истории были
    // структурно недостижимы. Смешивать два отсчёта в одном поле нельзя.
    gagg::Accum accum_;
    uint32_t   lastAccumMs_   = 0;   // предыдущий вызов accumulateHour (dt)
    uint32_t   hourStartMs_   = 0;   // начало текущего часа (граница)

    // --- страница, которая сейчас накапливается ---
    GraphPage  page_{};
    uint16_t   pageFill_     = 0;   // сколько агрегатов в page_
    uint32_t   pageAttemptMs_ = 0;
    bool       pageSaveFailed_ = false;
    uint8_t    writePage_    = 0;   // в какую страницу пишем (кольцо)
    uint16_t   baseHourIdx_  = 0;   // hourIdx, с которого пишем дальше
    bool       haveBase_     = false;

    // ВНИМАНИЕ, ОЗУ: отдельного кольца агрегатов в памяти НЕТ.
    //
    // Первая версия держала out_[TH_GRAPH_PERSIST_HOURS] (144 * 10 = 1440 Б)
    // копию прочитанного из Flash — и это переполнило DRAM: вместе с ростом
    // storage-журнала на стек оставалось ~1.5 КБ, чего не хватает даже для
    // main() Arduino, и ESP уходил в WDT (rst cause:2) ДО первого вывода.
    //
    // Агрегаты теперь читаются из NVS напрямую в момент запроса
    // (persistedGetFromFlash), а в ОЗУ лежит только текущая страница.
    // Источник истины — Flash, дубликата нет.
    //
    // Кэш из 1-2 последних агрегатов держим лишь затем, чтобы /api/graph/history
    // не читал Flash на каждый запрос браузера (раз в 30 с — не критично,
    // но лишнее чтение Flash нежелательно).
    GraphHour  lastHour_{};        // последний закрытый агрегат
    bool       lastHourValid_ = false;

    // Сколько агрегатов доступно для чтения. Значение пересчитывается из
    // страниц в Flash (recountFromFlash), в ОЗУ сами агрегаты не лежат.
    //
    // [AUD-06] Счётчик разделён на две части, потому что они лежат в
    // РАЗНЫХ местах и раньше считались одной суммой:
    //   flashCount_ — агрегаты в страницах Flash (основание pages_);
    //   outCount_   — flashCount_ + pageFill_, то есть ещё и текущая
    //                 накапливаемая страница, которая лежит в ОЗУ.
    // Сумма в одном поле была согласована только в первые 18 часов: дальше
    // индексы попадали в page_ (в Flash их нет), и persistedGet() отдавал
    // за прочитанную старьёй следующую страницу.
    uint16_t   flashCount_   = 0;
    uint16_t   outCount_     = 0;

    uint32_t   baseEpochHour_= 0;   // Unix-час, соответствующий hourIdx = 0
    bool       timeKnown_    = false;
    uint32_t   hourSaves_    = 0;
};

GraphHistory& graphHistory();

} // namespace th

#endif // TH_HISTORY_H

