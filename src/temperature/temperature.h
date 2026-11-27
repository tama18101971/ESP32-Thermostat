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
#include "sensor_pool.h"

namespace th {

enum SensorState : uint8_t {
    SENSOR_UNUSED = 0,   // адрес не назначен
    SENSOR_ONLINE = 1,   // адрес есть, чтения идут
    SENSOR_LOST   = 2    // адрес есть, но чтения не удаются
};

struct SensorInfo {
    uint8_t  rom[8]        = {0};
    // [PLAN_SENSOR_HOTSWAP] Канал считается занятым не «есть ли адрес», а
    // ссылкой на слот реестра: освобождение канала и есть сброс этого флага.
    // Истина источника — sp::State::slotOf; это поле держится с ним синхронно
    // и существует для веба/API, которые ничего не знают о реестре.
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
    void resetChannelFilters(uint8_t idx) {
        ch_[idx & 1].needsSeed_ = true;
        chain_[idx & 1].reset();
    }

    /** Посев цепочки фильтров канала ПЕРВЫМ настоящим замером. Разница с
     *  resetChannelFilters() принципиальна: сброс обнуляет оценку, и регулятор
     *  десятки секунд работает по значениям, которых физически не было, а
     *  посев начинает с истины. Вызывается автоматически на первом успешном
     *  чтении канала, помеченного needsSeed_. */
    void seedChannelFilters(uint8_t idx, float value) {
        chain_[idx & 1].seed(value);
        ch_[idx & 1].needsSeed_ = false;
    }

    /** Обнулить счётчики отказов канала (после успешного переподключения). */
    void clearFailures(uint8_t idx) {
        ch_[idx & 1].info.failCount = 0;
        ch_[idx & 1].lossCounted_   = false;
    }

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
    uint32_t outOfRangeErrors() const {
        return outOfRangeErrors_[0] + outOfRangeErrors_[1];
    }
    uint32_t lossEvents()   const { return lossEvents_[0] + lossEvents_[1]; }
    uint32_t readGlitches() const { return readGlitches_; }
    // То же число недопустимых температур по каналу. DallasTemperature не
    // сообщает отдельно CRC failure и отсутствие ответа, поэтому не называем
    // этот счётчик CRC-ошибками.
    uint32_t outOfRangeErrors(uint8_t idx) const {
        return (idx & 1) ? outOfRangeErrors_[1] : outOfRangeErrors_[0];
    }
    uint32_t lossEvents(uint8_t idx) const {
        return (idx & 1) ? lossEvents_[1] : lossEvents_[0];
    }
    // [8.3 п.4] Перезапуски датчика (85 °C вне стартового окна) — третья
    // неисправность, ранее не учитывалась ни в одном счётчике и была
    // невидима в диагностике.
    uint32_t powerOnResets() const { return powerOnResets_; }

    // --- [PLAN_SENSOR_HOTSWAP] наблюдаемость реестра ---
    /** Слот реестра, который занимает канал, либо -1. */
    int8_t  channelSlot(uint8_t idx) const { return ch_[idx & 1].slotOf_; }
    /** Сколько ресканов подряд канал не виден на шине (0 = только что был). */
    uint8_t absentScans(uint8_t idx) const { return ch_[idx & 1].absentScans_; }
    /** Сколько адресов помнит реестр. */
    uint8_t knownSlots() const;
    /** Сколько раз канал освобождался и перепривязывался заново. */
    uint32_t rebinds() const { return rebinds_; }
    /** [PLAN_SENSOR_HOTSWAP, R7] Сколько адресов вытеснено из реестра, чтобы
     *  освободить место новому датчику. Ненулевое значение — признак того, что
     *  реестр переполнялся, то есть менялось больше двух партий датчиков. */
    uint32_t registryEvictions() const { return registryEvictions_; }

    /** [PLAN_SENSOR_HOTSWAP, S5] Кого канал получил при ПОСЛЕДНЕЙ
     *  перепривязке, либо -1 если перепривязок не было. Ядру регулятора нужно
     *  знать, КАКОЙ канал поменялся: сбрасывать расхождение и детектор
     *  залипания надо по индексу, а не всем сразу — иначе зря теряется
     *  наблюдение за вторым датчиком, который не трогали. */
    int8_t  lastReboundChannel() const { return lastReboundChannel_; }
    /** Сбросить флаг после того, как ядро сбросило свои состояния. Иначе тот
     *  же канал опрашивался бы заново на каждом тике. */
    void clearLastReboundChannel() { lastReboundChannel_ = -1; }

private:
    void readChannel(uint8_t idx, uint32_t nowMs);
    void handleFailure(uint8_t idx, uint32_t nowMs);
    void rescan(uint32_t nowMs);
    void applyResolution(uint8_t idx);
    /** [A-M4] Назначить свободным каналам свободные устройства с шины. */
    bool assignAddresses(uint8_t foundCount);
    /** [PLAN_SENSOR_HOTSWAP] Собрать адреса шины в массив по 8 байт без
     *  пропусков (так их ждёт sp::step) и вернуть их количество.
     *  Не const: DallasTemperature::getAddress() не объявлен const, хотя по
     *  смыслу не меняет состояние — читается только таблица адресов. */
    uint8_t collectBus(uint8_t* out, uint8_t maxCount);
    /** [PLAN_SENSOR_HOTSWAP] Применить решение реестра к каналу: занять,
     *  освободить или ничего не менять. Единственное место, где меняются
     *  slotOf_ и зеркальные поля SensorInfo. */
    void applyPoolAction(uint8_t idx, sp::Action act, uint32_t nowMs);
    /** [PLAN_SENSOR_HOTSWAP] Перенести реестр в NVS (отложенно, см. R5). */
    void storeRegistry(uint32_t nowMs, bool immediate);
    static bool romEqual(const uint8_t* a, const uint8_t* b);
    static void printRomHex(const uint8_t* rom, char* out, size_t outLen);

