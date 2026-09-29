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
    logPrint(tlog::LVL_INFO, "DS18B20: found %u device(s) on bus", (unsigned)foundCount);

    // Подставляем сохранённые ROM-адреса.
    SensorAddrsPayload addrs;
    bool haveAddrs = settings().getSensorAddrs(addrs);

    if (haveAddrs) {
        for (uint8_t i = 0; i < 2; i++) {
            if (addrs.valid[i]) {
                memcpy(ch_[i].info.rom, addrs.rom[i], 8);
                ch_[i].info.hasAddress = true;
                ch_[i].info.state      = SENSOR_UNUSED;
            }
        }
    }

    // Первичное назначение: если адреса не сохранены (первый запуск) либо
    // в сохранённом адресе больше нет на шине — берём свободное устройство.
    const bool changed = assignAddresses(foundCount);

    for (uint8_t i = 0; i < 2; i++) {
        if (ch_[i].info.hasAddress) {
            ch_[i].info.online = true;   // оптимизм до первого чтения
            ch_[i].info.state  = SENSOR_ONLINE;
            applyResolution(i);
            char rom[20];
            romToString(i, rom, sizeof(rom));
            logPrint(tlog::LVL_INFO, "Sensor %u: %s", (unsigned)i, rom);
        } else {
            ch_[i].info.online = false;
            ch_[i].info.state  = SENSOR_UNUSED;
            logPrint(tlog::LVL_WARN, "Sensor %u: not found", (unsigned)i);
        }
    }

    // Сохраняем адреса, если они изменились.
    if (changed || !haveAddrs) {
        SensorAddrsPayload out;
        memset(&out, 0, sizeof(out));
        for (uint8_t i = 0; i < 2; i++) {
            memcpy(out.rom[i], ch_[i].info.rom, 8);
            out.valid[i] = ch_[i].info.hasAddress ? 1 : 0;
        }
        settings().setSensorAddrs(out);
    }

    rescanDueMs_   = nowMs + TH_SENSOR_RESCAN_MS;
    lastRescanMs_  = nowMs;
    conversionPending_ = false;
    return foundCount > 0;
}

