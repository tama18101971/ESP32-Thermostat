/**
 * mqtt/mqtt.h — менеджер MQTT: подключение, подписки, публикации, события.
 *
 * МЕСТО В АРХИТЕКТУРЕ. Модуль — часть LEVEL 2 (интерфейс), как web: он НЕ влияет
 * на Thermostat Core. Управление реле не зависит от MQTT ни при каких условиях.
 * Вызывается из main.cpp отдельным этапом s_loopStage ПОСЛЕ web::loop():
 *   * begin() — после web::begin();
 *   * tick(now) — каждый проход петли.
 *
 * ГЛАВНЫЙ ИНВАРИАНТ: при пустом host (значение по умолчанию) MQTT ВЫКЛЮЧЕН —
 * ни одной попытки соединения, ни одной аллокации. Поведение прошивки без
 * настройки байт-в-байт прежнее.
 *
 * КОМАНДЫ ИЗ MQTT НЕ ПРИМЕНЯЮТСЯ В КОЛБЭКЕ. onMessageAdvanced вызывается из
 * client.loop() внутри tick(), то есть в потоке loop(). Колбэк только разбирает
 * (чистый парсер mqtt_cmd.h) и кладёт команду в общую очередь (command_queue.h);
 * применяет её web::serviceCommands() на следующем проходе. Подтверждение —
 * публикация ФАКТИЧЕСКОГО состояния из снимка, а не эхо принятого значения.
 *
 * Блокировка петли ограничена: одна попытка connect на проход по backoff, все
 * операции lwmqtt с таймаутом TH_MQTT_OP_TIMEOUT_MS, единственная штатная пауза —
 * TH_MQTT_POST_LOOP_DELAY_MS после client.loop() (рекомендация библиотеки для
 * ESP8266). Watchdog 15 с и порог отчёта 3 с не задеваются.
 */
#ifndef TH_MQTT_MQTT_H
#define TH_MQTT_MQTT_H

#include <stdint.h>
#include "config.h"
// ha::Ev / ha::EventSpec — словарь событий, используемый в сигнатуре emitEvent.
#include "mqtt/ha_discovery.h"

namespace th {
namespace mqtt {

/** Состояние канала связи. Используется диагностикой и UI. */
enum class Link : uint8_t {
    kOff = 0,      ///< MQTT выключен (host пуст или TH_MQTT_USE=0)
    kIdle,         ///< ждём сеть или паузу backoff перед попыткой
    kConnecting,   ///< попытка соединения выполняется/запланирована
    kOnline        ///< CONNACK получен, подписки и discovery выполнены
};

class MqttManager {
public:
    /** Подготовка. Идемпотентно. Ничего не аллоцирует, пока MQTT выключен. */
    void begin();

    /** Обслуживание. Вызывается каждый проход loop(). */
    void tick(uint32_t nowMs);

    /** Применить изменённые реквизиты (после PUT /api/mqtt).
     *
     *  Явный вызов, а не сравнение настроек на каждом проходе: менять реквизиты
     *  может только один путь — kApplyMqtt в web::serviceCommands(), и он же
     *  зовёт этот метод. Так у «когда переподключаться» один источник истины. */
    void reconfigure();

    // --- состояние для диагностики/UI ---
    bool        configured() const;   ///< enabled И задан host
    bool        connected()  const;   ///< канал онлайн
    const char* stateName()  const;
    uint32_t    droppedMessages() const;
    uint32_t    publishedCount()  const;
    uint32_t    reconnectCount()  const { return reconnectCount_; }
    /** Устройство, к которому привязаны топики (для /api/status). */
    const char* deviceId()   const { return deviceId_; }

