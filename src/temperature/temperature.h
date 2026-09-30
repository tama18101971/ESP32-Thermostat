/**
 * temperature.h — работа с двумя DS18B20 по ROM-адресам.
 *
 * Отличия от оригинального Arduino-скетча (сознательные, требуются спецификацией):
 *   1) Датчики идентифицируются ПО ROM-АДРЕСУ, а не по порядку обнаружения.
 *      Порядок discovery нестабилен между перезагрузками, адрес — стабилен.
 *   2) После потери датчика выполняется повторный поиск: датчик может вернуться.
 *      В оригинале dallas0/dallas1 навсегда становились false.
 *   3) Добавлена валидация значения (диапазон DS18B20) поверх проверки -127.
 *   4) Преобразование запускается неблокирующе, как и в оригинале, но
 *      запрос не отправляется повторно, пока предыдущее не завершено.
 *
 * ПОВЕДЕНИЕ, КОТОРОЕ СОХРАНЕНО:
 *   * чтение температуры и запуск преобразования — раз в секунду;
 *   * сначала ЧТЕНИЕ накопленного результата, потом ЗАПРОС нового
 *     (как в оригинале: getTempC(...) -> requestTemperatures());
 *   * проверка ровно на DEVICE_DISCONNECTED_C (-127).
 */
#ifndef TH_TEMPERATURE_H
#define TH_TEMPERATURE_H

#include <Arduino.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include "../filters/filters.h"
#include "config.h"

namespace th {

enum SensorState : uint8_t {
    SENSOR_UNUSED = 0,   // адрес не назначен
    SENSOR_ONLINE = 1,   // адрес есть, чтения идут
    SENSOR_LOST   = 2    // адрес есть, но чтения не удаются
};

struct SensorInfo {
    uint8_t  rom[8]        = {0};
    bool     hasAddress    = false;
    bool     online        = false;
    bool     lastReadValid = false;
    float    temperature   = 0.0f;   // последнее валидное значение
    float    raw           = 0.0f;   // последнее нефильтрованное значение
    float    median        = 0.0f;   // выход Median3
    float    filtered      = 0.0f;   // выход Kalman
    uint8_t  resolution    = 0;
    uint8_t  failCount     = 0;
    uint8_t  state         = SENSOR_UNUSED;
    uint32_t lastOkMs      = 0;
};

class TemperatureSensors {
public:
    /** Конструктор: OneWire на заданном пине, шина DallasTemperature. */
    TemperatureSensors();

    /** Инициализация шины, подстановка сохранённых ROM-адресов,
     *  первичное назначение адресов и обнаружение. */
    bool begin(uint32_t nowMs);

    /** Неблокирующее обслуживание. Вызывается каждый тик TH_TICK_SENSOR_MS. */
    void tick(uint32_t nowMs);

    // --- состояние каналов ---
    const SensorInfo& info(uint8_t idx) const { return ch_[idx & 1].info; }
    bool  channelOnline(uint8_t idx) const { return ch_[idx & 1].info.online; }
    uint8_t onlineCount() const;
    bool  anyOnline() const { return onlineCount() > 0; }
    bool  allOnline() const { return onlineCount() == 2; }

    /** Обновлено ли значение канала на этом тике. */
    bool  hasFreshValue(uint8_t idx) const { return ch_[idx & 1].hasValue_; }

    /** Значение канала с учётом оригинальной логики skip_filters:
     *  пока фильтры не стабилизировались — возвращается «сырое» значение. */
    float workingValue(uint8_t idx) const {
        const SensorInfo& s = ch_[idx & 1].info;
        if (!s.online) return 0.0f;
        return skipFilters_ ? s.raw : s.filtered;
    }

    /** Сколько успешных чтений подряд прошло у канала (для восстановления). */
    uint16_t successStreak(uint8_t idx) const { return ch_[idx & 1].successStreak_; }

    /** Сбросить счётчик успешных чтений (при входе в восстановление). */
    void resetSuccessStreak(uint8_t idx) { ch_[idx & 1].successStreak_ = 0; }

