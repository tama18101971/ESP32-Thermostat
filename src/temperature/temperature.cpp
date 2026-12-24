/**
 * temperature.cpp — работа с двумя DS18B20 по ROM-адресам.
 */
#include "temperature.h"
#include "settings/settings.h"
#include "log.h"

namespace th {

TemperatureSensors& sensors() {
    static TemperatureSensors instance;
    return instance;
}

TemperatureSensors::TemperatureSensors()
    : oneWire_(TH_ONEWIRE_PIN)
    , sensors_(&oneWire_) {}

// ---------------------------------------------------------------------------
//  Вспомогательное
// ---------------------------------------------------------------------------
bool TemperatureSensors::romEqual(const uint8_t* a, const uint8_t* b) {
    for (uint8_t i = 0; i < 8; i++) if (a[i] != b[i]) return false;
    return true;
}

void TemperatureSensors::printRomHex(const uint8_t* rom, char* out, size_t outLen) {
    if (!out || outLen < 18) return;
    // Формат DallasTemperature: "28-FFAA55BBCCDD"
    snprintf(out, outLen, "%02X-%02X%02X%02X%02X%02X%02X", rom[0], rom[1], rom[2],
             rom[3], rom[4], rom[5], rom[6]);
}

void TemperatureSensors::romToString(uint8_t idx, char* out, size_t outLen) const {
    if (!out || outLen == 0) return;
    const SensorInfo& s = ch_[idx & 1].info;
    if (!s.hasAddress) { out[0] = '\0'; return; }
    printRomHex(s.rom, out, outLen);
}

// ---------------------------------------------------------------------------
//  Инициализация
// ---------------------------------------------------------------------------
bool TemperatureSensors::begin(uint32_t nowMs) {
    // Первичный перечень устройств на шине.
    // В этой версии DallasTemperature begin() возвращает void, поэтому
    // количество устройств читаем отдельным вызовом — так же, как в
    // оригинальном скетче: sensors.begin(); sensors.getDeviceCount().
    sensors_.begin();
    uint8_t foundCount = sensors_.getDeviceCount();
    LOG_I("SENSOR", "DS18B20: found %u device(s) on bus", (unsigned)foundCount);

    // [PLAN_SENSOR_HOTSWAP] Поднимаем РЕЕСТР известных адресов. Он хранит
    // больше, чем каналы: адрес помнит и после освобождения канала, чтобы
    // вернувшийся датчик узнавался, а не считался новым.
    sp::reset(pool_);
    SensorAddrsPayload addrs;
    const bool haveAddrs = settings().getSensorAddrs(addrs);
    if (haveAddrs) {
        for (uint8_t k = 0; k < sp::SP_MAX_SLOTS; k++) {
            if (!addrs.known[k]) continue;
            memcpy(pool_.rom[k], addrs.rom[k], 8);
            pool_.known[k] = true;
        }
        LOG_I("SENSOR", "registry restored from NVS");
    }
    for (uint8_t i = 0; i < 2; i++) {
        ch_[i].slotOf_ = -1;
        ch_[i].info.state = SENSOR_UNUSED;
    }

    // Первичное назначение: занять каналы известными или новыми устройствами.
    uint8_t bus[8 * 8];
    const uint8_t busCount = collectBus(bus, 8);
    for (uint8_t i = 0; i < 2; i++) {
        applyPoolAction(i, sp::step(pool_, i, bus, busCount,
                                    TH_SENSOR_ABSENCE_RESCANS), nowMs);
    }

    for (uint8_t i = 0; i < 2; i++) {
        if (ch_[i].slotOf_ >= 0) {
            ch_[i].info.online = true;   // оптимизм до первого чтения
            ch_[i].info.state  = SENSOR_ONLINE;
            applyResolution(i);
            char rom[20];
            romToString(i, rom, sizeof(rom));
            LOG_I("SENSOR", "sensor %u: %s", (unsigned)i, rom);
        } else {
            ch_[i].info.online = false;
            ch_[i].info.state  = SENSOR_UNUSED;
            LOG_W("SENSOR", "sensor %u: not found", (unsigned)i);
        }
    }

    // [8.3 п.4] + [PLAN_SENSOR_HOTSWAP, S6] Граница окна отбраковки стартового
    // 85 °C теперь ПОКАнальная и задаётся при назначении адреса, то есть выше,
    // в applyPoolAction(). Каналу, которому адрес не достался, окно не нужно.

    // Реестр записываем, только если он изменился: первый запуск обязателен
    // (иначе после сброса питания тот же датчик снова будет «новым»), а
    // дальше изменения идут отложенно (R5).
    if (!haveAddrs || knownSlots() > 0) storeRegistry(nowMs, !haveAddrs);

    rescanDueMs_   = nowMs + TH_SENSOR_RESCAN_MS;
    lastRescanMs_  = nowMs;
    conversionPending_ = false;
    return foundCount > 0;
}

// ---------------------------------------------------------------------------
//  Назначение адресов  [A-M4]
// ---------------------------------------------------------------------------
//
// [A-M4] Проблема, которую это чинит: hasAddress ставился ТОЛЬКО в begin(),
// а rescan() каналы с !hasAddress пропускал («их обработает begin()», но begin
// больше никогда не вызывается). Сценарий «стенд запустили без датчиков, потом
// их воткнули» — ровно то, что описано в SPEC для стенда — приводил к тому,
// что датчики не назначались НИКОГДА: устройство оставалось в SAFE до
// перезагрузки питания. Тот же путь и для второго датчика, добавленного к
// уже работающему.
//
// [PLAN_SENSOR_HOTSWAP] Теперь назначением занимается реестр (sp::step), а
// эта функция — тонкая обёртка: решение принимает чистое правило, применение
// делает applyPoolAction(). Причина, по которой обёртка сохранена, а не удалена:
// rescan() зовёт назначение ДО проверки присутствия (см. комментарий [A-M4]
// там), и обе точки вызова должны остаться.
bool TemperatureSensors::assignAddresses(uint8_t foundCount) {
    bool changed = false;
    uint8_t bus[8 * 8];
    const uint8_t busCount = (foundCount <= 8) ? foundCount : 8;
    // Если вызывающий уже знает количество, но адреса не собирались, берём
    // их с шины сами: getDeviceCount() мог посчитать, а getAddress() — нет.
    if (busCount) collectBus(bus, 8);
    for (uint8_t i = 0; i < 2; i++) {
        if (ch_[i].slotOf_ >= 0) continue;
        const sp::Action act = sp::step(pool_, i, bus, busCount,
                                        TH_SENSOR_ABSENCE_RESCANS);
        if (act == sp::ACT_ASSIGN_KNOWN || act == sp::ACT_ASSIGN_NEW) changed = true;
    }
    return changed;
}

// ---------------------------------------------------------------------------
//  Реестр датчиков: сбор шины, назначение, освобождение  [PLAN_SENSOR_HOTSWAP]
// ---------------------------------------------------------------------------

// [PLAN_SENSOR_HOTSWAP] DallasTemperature отдаёт адреса через getAddress(i),
// и порядок discovery нестабилен между перезагрузками (это и зафиксировано в
// temperature.h как причина текущей архитектуры). Реестру порядок безразличен,
// поэтому собираем адреса в плотный массив — так их и ждёт sp::step().
uint8_t TemperatureSensors::collectBus(uint8_t* out, uint8_t maxCount) {
    uint8_t n = 0;
    for (uint8_t f = 0; f < 8 && n < maxCount; f++) {
        DeviceAddress addr;
        if (!sensors_.getAddress(addr, f)) break;
        memcpy(out + (size_t)n * 8, addr, 8);
        n++;
    }
    return n;
}

uint8_t TemperatureSensors::knownSlots() const {
    uint8_t n = 0;
    for (uint8_t k = 0; k < sp::SP_MAX_SLOTS; k++) {
        if (pool_.known[k]) n++;
    }
    return n;
}

// [PLAN_SENSOR_HOTSWAP] ЕДИНСТВЕННОЕ место, где меняется занятость канала.
// Всё остальное (rom, hasAddress, state, счётчики) — зеркала, и они обязаны
// меняться здесь вместе со слотом, иначе реестр и наблюдаемое состояние
// разойдутся.
void TemperatureSensors::applyPoolAction(uint8_t idx, sp::Action act, uint32_t nowMs) {
    Channel& c = ch_[idx & 1];
    const uint8_t chan = idx & 1;

    // [PLAN_SENSOR_HOTSWAP] СИНХРОНИЗАЦИЯ С ИСТОЧНИКОМ ИСТИНЫ. Решение принял
    // sp::step(), и он изменил pool_. Зеркала в Channel обязаны быть перенесены
    // ОТСЮДА, а не вычисляться заново: в первой редакции слот читался из
    // c.slotOf_, который никто не обновлял, и канал оставался свободным при
    // заполненном реестре — то есть ни один датчик не выходил в работу.
    c.slotOf_      = pool_.slotOf[chan];
    c.absentScans_ = pool_.absentScans[chan];

    if (act == sp::ACT_NONE) return;

    if (act == sp::ACT_RELEASE) {
        LOG_W("SENSOR",
              "sensor %u: confirmed absent for %u rescans - channel released"
              " (address kept in registry)",
              (unsigned)idx, (unsigned)TH_SENSOR_ABSENCE_RESCANS);
        c.info.hasAddress = false;
        c.info.online     = false;
        c.info.state      = SENSOR_UNUSED;
        c.info.lastReadValid = false;
        c.info.failCount  = 0;
        c.lossCounted_    = false;
        c.powerOn85Streak_ = 0;
        c.powerOn85Confirmed_ = false;
        c.hasValue_       = false;
        c.presentOnBus_   = false;
        c.successStreak_  = 0;
        memset(c.info.rom, 0, sizeof(c.info.rom));
        chain_[idx & 1].reset();
        c.needsSeed_ = true;   // придёт новый датчик — посеем его первым замером
        return;
    }

    // ACT_ASSIGN_KNOWN / ACT_ASSIGN_NEW — канал получил датчика.
    const int8_t slot = c.slotOf_;   // уже синхронизирован с pool_ выше
    if (slot < 0) {
        LOG_E("SENSOR", "pool: assign without slot - internal inconsistency");
        return;
    }
    memcpy(c.info.rom, pool_.rom[slot], 8);
    c.info.hasAddress = true;
    // [R3] Новый датчик — новое физическое место, поэтому состояние канала
    // сбрасывается целиком. Фильтры иначе выдали бы переходный выброс прежних
    // показаний — и не только выброс: обнулённая цепочка Калмана десятки
    // секунд выдаёт значения НИЖЕ истины, а на холодной комнате это означает
    // включение нагрева по несуществующим +0 °C. Поэтому не сброс, а ПОСЕВ
    // первым настоящим замером (см. readChannel и seedChannelFilters).
    chain_[idx & 1].reset();
    c.needsSeed_ = true;
    c.info.failCount     = 0;
    c.lossCounted_       = false;
    c.powerOn85Streak_   = 0;
    c.powerOn85Confirmed_ = false;
    c.info.lastReadValid = false;
    c.info.online        = true;   // оптимизм до первого чтения
    c.info.state         = SENSOR_ONLINE;
    c.hasValue_          = false;
    c.presentOnBus_      = true;
    c.successStreak_     = 0;
    // [S6] Окно отбраковки 85 °C открывается ЗДЕСЬ: первый замер нового
    // датчика — это законное значение power-on reset, и оно должно быть
    // отброшено молча, а не увести канал в отказ (см. R4 и temperature.cpp
    // в ветке TH_DS18B20_POWER_ON_C).
    powerOnWindowEndMs_[idx & 1] = nowMs + TH_DS18B20_REJECT_POWER_ON_MS;

    rebinds_++;
    lastReboundChannel_ = (int8_t)(idx & 1);
    applyResolution(idx);
    char rom[20];
    romToString(idx, rom, sizeof(rom));
    if (act == sp::ACT_ASSIGN_KNOWN) {
        LOG_I("SENSOR", "sensor %u: known address %s (slot %d), rebind #%lu",
              (unsigned)idx, rom, (int)slot, (unsigned long)rebinds_);
    } else {
        LOG_W("SENSOR", "sensor %u: NEW address %s (slot %d), rebind #%lu",
              (unsigned)idx, rom, (int)slot, (unsigned long)rebinds_);
    }
}

// [PLAN_SENSOR_HOTSWAP, R5] Запись реестра. Первое назначение пишем сразу,
// дальше откладываем: вызывается из rescan(), а он идёт каждые 10 с.
void TemperatureSensors::storeRegistry(uint32_t nowMs, bool immediate) {
    SensorAddrsPayload out;
    memset(&out, 0, sizeof(out));
    for (uint8_t k = 0; k < sp::SP_MAX_SLOTS; k++) {
        if (!pool_.known[k]) continue;
        memcpy(out.rom[k], pool_.rom[k], 8);
        out.known[k] = 1;
    }
    out.structureVersion = SENSOR_ADDRS_VERSION;
    if (immediate) {
        settings().setSensorAddrs(out);
    } else {
        // setSensorAddrs() обновляет и ОЗУ-копию; отложенный путь должен
        // получить те же данные, поэтому отдаём их через общий сеттер, а
        // отложенность обеспечиваем флагом.
        settings().setSensorAddrsMem(out);
        settings().markSensorAddrsDirty(nowMs);
    }
}

void TemperatureSensors::applyResolution(uint8_t idx) {
    if (!ch_[idx].info.hasAddress) return;
    sensors_.setResolution(ch_[idx].info.rom, TH_DS18B20_RESOLUTION);
    ch_[idx].info.resolution = sensors_.getResolution(ch_[idx].info.rom);
}

// ---------------------------------------------------------------------------
//  Чтение одного канала
// ---------------------------------------------------------------------------
void TemperatureSensors::readChannel(uint8_t idx, uint32_t nowMs) {
    Channel& c = ch_[idx & 1];
    c.hasValue_ = false;

    // [8.3 п.3] Канал, который отвечает на presence, но не отдаёт данные,
    // тоже нужно пробовать читать: после rescan() он помечен
    // presentOnBus_, но online ещё не поднят. Раньше условие
    // `!online -> return` исключал такой канал из чтения навсегда, и он
    // болтался между LOST и ONLINE каждые TH_SENSOR_RESCAN_MS.
    if (!c.info.hasAddress || (!c.info.online && !c.presentOnBus_)) return;

    // [ORIGINAL] tempC = sensors.getTempC(tempDeviceAddresN);
    // DallasTemperature сам возвращает DEVICE_DISCONNECTED_C (-127)
    // при обрыве шины, отсутствии ответа и ошибке CRC.
    //
    // [8.3 п.1] getTempC() ОДНОПРОХОДНЫЙ (isConnected -> readScratchPad),
    // поэтому одна испорченная транзакция сразу даёт -127. Повторяем
    // обрыв/CRC: одиночный наводящий импульс не должен выглядеть как отказ.
    // Проверки диапазона и 85 °C ниже НЕ повторяются — это свойство данных,
    // а не транзакции, и повтор ничего бы не изменил.
    float rawC = static_cast<float>(TH_DS18B20_DISCONNECTED_C);
    for (uint8_t attempt = 0; attempt < TH_SENSOR_READ_ATTEMPTS; attempt++) {
        rawC = sensors_.getTempC(c.info.rom);
        if (rawC != static_cast<float>(TH_DS18B20_DISCONNECTED_C)) break;
        if (attempt + 1 < TH_SENSOR_READ_ATTEMPTS) delay(TH_SENSOR_READ_RETRY_MS);
    }

    // [A-M3] Стартовое значение DS18B20.
    //
    // При подаче питания датчик отдаёт 85 °C, пока не выполнено первое
    // преобразование. 85 °C — частое значение ВНУТРИ диапазона [-55..125],
    // поэтому проверка «в диапазоне» ниже его не отбрасывает: первый замер
    // проходил как настоящий.
    //
    // Последствия были измеримыми: первая точка кольца графика равнялась
    // 8500 (шкала уезжала на сотни градусов на сутки), а максимум часового
    // агрегата уходил в Flash со значением 85. Защита «проверкой
    // measuredValid» из [BUG-032] не помогала — 85 °C валидно.
    //
    // [8.3 п.4] Отбраковка действует ТОЛЬКО в первые
    // TH_DS18B20_REJECT_POWER_ON_MS ПОСЛЕ СТАРТА (750 мс конверсии в 12 бит
    // плюс запас) и только для входа в память датчика. Это НЕ отказ
    // датчика: failCount не трогаем, иначе устройство на старте объявило бы
    // датчик потерянным и ушло бы в SAFE.
    //
    // [8.3 п.4] Раньше граница считалась от conversionStartMs_ — переменной, которую
    // tick() перезаписывает на КАЖДОМ тике при запросе нового преобразования.
    // Реальный возраст всегда был ≈1000 мс при пороге 2000, то есть флаг
    // всегда истинен, и 85.00 °C отбраковывался всю работу. Теперь граница
    // отсчитывается от powerOnWindowEndMs_[idx], заданного В МОМЕНТ НАЗНАЧЕНИЯ
    // адреса этому каналу (PLAN_SENSOR_HOTSWAP, S6) — для датчика, который
    // встал в канал через минуту после старта, его собственное окно ещё открыто.
    // Признак сравнения через int32_t переживает переполнение millis().
    const bool inPowerOnWindow = (int32_t)(nowMs - powerOnWindowEndMs_[idx]) < 0;
    if (rawC == TH_DS18B20_POWER_ON_C) {
        if (inPowerOnWindow) {
            c.powerOn85Streak_ = 0;
            c.powerOn85Confirmed_ = false;
            c.info.lastReadValid = false;
            c.hasValue_          = false;
            LOG_D("SENSOR",
                  "sensor %u: power-on value %.0f C discarded (startup window)",
                  (unsigned)idx, (double)rawC);
        } else if (!c.powerOn85Confirmed_) {
            if (c.powerOn85Streak_ < 3) c.powerOn85Streak_++;
            if (c.powerOn85Streak_ < 3) {
                handleFailure(idx, nowMs);
                return;
            }
            c.powerOn85Confirmed_ = true;
            powerOnResets_++;
            LOG_W("SENSOR",
                  "sensor %u: confirmed 85 C outside startup window, count %lu",
                  (unsigned)idx, (unsigned long)powerOnResets_);
        }
    } else {
        c.powerOn85Streak_ = 0;
        c.powerOn85Confirmed_ = false;
    }

    if (rawC == static_cast<float>(TH_DS18B20_DISCONNECTED_C)) {
        // [A-L12] Обрыв шины и повреждение данных — РАЗНЫЕ вещи, а счётчик
        // был один. DallasTemperature отдаёт -127 и при обрыве/отсутствии
        // ответа, и при ошибке CRC, и при «нет данных»: по одному числу
        // нельзя было понять, что именно сломалось. Проверка диапазона ниже
        // тоже попадала в тот же счётчик, хотя это вовсе не «повреждение».
        //
        // [A-L12, уточнение] Сам счётчик здесь больше НЕ растёт: событие
        // потери засчитывает handleFailure() — один раз на переход
        // online -> lost. Иначе дебаунс потери превращал один обрыв шины в
        // «обрыв: TH_SENSOR_FAIL_THRESHOLD» на канал.
        handleFailure(idx, nowMs);
        return;
    }

    // Дополнительная защита: значение вне физического диапазона DS18B20
    // считается повреждённым (CRC прошёл, но данные бессмысленны).
    if (rawC < TH_DS18B20_MIN_VALID || rawC > TH_DS18B20_MAX_VALID || rawC != rawC) {
        outOfRangeErrors_[idx & 1]++;
        handleFailure(idx, nowMs);
        return;
    }

    // --- успешное чтение ---
    // [A-L12] Канал пережил неудачные чтения, не дойдя до порога потери, —
    // это глитчи, и они копятся отдельно от событий потери. Если канал уже
    // объявлялся потерянным (lossCounted_), его неудачи засчитаны событием и
    // повторно в глитчи не идут.
    if (!c.lossCounted_ && c.info.failCount > 0) readGlitches_ += c.info.failCount;
    c.lossCounted_       = false;
    c.info.raw           = rawC;
    c.info.lastReadValid = true;
    c.info.failCount     = 0;
    c.info.online        = true;
    c.info.state         = SENSOR_ONLINE;
    c.info.lastOkMs      = nowMs;
    c.hasValue_          = true;
    // [8.3 п.3] Канал подтверждён полным чтением scratchpad, а не одним
    // лишь присутствием на шине, — снимаем признак «ждёт данных».
    c.presentOnBus_      = false;

    // [ORIGINAL] tempC0f = kalmanFilter0.filtered(medianFilter0.filtered(tempC0));
    // Фильтры питаются ВСЕГДА, даже пока skip_filters == true.
    //
    // [PLAN_SENSOR_HOTSWAP] Первый замер после смены датчика или восстановления
    // ПОСЕВАЕТ цепочку, а не разгоняет её от нуля. Иначе регулятор десятки
    // секунд работает по значениям, которых физически не было: наблюдалось
    // включение нагрева при «измеренных» 17.20 °C в комнате, где было 25.
    if (c.needsSeed_) {
        seedChannelFilters(idx, rawC);
        c.info.median   = rawC;
        c.info.filtered = rawC;
    } else {
        chain_[idx & 1].process(rawC, &c.info.median, &c.info.filtered);
    }

    if (c.successStreak_ < 0xFFFF) c.successStreak_++;
}

// ---------------------------------------------------------------------------
//  Обработка отказа датчика
// ---------------------------------------------------------------------------
void TemperatureSensors::handleFailure(uint8_t idx, uint32_t nowMs) {
    Channel& c = ch_[idx & 1];

    c.info.lastReadValid = false;
    c.hasValue_          = false;
    c.successStreak_     = 0;
    c.info.filtered      = 0.0f;
    c.info.median        = 0.0f;

    if (c.info.failCount < 0xFF) c.info.failCount++;

    if (c.info.failCount == TH_SENSOR_FAIL_THRESHOLD) {
        LOG_E("SENSOR", "could not read temperature data from device %u", (unsigned)idx);
    }

    if (c.info.failCount >= TH_SENSOR_FAIL_THRESHOLD) {
        // [A-L12] Потеря канала — СОБЫТИЕ: засчитывается ОДИН раз на переход
        // online -> lost, а не на каждое неудачное чтение. Дебаунс потери
        // (TH_SENSOR_FAIL_THRESHOLD) иначе превращал один физический обрыв
        // шины в «обрыв: 3» на канал и число замирало на этом значении.
        if (c.info.online && !c.lossCounted_) {
            c.lossCounted_ = true;
            lossEvents_[idx & 1]++;
        }
        c.info.online = false;
        c.info.state  = SENSOR_LOST;
    }

    // Ускоряем пересканирование шины после потери датчика.
    if (rescanDueMs_ == 0 || (int32_t)(nowMs - rescanDueMs_) > 0) {
        rescanDueMs_ = nowMs + 1000UL;
    }
}

// ---------------------------------------------------------------------------
//  Пересканирование шины
// ---------------------------------------------------------------------------
void TemperatureSensors::rescan(uint32_t nowMs) {
    lastRescanMs_ = nowMs;

    sensors_.begin();
    uint8_t foundCount = sensors_.getDeviceCount();
    LOG_D("SENSOR", "DS18B20: rescan, %u device(s)", (unsigned)foundCount);

    // [A-M4] + [PLAN_SENSOR_HOTSWAP] Назначение идёт ДО проверки присутствия,
    // и теперь это решение реестра: sp::step() за один проход и подтверждает
    // отсутствие (R1), и занимает свободный канал.
    //
    // Порядок важен и остаётся прежним: если бы присутствие проверялось
    // первым, канал, только что освобождённый, не успел бы получить нового
    // датчика в том же проходе.
    uint8_t bus[8 * 8];
    const uint8_t busCount = (foundCount <= 8) ? foundCount : 8;
    collectBus(bus, 8);
    char evictedRom[20];

    bool registryChanged = false;
    // [R7] Счётчики отсутствия ВСЕХ известных адресов, а не только тех, что
    // сейчас в каналах. По ним выбирается, кого забыть при нехватке места.
    sp::markBusPresence(pool_, bus, busCount);

    for (uint8_t i = 0; i < 2; i++) {
        pool_.evictedSlot = -1;
        const sp::Action act = sp::step(pool_, i, bus, busCount,
                                        TH_SENSOR_ABSENCE_RESCANS);
        // applyPoolAction() переносит слот и счётчик отсутствия из pool_ даже
        // при ACT_NONE, потому что счётчик мог измениться и без действия.
        applyPoolAction(i, act, nowMs);
        if (act == sp::ACT_NONE) continue;
        registryChanged = true;
        if (pool_.evictedSlot >= 0) {
            // Место в реестре кончилось, и новый датчик вытеснил свободный
            // слот. Говорим КАКОГО — и говорим ПРАВДУ: счётчик отсутствия
            // накапливается только пока идут пересканы, а они идут лишь при
            // неполадках. Поэтому «отсутствовал N пересканов» — это факт,
            // а «давно отсутствовал» было бы враньём: нередко счётчик у всех
            // свободных слотов одинаков, и выбирается первый по номеру.
            // Вытеснить любой свободный слот безопасно — там всё равно ничего
            // не подключено, — поэтому политика «дольше всех» тут лишь
            // приятный приоритет, а не основание для вывода.
            registryEvictions_++;
            printRomHex(pool_.evictedRom, evictedRom, sizeof(evictedRom));
            LOG_W("SENSOR",
                  "registry full: slot %d (%s) evicted after %u rescans"
                  " absent - making room for a new sensor",
                  (int)pool_.evictedSlot, evictedRom,
                  (unsigned)pool_.slotAbsentScans[pool_.evictedSlot]);
        }
        pool_.evictedSlot = -1;
    }

    for (uint8_t i = 0; i < 2; i++) {
        Channel& c = ch_[i];
        if (c.slotOf_ < 0) continue;          // канал свободен

        const bool present = sp::isPresent(bus, busCount, pool_.rom[c.slotOf_]);

        if (present) {
            // [8.3 п.3] Присутствие на шине — это НЕ доказательство, что датчик
            // читается. Раньше здесь поднимались online и обнулялся failCount
            // по одному ответу на ROM-search, и канал, отвечающий на presence,
            // но не отдающий scratchpad, мигал ONLINE/LOST каждые
            // TH_SENSOR_RESCAN_MS (10 с).
            //
            // Теперь rescan() только отмечает presentOnBus_, а online и
            // failCount поднимает исклюствительно успешное полное чтение
            // scratchpad в readChannel(). Так failCount честно накапливается,
            // а канал не «восстанавливается» из ничего.
            if (!c.info.online && !c.presentOnBus_) {
                LOG_I("SENSOR",
                      "sensor %u present on the bus, waiting for a valid reading",
                      (unsigned)i);
            }
            c.presentOnBus_ = true;
            applyResolution(i);
        } else {
            // Отсутствие НЕ освобождает канал мгновенно: сколько оно длится,
            // решает реестр (R1, TH_SENSOR_ABSENCE_RESCANS ресканов). Здесь
            // только состояние канала.
            if (c.info.online) {
                LOG_W("SENSOR",
                      "sensor %u disappeared from the bus (absent rescan %u/%u)",
                      (unsigned)i, (unsigned)c.absentScans_,
                      (unsigned)TH_SENSOR_ABSENCE_RESCANS);
            }
            c.info.online    = false;
            c.info.state     = SENSOR_LOST;
            c.presentOnBus_  = false;
        }
    }

    // [R5] Набор адресов изменился — запись отложенная, кроме первого.
    if (registryChanged) storeRegistry(nowMs, false);
}

// ---------------------------------------------------------------------------
//  Основной тик
// ---------------------------------------------------------------------------
void TemperatureSensors::tick(uint32_t nowMs) {
    const bool conversionReady = conversionPending_ && sensors_.isConversionComplete();
    const bool conversionTimedOut = conversionPending_ &&
        (uint32_t)(nowMs - conversionStartMs_) > TH_DS18B20_CONVERSION_MS * 3;
    for (uint8_t i = 0; i < 2; i++) {
        if (conversionReady) {
            readChannel(i, nowMs);
        } else if (conversionTimedOut && ch_[i].info.hasAddress) {
            handleFailure(i, nowMs);
        } else {
            ch_[i].info.lastReadValid = false;
            ch_[i].hasValue_ = false;
            ch_[i].successStreak_ = 0;
        }
    }

    // 2) [ORIGINAL] skip_filters: пока фильтры не «догнали», используются
    //    сырые значения.
    //
    // [BUG-022] Условие оригинала было:
    //        if ((tempC0 <= tempC0f) || (tempC1 <= tempC1f)) skip_filters = false;
    // Здесь оно было перенесено дословно. Но проверка на 3600 отсчётах при
    // постоянной температуре 23.42 градуса показала: условие НИ РАЗУ не
    // выполняется. Причина математическая: Kalman сходится к значению
    // асимптотически СНИЗУ и никогда его не превосходит, то есть
    // raw <= filtered для постоянного входа невозможно.
    //
    // Практического вреда это не приносило: флаг всё равно снимался при
    // переходе в NORMAL (Thermostat::enterMode -> setSkipFilters(false)), то
    // есть фильтры включались. Но сам по себе механизм был мёртвым кодом,
    // который выглядел как рабочий и вводил в заблуждение при чтении.
    //
    // Теперь условие соответствует своему назначению: фильтр считается
    // догнавшим, когда он отличается от сырого значения не более чем на
    // половину шага разрешения DS18B20 в 12 бит (0.0625 градуса, половина
    // = 0.03125). Это величина, ниже которой различие физически
    // неразличимо, и условие срабатывает за несколько секунд после старта.
    //
    // Порядок фильтров при этом НЕ меняется: рабочие значения по-прежнему
    // берутся из workingValue(), то есть до снятия флага — сырые.
    if (skipFilters_) {
        for (uint8_t i = 0; i < 2; i++) {
            const SensorInfo& s = ch_[i].info;
            if (!s.online || !s.lastReadValid) continue;
            if (fabsf(s.filtered - s.raw) > TH_FILTER_SETTLE_C) continue;

            LOG_I("SENSOR",
              "filters settled (sensor %u, delta %.4f C)",
              (unsigned)i, (double)fabsf(s.filtered - s.raw));
            skipFilters_ = false;
            break;
        }
    }

    // 3) Запуск нового преобразования, если предыдущее завершено.
    //    [ORIGINAL] sensors.setWaitForConversion(false);
    //            sensors.requestTemperatures();
    //            sensors.setWaitForConversion(true);
    if (!conversionPending_ || conversionReady || conversionTimedOut) {
        sensors_.setWaitForConversion(false);
        sensors_.requestTemperatures();
        sensors_.setWaitForConversion(true);
        conversionPending_ = true;
        conversionStartMs_  = nowMs;

    }

    // 4) Периодический перескан шины (только если есть проблемы с датчиками).
    //
    // [PLAN_SENSOR_HOTSWAP] Свободный канал — это «владелец воткнул датчик,
    // ждём». В этом состоянии опросучащается до TH_SENSOR_FREE_CHANNEL_RESCAN_MS:
    // иначе вставленный датчик обнаруживался бы на 8 секунд позже, и на экране
    // всё это время висело бы «канал свободен» — ровно то поведение, которое
    // и смутило при замене. Свободный канал длится секунды, так что цена
    // учащённого ROM-search ничтожна.
    bool needRescan = false;
    for (uint8_t i = 0; i < 2; i++) {
        if (ch_[i].slotOf_ < 0) { needRescan = true; break; }
        if (!ch_[i].info.online) { needRescan = true; break; }
    }
    if (needRescan && (int32_t)(nowMs - rescanDueMs_) >= 0) {
        rescan(nowMs);
        // [AUD-022] Свободный канал считаем ПОСЛЕ перескана: канал мог
        // освободиться прямо в нём (датчик вынут), и раньше такая ситуация
        // планировала следующую попытку через 10 с вместо 2 с — «вставленный
        // датчик ждал». Состояние «канал занят» после перескана, наоборот,
        // означает, что быстрый перескан больше не нужен.
        bool freeNow = false;
        for (uint8_t i = 0; i < 2; i++) {
            if (ch_[i].slotOf_ < 0) { freeNow = true; break; }
        }
        rescanDueMs_ = nowMs + (freeNow ? TH_SENSOR_FREE_CHANNEL_RESCAN_MS
                                        : TH_SENSOR_RESCAN_MS);
    }
}

// ---------------------------------------------------------------------------
//  Счётчики
// ---------------------------------------------------------------------------
uint8_t TemperatureSensors::onlineCount() const {
    uint8_t n = 0;
    if (ch_[0].info.online) n++;
    if (ch_[1].info.online) n++;
    return n;
}

} // namespace th
