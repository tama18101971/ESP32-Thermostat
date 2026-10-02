/**
 * schedule.h — суточное расписание уставки.
 *
 * ---------------------------------------------------------------------------
 *  ГДЕ ЭТОТ МОДУЛЬ В ИЕРАРХИИ
 * ---------------------------------------------------------------------------
 *
 *   DS3231 / NTP  ->  th::clock (TimeManager)  ->  ESP system time
 *                                              ->  th::schedule
 *                                              ->  activeSetpoint
 *                                              ->  Thermostat Core
 *
 *  Модуль НЕ знает про реле и НЕ переключает его. Он выдаёт число — уставку,
 *  а решение о нагреве принимает существующий, проверенный регулятор. Именно
 *  поэтому в ядре появилась одна строка и больше ничего.
 *
 *  Обратная зависимость запрещена: расписание обязано работать без Wi-Fi, без
 *  WebSocket и без сети как таковой. Единственный его внешний источник —
 *  th::clock, который при отсутствии и RTC, и сети честно сообщает «времени
 *  нет», а расписание в этом состоянии ПАДАЕТ НА РУЧНУЮ УСТАВКУ, а не
 *  выдумывает дату. Обратный вариант (расписание, полагающее на неизвестное
 *  время) означал бы, что отопление ведёт себя случайно именно тогда, когда
 *  владельцу нечем его проверить.
 *
 * ---------------------------------------------------------------------------
 *  ИЗНОС FLASH
 * ---------------------------------------------------------------------------
 *  Правка из Web UI приходит одним запросом и только переписывает ОЗУ плюс
 *  взводит флаг. Через TH_SCHEDULE_SAVE_DELAY без новых изменений выполняется
 *  ОДНА запись. Никаких записей «каждую минуту» и «на каждый кадр» здесь нет:
 *  расписание меняет уставку, а не состояние.
 */
#ifndef TH_SCHEDULE_H
#define TH_SCHEDULE_H

#include <Arduino.h>
#include "config.h"
#include "schedule/schedule_logic.h"

namespace th {

// Состояние расписания для интерфейса и журнала.
//
// Четыре состояния, а не два, потому что «расписание включено, но времени нет»,
// «время есть, но оно не подтверждено» и «расписание выключено» — это три
// разных утверждения, и каждое требует своего действия: первое — починить
// часы, второе — заменить батарейку в RTC или дождаться сети, третье — ничего.
enum ScheduleState : uint8_t {
    SCHED_OFF        = 0,   // выключено или точек нет: действует ручная уставка
    SCHED_ACTIVE     = 1,   // расписание действует
    SCHED_NO_TIME    = 2,   // включено, но времени нет: действует ручная
    // [D-02] Время взято из RTC, который стоял без питания: дата правдоподобна,
    // но не подтверждена ничем. Действовать по ней нельзя — расписание
    // выбрало бы точку по неверной минуте суток и молча пошло бы не по
    // расписанию. Поэтому это отдельное состояние, а не «время есть».
    SCHED_UNVERIFIED = 3
};

const char* scheduleStateName(ScheduleState s);

struct ScheduleInfo {
    bool     enabled       = false;
    uint8_t  count         = 0;
    uint8_t  state         = SCHED_OFF;   // см. ScheduleState; в JSON отдаётся именем
    uint8_t  activeIndex   = 0xFF;   // индекс действующей точки
    float    activeSetpoint = 0.0f;  // что реально применяет регулятор
    float    manualSetpoint = 0.0f;  // ручная уставка из Settings
    uint32_t nextChangeEpoch = 0;    // 0 = неизвестно
    uint8_t  nextChangeIndex = 0xFF;
    bool     timeKnown     = false;   // время вообще есть (показывать можно)
    bool     timeTrusted   = false;   // [D-02] время подтверждено (принимать можно)
    bool     dirty         = false;
    uint32_t saveCount     = 0;
    uint32_t changes       = 0;      // сколько раз уставка менялась по часам
    ScheduleEntryRecord e[TH_SCHEDULE_MAX_POINTS];
};

class ScheduleManager {
public:
    /** Загружает расписание из NVS. Отсутствие записи — не ошибка. */
    void begin();