    struct Channel {
        SensorInfo info;
        bool       hasValue_       = false;   // значение прочитано в этом тике
        // [PLAN_SENSOR_HOTSWAP] Слот реестра, который занимает канал.
        // -1 = канал свободен, и это единственное, что означает свободу.
        int8_t     slotOf_         = -1;
        uint8_t    absentScans_    = 0;
        // [8.3 п.3] Найден на шине (ответил на ROM-search), но ещё не
        // подтверждён полным чтением scratchpad. Присутствие не доказывает
        // читаемость: раньше rescan() по одному presence поднимал online и
        // обнулял failCount, и канал, отвечающий но не отдающий данные,
        // мигал ONLINE/LOST каждые TH_SENSOR_RESCAN_MS.
        bool       presentOnBus_   = false;
        // [PLAN_SENSOR_HOTSWAP] Цепочка фильтров ждёт первого замера, чтобы
        // посеяться настоящим значением, а не разгоняться от нуля.
        bool       needsSeed_     = true;
        uint16_t   successStreak_  = 0;
        // [A-L12] Событие потери канала уже засчитано в lossEvents_ и не
        // засчитывается повторно, пока канал не прочитается успешно (тогда
        // флаг снимается и следующая потеря снова считается событием).
        bool       lossCounted_    = false;
        // 85 C вне startup window подтверждается тремя чтениями подряд;
        // после подтверждения это допустимая температура DS18B20.
        uint8_t    powerOn85Streak_ = 0;
        bool       powerOn85Confirmed_ = false;
    };

    OneWire          oneWire_;
    DallasTemperature sensors_;
    // [ORIGINAL] GMedian3 medianFilter0/1 + GKalman kalmanFilter0/1.
    // Цепочка Median3 -> Kalman на каждый канал, как в оригинале.
    FilterChain      chain_[2];
    Channel          ch_[2];

    // [PLAN_SENSOR_HOTSWAP] Реестр известных адресов. ИСТОЧНИК ИСТИНЫ для
    // «какой датчик в каком канале»: ch_[i].slotOf_ и ch_[i].absentScans_
    // обязаны совпадать с этим состоянием, а rom/hasAddress в SensorInfo —
    // зеркала для API и веба, которые о реестре ничего не знают.
    sp::State        pool_{};

    bool      skipFilters_ = true;      // [ORIGINAL] boolean skip_filters = true;
    uint32_t  rescanDueMs_ = 0;
    uint32_t  lastRescanMs_ = 0;
    uint32_t  outOfRangeErrors_[2] = {0, 0};
    // [A-L12] ОБРЫВ — это СОБЫТИЕ потери канала, а не каждое неудачное чтение.
    // Дебаунс потери (TH_SENSOR_FAIL_THRESHOLD неудачных чтений) давал на один
    // физический обрыв шины «обрыв: 3» на канал (то есть 6 при двух датчиках),
    // и число замирало — счётчик читался как «сколько раз рвалось», хотя был
    // «сколько чтений не удалось до объявления потери». Теперь потеря
    // засчитывается ОДИН раз на переход online -> lost, по каналу.
    uint32_t  lossEvents_[2] = {0, 0};
    // Одиночные неудачные чтения, которые канал пережил (восстановился, не
    // дойдя до порога потери). Отдельно от lossEvents_: смешивать глитч и
    // подтверждённый обрыв значило бы вернуть ту же неоднозначность.
    uint32_t  readGlitches_ = 0;
    // [8.3 п.4] Сколько раз датчик отдал 85 °C ВНЕ стартового окна, то есть
    // перезапустился (просадка питания). Отдельный счётчик: по OPEN_ISSUES §8.4
    // это третья неисправность, не outOfRangeErrors и не lossEvents.
    uint32_t  powerOnResets_ = 0;
    bool      conversionPending_ = false;
    uint32_t  conversionStartMs_ = 0;
    // [PLAN_SENSOR_HOTSWAP, S6] Окно отбраковки стартового 85 °C стало
    // ПОКАнальным. Раньше оно было одно на всё устройство и задавалось в
    // begin(); для датчика, назначенного через минуту после старта, оно давно
    // закрывалось — и первый его замер 85 °C принимался как показание. Теперь
    // окно открывается заново в момент назначения адреса каналу.
    uint32_t  powerOnWindowEndMs_[2] = {0, 0};
    // [PLAN_SENSOR_HOTSWAP] Счётчик перепривязок: столько раз канал менял
    // датчика. Виден в диагностике, потому что иначе замена датчика выглядит
    // снаружи так же, как обычная потеря связи.
    uint32_t  rebinds_ = 0;
    // [PLAN_SENSOR_HOTSWAP, R7] Счётчик вытеснений из реестра.
    uint32_t  registryEvictions_ = 0;
    // [PLAN_SENSOR_HOTSWAP, S5] Канал последней перепривязки, -1 = не было.
    // Читает ядро регулятора, чтобы сбросить ровно его состояния.
    int8_t    lastReboundChannel_ = -1;
};

TemperatureSensors& sensors();

} // namespace th

#endif // TH_TEMPERATURE_H
