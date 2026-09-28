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
 *  ГРАФИК
 * ---------------------------------------------------------------------------
 *  Кольцевой буфер в ОЗУ: TH_GRAPH_RING_SIZE точек с шагом
 *  TH_GRAPH_SAMPLE_MS (=5 мин) => ровно 24 часа. В Flash НЕ пишется
 *  ни одной строки: [SPEC §13] прямо допускает хранение в RAM, а лишние
 *  записи в Flash — это риск износа ради данных, которые легко
 *  восстановить. Текущие значения WebSocket отдаёт в реальном времени.
 */
#ifndef TH_HISTORY_H
#define TH_HISTORY_H

#include <Arduino.h>
#include "config.h"
#include "storage/storage.h"

namespace th {

// ---------------------------------------------------------------------------
//  История циклов
// ---------------------------------------------------------------------------
class CycleHistory {
public:
    void begin();

    /** Добавить завершённый цикл. Возвращает false, если цикл отброшен
     *  как недостоверный (слишком короткий/длинный) или чаще минимального
     *  интервала. Отброшенный цикл тоже не попадает в статистику. */
    bool addHeating(uint32_t seconds, uint32_t nowMs);
    bool addCooling(uint32_t seconds, uint32_t nowMs);

    bool hasEnoughForBackup() const {
        return heatingCount_ >= TH_MIN_CYCLES_FOR_BACKUP
            && coolingCount_  >= TH_MIN_CYCLES_FOR_BACKUP;
    }

    /** Взвешенная оценка длительности фазы, сек. 0 = данных нет. */
    uint32_t estimatedHeating() const;
    uint32_t estimatedCooling() const;

    uint32_t lastHeating() const { return heatingCount_ ? heating_[heatingCount_ - 1] : 0; }
    uint32_t lastCooling() const { return coolingCount_  ? cooling_[coolingCount_ - 1]  : 0; }

    uint8_t heatingCount() const { return heatingCount_; }
    uint8_t coolingCount()  const { return coolingCount_;  }

    const uint32_t* heating() const { return heating_; }
    const uint32_t* cooling()  const { return cooling_;  }

    /** Отложенная запись в NVS. Вызывается из основного цикла. */
    void tick(uint32_t nowMs);
    bool save();

    void factoryReset();

    bool dirty() const { return dirty_; }
    uint32_t lastSaveMs() const { return lastSaveMs_; }
    uint32_t saveCount() const { return saveCount_; }
    uint32_t rejected() const { return rejected_; }

private:
    static void  pushCycle(uint32_t* arr, uint8_t& count, uint32_t seconds);
    static uint32_t estimate(const uint32_t* arr, uint8_t count);
    static bool  isPlausible(uint32_t seconds);

    uint32_t heating_[CYCLE_HISTORY_SIZE] = {0};
    uint32_t cooling_[CYCLE_HISTORY_SIZE]  = {0};
    uint8_t  heatingCount_ = 0;
    uint8_t  coolingCount_  = 0;

    bool     dirty_       = false;
    uint32_t lastSaveMs_  = 0;
    uint32_t saveCount_   = 0;
    uint32_t rejected_    = 0;
    uint32_t lastAcceptedMs_ = 0;
};

CycleHistory& cycleHistory();

// ---------------------------------------------------------------------------
//  Буфер графика
// ---------------------------------------------------------------------------
struct GraphPoint {
    uint32_t ts;      // uptime, сек
    int16_t  raw;     // температура * 100
    int16_t  filt;    // фильтрованная * 100
    int16_t  setp;    // уставка * 100
    uint8_t  relay;   // 1 = реле включено
    uint8_t  mode;    // ThermostatMode
};

class GraphHistory {
public:
    void begin();

    void sample(uint32_t uptimeSec, float raw, float filt, float setp, bool relay, uint8_t mode);

    /** Число точек в кольце (не больше capacity()). */
    uint16_t count() const { return count_; }
    uint16_t capacity() const { return (uint16_t)TH_GRAPH_RING_SIZE; }

    /** idx = 0 — самая старая точка в кольце, count()-1 — самая свежая. */
    bool get(uint16_t idx, GraphPoint& out) const;

    /** Проверяет, что пора снять точку графика.
     *  Интервал — TH_GRAPH_SAMPLE_MS. Сбрасывает таймер при срабатывании. */
    bool isDue(uint32_t nowMs);

    void clear() { count_ = 0; head_ = 0; }

    uint32_t lastSampleMs() const { return lastSampleMs_; }

private:
    GraphPoint ring_[TH_GRAPH_RING_SIZE];
    // ВАЖНО: head_/count_ — uint16_t, а не uint8_t. Ёмкость кольца 288
    // больше 255, и при uint8_t счётчик молча застревал бы на 255,
    // теряя почти 3 часа истории. Модуль web печатает count в JSON,
    // поэтому здесь достаточно uint16_t, а не полного size_t.
    uint16_t   head_         = 0;   // индекс следующей записи
    uint16_t   count_        = 0;
    uint32_t   lastSampleMs_ = 0;
};

GraphHistory& graphHistory();

} // namespace th

#endif // TH_HISTORY_H