    /** Обслуживание из основного цикла: пересчёт уставки раз в секунду и
     *  отложенная запись в Flash. Ни одного блокирующего ожидания. */
    void tick(uint32_t nowMs);

    // --- состояние (копии, потокобезопасно: Web читает, ядро спрашивает) ---
    bool     enabled() const { return enabled_; }
    uint8_t  count()   const { return count_; }
    const ScheduleEntryRecord* entries() const { return entries_; }
    ScheduleState state() const { return state_; }

    /**
     * ДЕЙСТВУЮЩАЯ УСТАВКА. Единственная функция, которой пользуется ядро.
     *
     * manual — ручная уставка из Settings. Возвращается как есть, когда
     * расписание не действует: выключено, точек нет или время неизвестно.
     * Именно так, а не «последнее известное значение расписания»: при
     * пропадании времени действовать по памяти означало бы греть по уставке,
     * которой уже никто не подтверждает.
     */
    float activeSetpoint(float manual) const;

    uint32_t nextChangeEpoch() const { return nextChange_; }
    void info(ScheduleInfo& out) const;

    // --- изменение (только ОЗУ + отложенная запись) ---
    bool setEnabled(bool on);
    /**
     * Заменить набор точек. Проверяется и нормализуется здесь же: час, минута,
     * диапазон уставки, повторы, сортировка. Возвращает false с текстом в err,
     * если после нормализации не осталось ни одной точки ИЛИ точек больше
     * допустимого.
     */
    bool setEntries(const ScheduleEntryRecord* e, uint8_t n,
                    char* err, size_t errLen);

    /** Немедленная запись (перед перезагрузкой/сбросом). */
    bool flush();
    void factoryReset();

    bool     dirty()     const { return dirty_; }
    uint32_t saveCount() const { return saveCount_; }
    uint32_t changes()   const { return changes_; }

private:
    /** Пересчитать действующую точку и время следующей смены. */
    void recompute();
    bool persist();
    /** Взвести отложенную запись: ОЗУ изменена, Flash — через таймаут. */
    void markDirty();
    /** Границы уставки в сотых градуса — из config.h, как у регулятора. */
    static int16_t setpointMinCenti();
    static int16_t setpointMaxCenti();

    ScheduleEntryRecord entries_[TH_SCHEDULE_MAX_POINTS] = {{0, 0, 0}};
    uint8_t  count_    = 0;
    bool     enabled_  = false;

    ScheduleState state_       = SCHED_OFF;
    uint8_t  activeIdx_        = 0xFF;
    uint32_t nextChange_       = 0;
    uint32_t changes_          = 0;
    // Минута суток, на которой закончился последний пересчёт. Хранится, а не
    // вычисляется заново, потому что пересчёт обязан случиться РОВНО на
    // границе минуты: иначе смена уставки «поплыла бы» на ту величину, на
    // которую позже сработает tick().
    uint16_t lastMinute_       = 0xFFFF;
    // Признак «время было и было достоверным». Достоверность меняется сама
    // (пришла синхронизация — время подтверждено), поэтому состояние хранится
    // для сравнения, а не вычисляется каждый раз заново.
    bool     timeWasTrusted_   = false;

    bool     dirty_            = false;
    uint32_t dirtySinceMs_     = 0;
    uint32_t saveCount_        = 0;
    uint32_t retryMs_          = TH_SCHEDULE_SAVE_DELAY;
    uint32_t lastTickMs_       = 0;
    uint32_t lastFailLogMs_    = 0;
};

ScheduleManager& schedule();

} // namespace th

#endif // TH_SCHEDULE_H