// ---------------------------------------------------------------------------
//  Назначение адресов  [A-M4]
// ---------------------------------------------------------------------------
//
// Логика вынесена из begin() без изменения, потому что вызывается теперь из
// ДВУХ мест.
//
// [A-M4] Проблема, которую это чинит: hasAddress ставился ТОЛЬКО в begin(),
// а rescan() каналы с !hasAddress пропускал («их обработает begin()», но begin
// больше никогда не вызывается). Сценарий «стенд запустили без датчиков, потом
// их воткнули» — ровно то, что описано в SPEC для стенда — приводил к тому,
// что датчики не назначались НИКОГДА: устройство оставалось в SAFE до
// перезагрузки питания. Тот же путь и для второго датчика, добавленного к
// уже работающему.
//
// Возвращает true, если назначение изменилось (нужна запись в NVS).
bool TemperatureSensors::assignAddresses(uint8_t foundCount) {
    bool changed = false;
    bool assigned[8] = {false};
    // Помечаем адреса, уже занятые сохранёнными/назначенными каналами.
    for (uint8_t i = 0; i < 2; i++) {
        if (!ch_[i].info.hasAddress) continue;
        for (uint8_t f = 0; f < foundCount && f < 8; f++) {
            DeviceAddress addr;
            if (!sensors_.getAddress(addr, f)) continue;
            if (romEqual(addr, ch_[i].info.rom)) assigned[f] = true;
        }
    }
    for (uint8_t i = 0; i < 2; i++) {
        if (ch_[i].info.hasAddress) continue;
        for (uint8_t f = 0; f < foundCount && f < 8; f++) {
            if (assigned[f]) continue;
            DeviceAddress addr;
            if (!sensors_.getAddress(addr, f)) continue;
            memcpy(ch_[i].info.rom, addr, 8);
            ch_[i].info.hasAddress = true;
            assigned[f] = true;
            changed = true;

            // Новый канал должен начать читаться немедленно: иначе тик
            // чтения пропустит его по online == false, и выход в NORMAL
            // задержится ещё на цикл восстановления.
            ch_[i].info.online    = true;
            ch_[i].info.state     = SENSOR_ONLINE;
            ch_[i].info.failCount = 0;
            ch_[i].info.lastReadValid = false;
            ch_[i].successStreak_ = 0;
            applyResolution(i);
            char rom[20];
            romToString(i, rom, sizeof(rom));
            logPrint(tlog::LVL_INFO, "Sensor assigned to channel %u: %s",
                     (unsigned)i, rom);
            break;
        }
    }
    return changed;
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

    if (!c.info.hasAddress || !c.info.online) return;

    // [ORIGINAL] tempC = sensors.getTempC(tempDeviceAddresN);
    // DallasTemperature сам возвращает DEVICE_DISCONNECTED_C (-127)
    // при обрыве шины, отсутствии ответа и ошибке CRC.
    float rawC = sensors_.getTempC(c.info.rom);

    // [A-M3] Стартовое значение DS18B20.
    //
    // При подаче питания датчик отдаёт 85 °C, пока не выполнено первое
    // преобразование. 85 °C — честое значение ВНУТРИ диапазона [-55..125],
    // поэтому проверка «в диапазоне» ниже его не отбрасывает: первый замер
    // проходил как настоящий.
    //
    // Последствия были измеримыми: первая точка кольца графика равнялась
    // 8500 (шкала уезжала на сотни градусов на сутки), а максимум часового
    // агрегата уходил в Flash со значением 85. Защита «проверкой
    // measuredValid» из [BUG-032] не помогала — 85 °C валидно.
    //
    // Отбраковка действует ТОЛЬКО в первые TH_DS18B20_REJECT_POWER_ON_MS
    // (750 мс конверсии в 12 бит плюс запас) и только для входа в память
    // датчика. Это НЕ отказ датчика: failCount не трогаем, иначе устройство
    // на старте объявило бы датчик потерянным и ушло бы в SAFE.
    //
    // Первое чтение идёт ДО запроса преобразования (см. tick(), шаг 1 перед
    // шагом 3), поэтому для самого первого тика conversionStartMs_ == 0 —
    // этот случай закрывает первое условие.
    const bool conversionUnproven =
        (conversionStartMs_ == 0) ||
        ((uint32_t)(nowMs - conversionStartMs_) < TH_DS18B20_REJECT_POWER_ON_MS);
    if (conversionUnproven && rawC == TH_DS18B20_POWER_ON_C) {
        c.info.lastReadValid = false;
        c.hasValue_          = false;
        logPrint(tlog::LVL_DEBUG,
                 "Sensor %u: power-on value %.0f C discarded (conversion unproven)",
                 (unsigned)idx, (double)rawC);
        return;
    }

    if (rawC == static_cast<float>(TH_DS18B20_DISCONNECTED_C)) {
        // [A-L12] Обрыв шины и повреждение данных — РАЗНЫЕ вещи, а счётчик
        // был один. DallasTemperature отдаёт -127 и при обрыве/отсутствии
        // ответа, и при ошибке CRC, и при «нет данных»: по одному числу
        // нельзя было понять, что именно сломалось. Проверка диапазона ниже
        // тоже попадала в тот же счётчик, хотя это вовсе не «повреждение».
        busErrors_++;
        handleFailure(idx, nowMs);
        return;
    }

    // Дополнительная защита: значение вне физического диапазона DS18B20
    // считается повреждённым (CRC прошёл, но данные бессмысленны).
    if (rawC < TH_DS18B20_MIN_VALID || rawC > TH_DS18B20_MAX_VALID || rawC != rawC) {
        crcErrors_++;
        handleFailure(idx, nowMs);
        return;
    }

    // --- успешное чтение ---
    c.info.raw           = rawC;
    c.info.lastReadValid = true;
    c.info.failCount     = 0;
    c.info.online        = true;
    c.info.state         = SENSOR_ONLINE;
    c.info.lastOkMs      = nowMs;
    c.hasValue_          = true;

    // [ORIGINAL] tempC0f = kalmanFilter0.filtered(medianFilter0.filtered(tempC0));
    // Фильтры питаются ВСЕГДА, даже пока skip_filters == true.
    chain_[idx & 1].process(rawC, &c.info.median, &c.info.filtered);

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
        logPrint(tlog::LVL_ERROR, "Error: Could not read temperature data from device %u.", (unsigned)idx);
    }

    if (c.info.failCount >= TH_SENSOR_FAIL_THRESHOLD) {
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
    logPrint(tlog::LVL_DEBUG, "DS18B20: rescan, %u device(s)", (unsigned)foundCount);

    // [A-M4] Назначение адресов — ДО проверки присутствия. Раньше каналы с
    // !hasAddress просто пропускались с комментарием «обработает begin()»,
    // но begin() больше не вызывается: датчик, подключённый после старта,
    // не получал канала никогда.
    if (assignAddresses(foundCount)) {
        SensorAddrsPayload out;
        memset(&out, 0, sizeof(out));
        for (uint8_t i = 0; i < 2; i++) {
            memcpy(out.rom[i], ch_[i].info.rom, 8);
            out.valid[i] = ch_[i].info.hasAddress ? 1 : 0;
        }
        settings().setSensorAddrs(out);
    }

    for (uint8_t i = 0; i < 2; i++) {
        Channel& c = ch_[i];

        if (!c.info.hasAddress) continue;   // устройств на шине нет

        // Ищем сохранённый адрес среди найденных.
        bool present = false;
        for (uint8_t f = 0; f < foundCount && f < 8; f++) {
            DeviceAddress addr;
            if (!sensors_.getAddress(addr, f)) continue;
            if (romEqual(addr, c.info.rom)) { present = true; break; }
        }

        if (present) {
            if (!c.info.online) {
                logPrint(tlog::LVL_INFO, "Sensor %u reappeared on the bus", (unsigned)i);
            }
            c.info.online    = true;
            c.info.state     = SENSOR_ONLINE;
            c.info.failCount = 0;
            applyResolution(i);
        } else {
            if (c.info.online) {
                logPrint(tlog::LVL_WARN, "Sensor %u disappeared from the bus", (unsigned)i);
            }
            c.info.online = false;
            c.info.state  = SENSOR_LOST;
        }
    }
}