    /** Сбросить цепочку фильтров канала (Median3+Kalman) в нулевое состояние.
     *  Используется при восстановлении датчика, чтобы фильтры не выдавали
     *  переходный выброс накопленного ранее состояния. */
    void resetChannelFilters(uint8_t idx) { chain_[idx & 1].reset(); }

    /** Обнулить счётчики отказов канала (после успешного переподключения). */
    void clearFailures(uint8_t idx) { ch_[idx & 1].info.failCount = 0; }

    /** Сбросить флаг пропуска фильтров (после восстановления / рестарта). */
    void setSkipFilters(bool v) { skipFilters_ = v; }
    bool skipFilters() const { return skipFilters_; }

    /** Есть ли результат хотя бы у одного датчика. */
    bool anyValidValue() const { return ch_[0].info.lastReadValid || ch_[1].info.lastReadValid; }

    void romToString(uint8_t idx, char* out, size_t outLen) const;

    /** Принудительный пересканировать шину (вызывается из recovery). */
    void requestRescan() { rescanDueMs_ = 0; }

    uint32_t lastRescanMs() const { return lastRescanMs_; }
    // [A-L12] Два счётчика вместо одного: повреждение данных (CRC, значение
    // вне диапазона) и обрыв/отсутствие ответа — разные неисправности.
    uint32_t crcErrors()  const { return crcErrors_; }
    uint32_t busErrors()  const { return busErrors_; }
    // [8.3 п.4] Перезапуски датчика (85 °C вне стартового окна) — третья
    // неисправность, ранее не учитывалась ни в одном счётчике и была
    // невидима в диагностике.
    uint32_t powerOnResets() const { return powerOnResets_; }

private:
    void readChannel(uint8_t idx, uint32_t nowMs);
    void handleFailure(uint8_t idx, uint32_t nowMs);
    void rescan(uint32_t nowMs);
    void applyResolution(uint8_t idx);
    /** [A-M4] Назначить свободным каналам свободные устройства с шины. */
    bool assignAddresses(uint8_t foundCount);
    static bool romEqual(const uint8_t* a, const uint8_t* b);
    static void printRomHex(const uint8_t* rom, char* out, size_t outLen);

    struct Channel {
        SensorInfo info;
        bool       hasValue_       = false;   // значение прочитано в этом тике
        // [8.3 п.3] Найден на шине (ответил на ROM-search), но ещё не
        // подтверждён полным чтением scratchpad. Присутствие не доказывает
        // читаемость: раньше rescan() по одному presence поднимал online и
        // обнулял failCount, и канал, отвечающий но не отдающий данные,
        // мигал ONLINE/LOST каждые TH_SENSOR_RESCAN_MS.
        bool       presentOnBus_   = false;
        uint16_t   successStreak_  = 0;
    };

    OneWire          oneWire_;
    DallasTemperature sensors_;
    // [ORIGINAL] GMedian3 medianFilter0/1 + GKalman kalmanFilter0/1.
    // Цепочка Median3 -> Kalman на каждый канал, как в оригинале.
    FilterChain      chain_[2];
    Channel          ch_[2];

    bool      skipFilters_ = true;      // [ORIGINAL] boolean skip_filters = true;
    uint32_t  rescanDueMs_ = 0;
    uint32_t  lastRescanMs_ = 0;
    uint32_t  crcErrors_   = 0;
    uint32_t  busErrors_   = 0;   // [A-L12] обрыв шины / нет ответа
    // [8.3 п.4] Сколько раз датчик отдал 85 °C ВНЕ стартового окна, то есть
    // перезапустился (просадка питания). Отдельный счётчик: по OPEN_ISSUES §8.4
    // это третья неисправность, не crcErrors и не busErrors.
    uint32_t  powerOnResets_ = 0;
    bool      conversionPending_ = false;
    uint32_t  conversionStartMs_ = 0;
    // [8.3 п.4] Момент закрытия окна отбраковки стартового 85 °C. Задаётся
    // один раз в begin(); раньше границу считали от conversionStartMs_,
    // которую tick() перезаписывает каждый тик, и окно не закрывалось никогда.
    uint32_t  powerOnWindowEndMs_ = 0;
};

TemperatureSensors& sensors();

} // namespace th

#endif // TH_TEMPERATURE_H
