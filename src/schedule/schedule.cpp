/**
 * schedule.cpp — суточное расписание уставки.
 *
 * Модуль сознательно НЕ трогает реле и не знает про регулятор. Он отвечает на
 * один вопрос: какая уставка действует сейчас. Всё остальное — решение
 * существующего, проверенного термостата.
 */
#include "schedule.h"

#include <string.h>

#include "log.h"
#include "clock/clock.h"
#include "settings/settings.h"
#include "storage/storage.h"

namespace th {

ScheduleManager& schedule() {
    static ScheduleManager instance;
    return instance;
}

const char* scheduleStateName(ScheduleState s) {
    switch (s) {
        case SCHED_ACTIVE:     return "active";
        case SCHED_NO_TIME:    return "no-time";
        case SCHED_UNVERIFIED: return "unverified-time";
        default:               return "off";
    }
}

// ---------------------------------------------------------------------------
//  Границы уставки
// ---------------------------------------------------------------------------
//
// Берутся из config.h, а не из настроек: диапазон уставки задан оригинальным
// алгоритмом регулирования, и уставка из расписания обязана подчиняться тем же
// границам, что и ручная. Свои числа здесь означали бы второе место, где
// живёт решение о допустимом диапазоне.
int16_t ScheduleManager::setpointMinCenti() { return (int16_t)(TH_SETPOINT_MIN * 100.0f); }
int16_t ScheduleManager::setpointMaxCenti() { return (int16_t)(TH_SETPOINT_MAX * 100.0f); }

// ---------------------------------------------------------------------------
//  begin()
// ---------------------------------------------------------------------------
void ScheduleManager::begin() {
    count_   = 0;
    enabled_ = false;
    memset(entries_, 0, sizeof(entries_));

    SchedulePayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = SCHEDULE_VERSION;

    if (storage().read(REC_SCHEDULE, &p, sizeof(p)) && p.structureVersion == SCHEDULE_VERSION) {
        enabled_ = p.enabled ? true : false;
        uint8_t n = p.count;
        if (n > TH_SCHEDULE_MAX_POINTS) n = TH_SCHEDULE_MAX_POINTS;
        // Точки нормализуются и ПРИ ЧТЕНИИ: запись могла прийти из более
        // старой прошивки или из ручной правки Flash, и доверять её порядку
        // нельзя. indexForMinute() полагается на сортировку.
        count_ = sched::normalize(p.e, n, setpointMinCenti(), setpointMaxCenti());
        memcpy(entries_, p.e, sizeof(entries_));
        logPrint(tlog::LVL_INFO, "Schedule: loaded, %u points, %s",
                 (unsigned)count_, enabled_ ? "enabled" : "disabled");
    } else {
        // Отсутствие расписания — обычное состояние, а не поломка: до первой
        // правки в интерфейсе его просто нет.
        logPrint(tlog::LVL_INFO, "Schedule: none stored, manual setpoint in use");
    }

    dirty_        = false;
    lastMinute_   = 0xFFFF;
    timeWasTrusted_ = clock().timeTrusted();
    recompute();
}

// ---------------------------------------------------------------------------
//  Пересчёт действующей уставки
// ---------------------------------------------------------------------------
void ScheduleManager::recompute() {
    state_       = SCHED_OFF;
    activeIdx_   = 0xFF;
    nextChange_  = 0;

    if (!enabled_ || count_ == 0) {
        // Расписание выключено или пусто: действует ручная уставка. Это
        // штатное состояние, а не отказ.
        timeWasTrusted_ = clock().timeTrusted();
        return;
    }

    if (!clock().timeTrusted()) {
        // Времени нет либо оно есть, но не подтверждено ничем. Выдумывать
        // дату нельзя, поэтому расписание ЗАМОЛКАЕТ и управление идёт по ручной
        // уставке. Владелец узнаёт об этом из интерфейса (state = no-time или
        // unverified-time), а не из того, что утром не включилось отопление.
        //
        // [D-02] Различить «нет времени» и «время есть, но RTC стоял без
        // батарейки» обязательно: лечатся эти случаи противоположно — в первом
        // нужен NTP или живой RTC, во втором батарейка в модуле. Объединять их
        // значит слать владельца не туда.
        state_ = clock().timeValid() ? SCHED_UNVERIFIED : SCHED_NO_TIME;
        timeWasTrusted_ = false;
        return;
    }

    const int32_t   offsetMin = settings().utcOffsetMin();
    const int64_t   epochUtc  = (int64_t)clock().epochUtc();
    const int64_t   localSec  = epochUtc + (int64_t)offsetMin * 60LL;
    const uint16_t  minute    = (uint16_t)((localSec / 60LL) % 1440LL);

    const uint8_t idx = sched::indexForMinute(entries_, count_, minute);
    if (idx == sched::kNone) {
        state_ = SCHED_OFF;
        return;
    }
    activeIdx_  = idx;
    state_      = SCHED_ACTIVE;
    nextChange_ = sched::nextChangeEpoch(epochUtc, offsetMin, entries_, count_);
    lastMinute_ = minute;
    timeWasTrusted_ = true;
}

float ScheduleManager::activeSetpoint(float manual) const {
    // Активна ровно одна точка — SCHED_ACTIVE. Все остальные состояния отдают
    // ручную уставку, и это ЗАЩИТНОЕ поведение: лучше управлять по ручной
    // уставке, чем по уставке, вычисленной из несуществующей даты.
    if (state_ != SCHED_ACTIVE) return manual;
    if (activeIdx_ >= count_)  return manual;
    return (float)entries_[activeIdx_].setpointCenti / 100.0f;
}

// ---------------------------------------------------------------------------
//  tick()
// ---------------------------------------------------------------------------
//
// Раз в секунду, а не по событию «минута сменилась»: событие в этом проекте
// поймать нечем, а сравнение с сохранённой минутой стоит одного вычитания.
// Секундная частота здесь не создаёт нагрузки ни на шину, ни на Flash —
// пересчёт не пишет ничего никуда.
void ScheduleManager::tick(uint32_t nowMs) {
    if (lastTickMs_ != 0 && (uint32_t)(nowMs - lastTickMs_) < 1000UL) return;
    lastTickMs_ = nowMs;

    const bool trusted = clock().timeTrusted();

    if (enabled_ && count_ > 0) {
        // Время могло появиться (NTP) или пропасть, а доверие к нему могло
        // смениться — все три случая обязаны приводить к пересчёту, иначе
        // расписание осталось бы в состоянии, которое уже не соответствует
        // часам.
        const uint16_t minuteNow = trusted
            ? (uint16_t)(((int64_t)clock().epochUtc() +
                          (int64_t)settings().utcOffsetMin() * 60LL) / 60LL % 1440LL)
            : 0xFFFF;

        const bool minuteChanged   = (minuteNow != lastMinute_);
        const bool trustChanged    = (trusted != timeWasTrusted_);

        if (minuteChanged || trustChanged) {
            const float before = activeSetpoint(settings().setpoint());
            const uint8_t beforeIdx = activeIdx_;
            recompute();
            const float after = activeSetpoint(settings().setpoint());

            if (trustChanged || beforeIdx != activeIdx_ || before != after) {
                if (state_ == SCHED_ACTIVE) {
                    changes_++;
                    char stamp[20];
                    ds3231::formatLocal((int64_t)clock().epochUtc(),
                                        settings().utcOffsetMin(), stamp, sizeof(stamp));
                    logPrint(tlog::LVL_INFO,
                             "Schedule: setpoint %.2f -> %.2f at %s (point %u of %u)",
                             (double)before, (double)after, stamp,
                             (unsigned)activeIdx_, (unsigned)count_);
                } else if (trustChanged) {
                    // Смена состояния без смены уставки тоже заслуживает строки:
                    // «расписание включено, но времени нет» и «время не
                    // подтверждено» — это отказы, которые иначе видны только
                    // в интерфейсе.
                    logPrint(tlog::LVL_WARN,
                             "Schedule: state is now \"%s\", manual setpoint %.2f in use",
                             scheduleStateName(state_), (double)after);
                }
            }
        }
    } else if (state_ != SCHED_OFF) {
        // Расписание выключено или пусто: пересчитывать НЕЧЕГО, и иначе
        // пересчёт шёл бы каждую секунду вечно, потому что lastMinute_ в
        // этом состоянии не обновляется. Здесь же состояние приводится к
        // SCHED_OFF явно — иначе включённый флажок с пустым набором точек
        // показывался бы в интерфейсе как действующее расписание.
        state_        = SCHED_OFF;
        activeIdx_    = 0xFF;
        nextChange_   = 0;
        lastMinute_   = 0xFFFF;
        timeWasTrusted_ = trusted;
    }

    // Отложенная запись. Тот же приём, что у настроек: правка из интерфейса
    // даёт одну запись на всю серию изменений, а не одну на каждый символ.
    if (dirty_) {
        if ((uint32_t)(nowMs - dirtySinceMs_) >= retryMs_) {
            persist();
        }
    }
}

// ---------------------------------------------------------------------------
//  Изменение расписания
// ---------------------------------------------------------------------------
bool ScheduleManager::setEnabled(bool on) {
    if (enabled_ == on) return true;
    enabled_ = on;
    recompute();
    markDirty();
    return true;
}

bool ScheduleManager::setEntries(const ScheduleEntryRecord* e, uint8_t n,
                                 char* err, size_t errLen) {
    if (err && errLen) err[0] = '\0';

    if (n > TH_SCHEDULE_MAX_POINTS) {
        if (err && errLen) strncpy(err, "too many points", errLen - 1);
        return false;
    }
    if (n == 0) {
        // Пустое расписание — законное состояние («выключено»), но очищать
        // надо явно, иначе кнопка «удалить точку» отключала бы расписание
        // молча. Разрешаем: дальше enabled_ решает, действует оно или нет.
        count_ = 0;
        memset(entries_, 0, sizeof(entries_));
        recompute();
        markDirty();
        return true;
    }

    ScheduleEntryRecord tmp[TH_SCHEDULE_MAX_POINTS];
    memset(tmp, 0, sizeof(tmp));
    for (uint8_t i = 0; i < n; i++) tmp[i] = e[i];

    // Нормализация — та же, что при чтении из Flash: час, минута, диапазон,
    // повторы, сортировка. Расписание из интерфейса проходит те же проверки,
    // что и из флешки: доверять валидации JavaScript нельзя, клиент мог
    // прислать что угодно.
    const uint8_t m = sched::normalize(tmp, n, setpointMinCenti(), setpointMaxCenti());
    if (m == 0) {
        if (err && errLen) strncpy(err, "no valid points", errLen - 1);
        return false;
    }
    if (m != n) {
        // Часть точек отброшена. Это не ошибка запроса, но молчать нельзя:
        // интерфейс покажет, сколько сохранилось на самом деле.
        if (err && errLen) strncpy(err, "duplicate or out-of-range points dropped", errLen - 1);
    }

    count_ = m;
    memcpy(entries_, tmp, sizeof(tmp));
    recompute();
    markDirty();
    return true;
}

// Взвод отложенной записи. Отдельная функция, чтобы её нельзя было забыть в
// новом пути изменения: забытый markDirty() означает настройку, которая
// работает до перезагрузки и пропадает после неё, — худший вид отказа.
void ScheduleManager::markDirty() {
    dirty_        = true;
    dirtySinceMs_ = millis();
}

bool ScheduleManager::flush() {
    if (!dirty_) return true;
    return persist();
}

bool ScheduleManager::persist() {
    SchedulePayload p;
    memset(&p, 0, sizeof(p));
    p.enabled = enabled_ ? 1u : 0u;
    p.count   = count_;
    memcpy(p.e, entries_, sizeof(p.e));
    p.structureVersion = SCHEDULE_VERSION;

    if (!storage().write(REC_SCHEDULE, &p, sizeof(p))) {
        // [BUG-013] Флаг «грязно» при отказе НЕ снимается: иначе запись
        // потерялась бы молча. Но и не остаётся как есть: условие в tick()
        // сравнивает возраст dirtySinceMs_, поэтому без сдвига отметки времени
        // каждая итерация петли удовлетворяла бы «пора повторить» и порт
        // забивался бы тысячами попыток в секунду.
        retryMs_ = TH_SCHEDULE_SAVE_RETRY_MS;
        dirtySinceMs_ = millis();
        if ((uint32_t)(millis() - lastFailLogMs_) >= 30000UL) {
            lastFailLogMs_ = millis();
            logPrint(tlog::LVL_ERROR, "Schedule: NVS write failed (err=%u)",
                     (unsigned)storage().lastError());
        }
        return false;
    }
    dirty_        = false;
    saveCount_++;
    retryMs_      = TH_SCHEDULE_SAVE_DELAY;
    logPrint(tlog::LVL_INFO, "Schedule: saved (%u points, %s, save #%u)",
             (unsigned)count_, enabled_ ? "enabled" : "disabled",
             (unsigned)saveCount_);
    return true;
}

void ScheduleManager::factoryReset() {
    count_    = 0;
    enabled_  = false;
    memset(entries_, 0, sizeof(entries_));
    recompute();
    dirty_ = true;
    persist();
    logWarn(F("Schedule: cleared"));
}

void ScheduleManager::info(ScheduleInfo& out) const {
    out.enabled        = enabled_;
    out.count          = count_;
    out.state          = state_;
    out.activeIndex    = activeIdx_;
    out.manualSetpoint = settings().setpoint();
    out.activeSetpoint = activeSetpoint(out.manualSetpoint);
    out.nextChangeEpoch = nextChange_;
    out.timeKnown      = clock().timeValid();
    out.timeTrusted    = clock().timeTrusted();
    out.dirty          = dirty_;
    out.saveCount      = saveCount_;
    out.changes        = changes_;

    out.nextChangeIndex = 0xFF;
    if (out.timeTrusted && state_ == SCHED_ACTIVE) {
        const int64_t  epochUtc  = (int64_t)clock().epochUtc();
        const int32_t  offsetMin = settings().utcOffsetMin();
        const uint16_t minute = (uint16_t)(((epochUtc + (int64_t)offsetMin * 60LL) / 60LL) % 1440LL);
        out.nextChangeIndex = sched::nextIndexAfter(entries_, count_, minute);
    }

    memset(out.e, 0, sizeof(out.e));
    memcpy(out.e, entries_, sizeof(out.e));
}

} // namespace th