// ---------------------------------------------------------------------------
//  Основной тик
// ---------------------------------------------------------------------------
void TemperatureSensors::tick(uint32_t nowMs) {
    // 1) Чтение накопленных результатов (как в оригинале — чтение идёт первым).
    for (uint8_t i = 0; i < 2; i++) {
        readChannel(i, nowMs);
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

            logPrint(tlog::LVL_INFO,
                     "Filters settled (sensor %u, delta %.4f C).", 
                     (unsigned)i, (double)fabsf(s.filtered - s.raw));
            skipFilters_ = false;
            break;
        }
    }

    // 3) Запуск нового преобразования, если предыдущее завершено.
    //    [ORIGINAL] sensors.setWaitForConversion(false);
    //            sensors.requestTemperatures();
    //            sensors.setWaitForConversion(true);
    if (!conversionPending_ || sensors_.isConversionComplete()) {
        sensors_.setWaitForConversion(false);
        sensors_.requestTemperatures();
        sensors_.setWaitForConversion(true);
        conversionPending_ = true;
        conversionStartMs_  = nowMs;
    } else if ((uint32_t)(nowMs - conversionStartMs_) > (TH_DS18B20_CONVERSION_MS * 3)) {
        // Преобразование «зависло» — перезапускаем без опасений.
        conversionPending_ = false;
    }

    // 4) Периодический перескан шины (только если есть проблемы с датчиками).
    bool needRescan = false;
    for (uint8_t i = 0; i < 2; i++) {
        if (!ch_[i].info.hasAddress || !ch_[i].info.online) { needRescan = true; break; }
    }
    if (needRescan && (int32_t)(nowMs - rescanDueMs_) >= 0) {
        rescan(nowMs);
        rescanDueMs_ = nowMs + TH_SENSOR_RESCAN_MS;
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