    /** Обработчик входящего сообщения. Вызывается ТОЛЬКО из client.loop()
     *  (то есть в потоке loop()). Публичный, чтобы свободная функция-колбэк
     *  библиотеки могла его вызвать без friend-объявления MQTTClient. */
    void handleIncoming(const char* topic, const char* payload, int len);

private:
    // begin()/tick() — единственные точки, меняющие состояние менеджера.
    void ensureClient();
    void closeClient();
    bool tryConnect(uint32_t nowMs);
    void onConnected(uint32_t nowMs);
    void publishDiscovery();
    void publishAllStates();
    void publishDiff(uint32_t nowMs);
    bool publishAvailability(const char* payload);
    /// Ворота ручной уставки: <root>/setpoint/available, online/offline. Пока
    /// расписание включено — number.setpoint в HA недоступен (задание всё равно
    /// не влияло бы на реле). Retained, чтобы HA видел состояние сразу.
    void publishSetpointGate(bool scheduleEnabled);
    /** Опубликовать (или поставить в кольцо) событие из единого словаря
     *  ha::eventTable. uptimeSeconds передаётся вызывающим, чтобы не снимать
     *  второй StatusSnapshot внутри (вызывающий его уже имеет). */
    void emitEvent(ha::Ev type, uint32_t uptimeSeconds, const char* reason = nullptr);
    void flushEvents();
    void buildTopics();

    Link     link_            = Link::kOff;
    bool     clientReady_     = false;
    bool     discoveryDone_   = false;
    /// Событие boot шлётся ОДИН раз за загрузку — на первом успешном connect
    /// (раньше устройство опубликовать ничего не может).
    bool     bootEventSent_   = false;
    /// Availability "online" ПОДТВЕРЖДЕНА публикацией. Пока false — повторяем в
    /// publishDiff: на ESP8266 залп discovery просаживает кучу, и первая
    /// попытка молча теряется, оставляя устройство «offline» в HA.
    bool     availSent_       = false;
    uint32_t nextAttemptMs_   = 0;
    uint32_t backoffMs_       = 0;
    uint32_t lastTelemetryMs_ = 0;
    uint32_t lastDiffMs_      = 0;
    bool acceptingCommands_ = false;
    uint32_t subGraceUntilMs_ = 0;
    uint32_t reconnectCount_  = 0;

    char deviceId_[12] = {0};   ///< "th_" + 8 hex
    char root_[24]     = {0};   ///< "th/<deviceId>"
    char avail_[40]    = {0};   ///< "<root>/availability"

    // Кольцо событий на время недоступности брокера (в Flash не пишутся).
    // Хранятся ПОЛЯ, а не готовая строка: 8 копий JSON по ~110 байт — это 880 Б
    // статики, а на ESP8266 DRAM на счету. Строка собирается при отправке.
    struct Event {
        const char* type;    // строковый литерал (flash), не копируется
        const char* sev;
        const char* reason;  // причина перезагрузки — только у boot, иначе nullptr
        uint32_t    uptime;
        uint32_t    seq;
    };
    Event    events_[TH_MQTT_EVENT_RING];
    uint8_t  evHead_ = 0;
    uint8_t  evTail_ = 0;

    // Последнее опубликованное состояние — для diff-публикации и детекции
    // переходов (события). Отдельная структура, а не StatusSnapshot: сравнивать
    // 60 полей снимка незачем, публикуются не все.
    struct Prev {
        bool     valid = false;
        float    temp = 0, s0 = 0, s1 = 0, setpoint = 0, activeSetpoint = 0;
        // Валидность показаний: невалидное публикуется ПУСТЫМ payload (HA → unknown),
        // а не «0.00», иначе датчик без показаний выглядит как реальный 0 °C.
        bool     tempValid = false, s0Valid = false, s1Valid = false;
        uint8_t  mode = 0xFF;
        bool     relay = false, autoMode = false, scheduleEnabled = false;
        uint8_t  scheduleState = 0xFF;
        bool     s0Online = false, s1Online = false;
        bool     latchNoData = false, clockValid = false, backup = false;
        uint32_t stuckTrips = 0;
        bool     netConnected = false;
    } prev_;
};

MqttManager& mqtt();

} // namespace mqtt
} // namespace th

#endif // TH_MQTT_MQTT_H
