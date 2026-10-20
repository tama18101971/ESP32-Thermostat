/**
 * mqtt.cpp — реализация менеджера MQTT (см. mqtt.h).
 *
 * Модуль целиком компилируется в пустышку при TH_MQTT_USE=0: тогда библиотека
 * 256dpi/MQTT не линкуется вовсе (единственное включение — здесь), и настройка
 * сборки «без MQTT» действительно убирает MQTT из образа, а не только
 * выключает его поведением.
 */
#include "mqtt.h"
// config.h ОБЯЗАН идти ДО #if TH_MQTT_USE: без него макрос не определён, и
// препроцессор считает его нулём — тогда исключалась бы РЕАЛЬНАЯ реализация, а
// собиралась пустышка, и «MQTT работает» было бы ложью без единой ошибки сборки.
#include "config.h"

#if TH_MQTT_USE

#include <Arduino.h>
#include <WiFiClient.h>
#include <MQTT.h>

#include "log.h"
#include "settings/settings.h"
#include "thermostat/api.h"
#include "clock/clock.h"
// scheduleStateName(): единый источник имён состояния расписания с HTTP/UI —
// второй switch здесь разъехался бы с ними.
#include "schedule/schedule.h"
#include "web/command_queue.h"
#include "port/board.h"
#include "port/sys.h"

#include "mqtt/ha_discovery.h"
#include "mqtt/mqtt_cmd.h"

namespace th {
namespace mqtt {

// Колбэк библиотеки: свободная функция, чтобы не тянуть MQTTClient в заголовок.
static void onMessageThunk(MQTTClient*, char topic[], char bytes[], int length);

namespace {

MQTTClient*   s_client = nullptr;
WiFiClient*   s_net    = nullptr;

// Счётчик УСПЕШНЫХ публикаций: диагностика (/api/mqtt "published") и seq событий.
// Живёт файлом, а не полем класса, потому что увеличивается в pubRaw() —
// свободной функции публикации.
uint32_t s_pubCount = 0;

// Публикация одной строки в топик. Возвращает результат библиотеки.
bool pubRaw(const char* topic, const char* payload, bool retained) {
    if (!s_client) return false;
    if (!s_client->publish(topic, payload, retained, 0)) return false;
    s_pubCount++;
    return true;
}

// Общая точка публикации: при низкой куче писатели обязаны молчать (AUD-030).
bool pubGuarded(const char* topic, const char* payload, bool retained) {
    if (port::heapLow()) return false;
    return pubRaw(topic, payload, retained);
}

const char* onOff(bool v) { return v ? "ON" : "OFF"; }

} // namespace

// ---------------------------------------------------------------------------
//  begin / tick
// ---------------------------------------------------------------------------
void MqttManager::begin() {
    buildTopics();
    // Выключен (пустой host) — ни аллокации, ни попытки соединения.
    // Клиент библиотеки создаётся НЕ здесь, а в tick(), когда сеть уже поднята:
    // на старте куча ESP8266 ещё не отдана Wi-Fi, и разовое выделение буферов
    // (~400 Б) лучше отложить до момента, когда MQTT действительно нужен.
    link_ = configured() ? Link::kIdle : Link::kOff;
}

void MqttManager::tick(uint32_t nowMs) {
    if (!configured()) {
        // Реквизиты могли быть стёрты через UI — гасим канал, если он был.
        if (link_ != Link::kOff) {
            closeClient();
            link_ = Link::kOff;
        }
        return;
    }

    if (!api().networkConnected()) {
        // Сети нет — держим канал закрытым и ждём; backoff не тратим впустую.
        if (link_ == Link::kOnline || link_ == Link::kConnecting) closeClient();
        link_ = Link::kIdle;
        return;
    }

    ensureClient();
    if (!clientReady_) { link_ = Link::kIdle; return; }

    MQTTClient* c = s_client;

    if (c->connected()) {
        link_ = Link::kOnline;
        c->loop();                      // приём входящих (колбэк) + keep-alive
        // Документированная рекомендация библиотеки для ESP8266: короткая пауза
        // после цикла даёт Wi-Fi стеку обслужить радио. Watchdog-safe (10 мс).
        // Только когда канал РЕАЛЬНО онлайн: при недоступном брокере петля
        // обязана крутиться с полной скоростью.
        delay(TH_MQTT_POST_LOOP_DELAY_MS);
        flushEvents();
        publishDiff(nowMs);
    } else {
        if (link_ == Link::kOnline) {
            // Соединение оборвалось: LWT отправит offline, мы планируем повтор.
            LOG_W("MQTT", "connection lost, reconnect in %u ms",
                  (unsigned)backoffMs_);
            link_ = Link::kIdle;
            discoveryDone_ = false;
        }
        if ((int32_t)(nowMs - nextAttemptMs_) >= 0) {
            tryConnect(nowMs);
        }
    }
}

// ---------------------------------------------------------------------------
//  Подключение
// ---------------------------------------------------------------------------
void MqttManager::ensureClient() {
    if (clientReady_) return;
    // Не создаём клиента при низкой куче: буферы read+write (~385 Б) на ESP8266
    // стоят дорого. Повтор — на следующем проходе, когда куча восстановится.
    if (port::heapLow()) return;

    if (!s_net)    s_net    = new WiFiClient();
    if (!s_client) s_client = new MQTTClient(TH_MQTT_READ_BUF, TH_MQTT_WRITE_BUF);
    if (!s_net || !s_client) return;

    s_client->begin(*s_net);
    // Хост задаётся ОДИН раз на жизненный цикл клиента, а не на каждую попытку:
    // setHost() дублирует строку в куче, и при недоступном брокере повторы
    // давали бы постоянный heap-хлам. Смена реквизитов пересоздаёт клиента
    // (reconfigure() -> clientReady_ = false -> ensureClient()).
    s_client->setHost(settings().mqtt().host, settings().mqtt().port);
    // LWT: брокер сам объявит offline, если устройство пропадёт (обесточивание,
    // обрыв Wi-Fi). Retained — чтобы HA увидел offline и без подписки на момент
    // отключения. Ставится ДО connect() (требование библиотеки).
    s_client->setWill(avail_, "offline", true, 0);
    // Входящее сверх read-буфера отбрасывается со счётчиком, а не рвёт канал.
    s_client->dropOverflow(true);
    // Колбэк без String-аллокаций (ESP8266): сырой char[].
    s_client->onMessageAdvanced(onMessageThunk);

    clientReady_ = true;
    backoffMs_   = TH_MQTT_BACKOFF_MIN_MS;
    LOG_I("MQTT", "client ready: host=%s port=%u id=%s",
          settings().mqtt().host, (unsigned)settings().mqtt().port, deviceId_);
}

void MqttManager::closeClient() {
    if (s_client && s_client->connected()) {
        // [RA-011, аудит 20.10.2026] Штатное отключение отменяет LWT по
        // спецификации MQTT (will публикуется только при НЕштатном обрыве),
        // поэтому перед disconnect() объявляем offline сами. Иначе retained
        // availability остаётся «online», и HA держит устройство доступным с
        // устаревшими значениями — воспроизведено: retained «online» у платы
        // th_3c0f02a3, у которой MQTT выключен с 18.10, а HA показывал её
        // показания того дня как текущие.
        publishAvailability("offline");
        s_client->disconnect();
    }
    clientReady_   = false;
    discoveryDone_ = false;
    availSent_     = false;
}

void MqttManager::reconfigure() {
    if (s_client && s_client->connected()) {
        publishAvailability("offline");   // [RA-011] см. closeClient()
        s_client->disconnect();
    }
    clientReady_   = false;
    discoveryDone_ = false;
    availSent_     = false;
    prev_.valid    = false;      // следующая публикация — полная
    backoffMs_     = TH_MQTT_BACKOFF_MIN_MS;
    nextAttemptMs_ = 0;
    link_          = configured() ? Link::kIdle : Link::kOff;
    if (configured()) begin();   // пересоздать клиента с новыми реквизитами
    LOG_I("MQTT", "configuration applied (enabled=%d host=%s)",
          (int)configured(), settings().mqtt().host);
}

bool MqttManager::tryConnect(uint32_t nowMs) {
    link_ = Link::kConnecting;

    const MqttSettings& m = settings().mqtt();
    s_client->setOptions(TH_MQTT_KEEPALIVE_S, true, TH_MQTT_OP_TIMEOUT_MS);
    // Ограничиваем и TCP-соединение (DNS+connect): таймаут lwmqtt покрывает
    // только рукопожатие MQTT, а не установку сокета. ВНИМАНИЕ: connect() —
    // блокирующий вызов, и при недоступном брокере ТОЛЬКО ЭТОТ проход петли
    // стоит до TH_MQTT_OP_TIMEOUT_MS (1 с). Полной скорости петли в проходах
    // между попытками это не мешает: попытки разведены backoff (1→60 с).
    s_net->setTimeout(TH_MQTT_OP_TIMEOUT_MS);

    bool ok;
    if (m.user[0]) ok = s_client->connect(deviceId_, m.user, m.password);
    else           ok = s_client->connect(deviceId_);

    if (!ok) {
        link_ = Link::kIdle;
        // Экспоненциальный backoff 1 → 60 с.
        nextAttemptMs_ = nowMs + backoffMs_;
        if (backoffMs_ < TH_MQTT_BACKOFF_MAX_MS) {
            backoffMs_ *= 2;
            if (backoffMs_ > TH_MQTT_BACKOFF_MAX_MS) backoffMs_ = TH_MQTT_BACKOFF_MAX_MS;
        }
        LOG_W("MQTT", "connect failed (err=%d), retry in %u ms",
              (int)s_client->lastError(), (unsigned)nextAttemptMs_ - nowMs);
        return false;
    }

    backoffMs_ = TH_MQTT_BACKOFF_MIN_MS;
    link_ = Link::kOnline;
    reconnectCount_++;
    onConnected(nowMs);
    return true;
}

void MqttManager::onConnected(uint32_t nowMs) {
    LOG_I("MQTT", "connected to %s:%u", settings().mqtt().host,
          (unsigned)settings().mqtt().port);

    // Подписки на командные топики. Топики строятся ТЕМИ ЖЕ функциями, что и
    // discovery-конфиг (ha::buildCommandTopicKey), поэтому подписка не может
    // разъехаться с cmd_t, обещанным HA. Список ровно тот, что обслуживает
    // handleIncoming(): лишние подписки — трафик и мусор в dropOverflow.
    char t[TH_MQTT_TOPIC_LEN];
    if (ha::buildCommandTopicKey(t, sizeof(t), root_, "setpoint"))         s_client->subscribe(t);
    if (ha::buildCommandTopicKey(t, sizeof(t), root_, "auto_mode"))        s_client->subscribe(t);
    if (ha::buildCommandTopicKey(t, sizeof(t), root_, "schedule_enabled")) s_client->subscribe(t);

    // Окно отбрасывания stale retained-команд: сразу после подписки брокер
    // отдаёт последнее retained-значение командного топика, и оно НЕ должно
    // примениться как новая команда (уставка/включатели идемпотентны, но
    // применять чужую старую команду нельзя).
    subGraceUntilMs_ = nowMs + TH_MQTT_SUB_GRACE_MS;

    discoveryDone_ = false;
    // Availability — ПЕРВОЙ, до тяжёлого залпа discovery. На ESP8266 залп
    // просаживает кучу ниже порога, и публикация «online» ПОСЛЕ него молча
    // терялась — устройство оставалось «offline» в HA, будучи онлайн (найдено
    // на стенде .109). Провал повторится в publishDiff по флагу availSent_.
    availSent_ = publishAvailability("online");
    publishDiscovery();       // если публикация не прошла — повторится в publishDiff
    publishAllStates();

    // Одноразовое событие boot: раньше устройства опубликовать нельзя, поэтому
    // «загрузка» объявляется на первом успешном подключении за эту загрузку.
    // Один снимок на оба события (путь редкий — подключение к брокеру).
    StatusSnapshot s;
    api().snapshot(s);
    if (!bootEventSent_) {
        bootEventSent_ = true;
        emitEvent(ha::Ev::kBoot, s.uptimeSeconds, port::sysResetReason());
    }
    emitEvent(ha::Ev::kMqttRestored, s.uptimeSeconds);
    flushEvents();
}

// ---------------------------------------------------------------------------
//  Discovery и состояния
// ---------------------------------------------------------------------------
void MqttManager::buildTopics() {
    uint8_t chip[4] = {0};
    port::boardChipId(chip);
    snprintf(deviceId_, sizeof(deviceId_), "th_%02x%02x%02x%02x",
             chip[0], chip[1], chip[2], chip[3]);
    snprintf(root_, sizeof(root_), "%s/%s", TH_MQTT_TOPIC_ROOT, deviceId_);
    snprintf(avail_, sizeof(avail_), "%s/availability", root_);
}

void MqttManager::publishDiscovery() {
    if (discoveryDone_) return;
    // Гейт по куче: discovery-залп (19 конфигов) — самая «дорогая» по времени
    // операция. При низкой куче откладываем и повторяем на следующем проходе.
    if (port::heapLow()) return;

    const MqttSettings& m = settings().mqtt();
    // Имя устройства УНИКАЛЬНО: суффикс — chip-id без префикса "th_". Иначе два
    // термостата приходят в HA как два «Thermostat», а их сущности получают
    // суффиксы _2/_3 (найдено на стенде с двумя платами). deviceId_ = "th_xxxx".
    char devName[24];
    snprintf(devName, sizeof(devName), "Thermostat %s", deviceId_ + 3);
    ha::DeviceInfo dev = { deviceId_, devName, TH_DEVICE_MODEL,
                           TH_FIRMWARE_VERSION, "Thermostat" };

    uint8_t n = 0;
    const ha::EntitySpec* table = ha::entities(n);

    char topic[TH_MQTT_TOPIC_LEN];
    // cfg — static (НЕ на стеке: цепочка loop→tick→publishDiscovery на ESP32
    // имеет запас, но общий буфер тут и исторически). Размер с запасом: самый
    // длинный конфиг — `event` (~503 Б на ESP32 и ~513 Б на ESP32-C3 из-за более
    // длинной строки модели). При 512 конфиг `event` на C3 НЕ ВЛЕЗАЛ, buildConfig
    // возвращал 0, и сущность молча пропадала (найдено на стенде .168).
    static char cfg[640];
    bool complete = true;
    for (uint8_t i = 0; i < n; i++) {
        const ha::EntitySpec& e = table[i];
        if (ha::buildConfigTopic(topic, sizeof(topic), m.prefix, dev, e) == 0) continue;
        const size_t len = ha::buildConfig(cfg, sizeof(cfg), dev, root_, avail_, e);
        if (len == 0) {
            LOG_W("MQTT", "discovery config too long for %s", e.key);
            continue;
        }
        // Retained + идемпотентно: повторная публикация не создаёт дублей в HA.
        // Публикация может НЕ пройти (куча/обрыв) — тогда залп НЕ считается
        // завершённым: publishDiff() повторит его на следующем проходе. Без
        // этого discovery оставался частичным до полного реконнекта (на стенде
        // .109 при первом подключении уцелел лишь один конфиг из 19).
        if (!pubGuarded(topic, cfg, true)) { complete = false; break; }
    }
    if (!complete) {
        LOG_W("MQTT", "discovery incomplete, will retry");
        return;
    }
    discoveryDone_ = true;
    LOG_I("MQTT", "discovery published (%u entities)", (unsigned)n);
}

bool MqttManager::publishAvailability(const char* payload) {
    return pubGuarded(avail_, payload, true);
}

void MqttManager::publishSetpointGate(bool scheduleEnabled) {
    char t[TH_MQTT_TOPIC_LEN];
    if (ha::buildGateTopic(t, sizeof(t), root_, "setpoint") == 0) return;
    // Расписание включено → ручная уставка не действует → сущность недоступна.
    pubGuarded(t, scheduleEnabled ? "offline" : "online", true);
}

void MqttManager::publishAllStates() {
    if (port::heapLow()) return;
    StatusSnapshot s;
    api().snapshot(s);

    char topic[TH_MQTT_TOPIC_LEN];
    char val[64];

    auto stateTopic = [&](const char* key) {
        ha::buildStateTopicKey(topic, sizeof(topic), root_, key);
    };
    // Показание с датчика: невалидное — литералом "None" (HA → unknown), иначе
    // «0.00» на устройстве без датчиков читается как реальный 0 °C (стенд .168).
    // Именно "None", а не пусто: по докам sensor.mqtt пустое значение при
    // числовом device_class ИГНОРИРУЕТСЯ, а "None" переводит датчик в unknown.
    auto pubTemp = [&](const char* key, bool ok, float v) {
        stateTopic(key);
        if (ok) {
            snprintf(val, sizeof(val), "%.2f", (double)v);
            pubGuarded(topic, val, false);
        } else {
            pubGuarded(topic, "None", false);
        }
    };

#if TH_BLE_USE
    // D2: при активном BLE «температура регулятора» — значение активного
    // источника (s.temperature). Иначе прежнее поведение: filteredTemperature.
    pubTemp("temp", s.temperatureValid,
            s.sourceActive == 2 ? s.temperature : s.filteredTemperature);
#else
    pubTemp("temp", s.temperatureValid, s.filteredTemperature);
#endif
    pubTemp("sensor0", s.sensor0Valid, s.sensor0Temperature);
    pubTemp("sensor1", s.sensor1Valid, s.sensor1Temperature);

    stateTopic("setpoint");
    snprintf(val, sizeof(val), "%.2f", (double)settings().setpoint());
    pubGuarded(topic, val, false);

    stateTopic("active_setpoint");
    snprintf(val, sizeof(val), "%.2f", (double)s.activeSetpoint);
    pubGuarded(topic, val, false);

    stateTopic("auto_mode");     pubGuarded(topic, onOff(s.autoMode), false);
    stateTopic("schedule_enabled"); pubGuarded(topic, onOff(s.scheduleEnabled), false);
    // Ворота ручной уставки — часть полного залпа (retained).
    publishSetpointGate(s.scheduleEnabled);
    stateTopic("relay");         pubGuarded(topic, onOff(s.relay), false);
    stateTopic("mode");          pubGuarded(topic, s.modeName, false);
    stateTopic("schedule_state");
    pubGuarded(topic, scheduleStateName((ScheduleState)s.scheduleState), false);

    stateTopic("sensor0_ok");    pubGuarded(topic, onOff(s.sensor0Online), false);
    stateTopic("sensor1_ok");    pubGuarded(topic, onOff(s.sensor1Online), false);
    stateTopic("latch_no_data"); pubGuarded(topic, onOff(s.latchNoData), false);
    stateTopic("clock_valid");   pubGuarded(topic, onOff(s.clockValid), false);
    stateTopic("sensor_backup");
    pubGuarded(topic, onOff(s.mode == THERMOSTAT_MODE_SENSOR_BACKUP), false);

    stateTopic("uptime");
    snprintf(val, sizeof(val), "%u", (unsigned)s.uptimeSeconds);
    pubGuarded(topic, val, false);

    stateTopic("free_heap");
    snprintf(val, sizeof(val), "%u", (unsigned)s.freeHeap);
    pubGuarded(topic, val, false);

    stateTopic("rssi");
    snprintf(val, sizeof(val), "%d", (int)api().networkRssi());
    pubGuarded(topic, val, false);
}

// (тексты состояния расписания берутся из scheduleStateName() — единый источник
//  с HTTP/UI; второй switch здесь разъехался бы с ним)

void MqttManager::publishDiff(uint32_t nowMs) {
    // Троттлинг: снимок и сравнение — раз в секунду, а не каждый проход петли.
    // Первый вызов после (пере)подключения проходит всегда (prev_ невалиден).
    if (prev_.valid && (uint32_t)(nowMs - lastDiffMs_) < TH_MQTT_DIFF_MS) return;
    lastDiffMs_ = nowMs;

    StatusSnapshot s;
    api().snapshot(s);

    // Discovery мог не опубликоваться при низкой куче на onConnected — повторяем.
    if (!discoveryDone_) publishDiscovery();

    // Availability могла не уйти вместе с залпом (куча/обрыв) — повторяем, пока
    // не подтверждена: HA по ней считает устройство online/offline.
    if (!availSent_) availSent_ = publishAvailability("online");

    char topic[TH_MQTT_TOPIC_LEN];
    char val[64];
    auto stateTopic = [&](const char* key) {
        ha::buildStateTopicKey(topic, sizeof(topic), root_, key);
    };
    auto pubF = [&](const char* key, float v) {
        stateTopic(key);
        snprintf(val, sizeof(val), "%.2f", (double)v);
        pubGuarded(topic, val, false);
    };
    auto pubB = [&](const char* key, bool v) {
        stateTopic(key); pubGuarded(topic, onOff(v), false);
    };

    // --- события по переходам (до обновления prev_) ---
    // Тип и важность берутся из ЕДИНОГО словаря ha::eventTable — того же, из
    // которого строится event_types в discovery-конфиге.
    if (prev_.valid) {
        if (s.mode != prev_.mode) {
            if (s.mode == THERMOSTAT_MODE_SAFE)               emitEvent(ha::Ev::kModeSafe, s.uptimeSeconds);
            else if (s.mode == THERMOSTAT_MODE_SENSOR_BACKUP) emitEvent(ha::Ev::kModeBackup, s.uptimeSeconds);
            else if (s.mode == THERMOSTAT_MODE_NORMAL)        emitEvent(ha::Ev::kModeRecovered, s.uptimeSeconds);
        }
        if (s.sensor0Online != prev_.s0Online) {
            emitEvent(s.sensor0Online ? ha::Ev::kSensorRestored : ha::Ev::kSensorLost, s.uptimeSeconds);
        }
        if (s.sensor1Online != prev_.s1Online) {
            emitEvent(s.sensor1Online ? ha::Ev::kSensorRestored : ha::Ev::kSensorLost, s.uptimeSeconds);
        }
        if (s.stuckTrips > prev_.stuckTrips)   emitEvent(ha::Ev::kSensorStuck, s.uptimeSeconds);
        if (s.clockValid != prev_.clockValid) {
            emitEvent(s.clockValid ? ha::Ev::kClockRestored : ha::Ev::kClockLost, s.uptimeSeconds);
        }
        const bool net = api().networkConnected();
        if (net && !prev_.netConnected) emitEvent(ha::Ev::kWifiRestored, s.uptimeSeconds);
    }

    // --- diff-публикация изменённых значений ---
    const float eps = 0.005f;
    auto changed = [&](float a, float b) { float d = a - b; if (d < 0) d = -d; return d > eps; };

    // Показания датчиков: публикуем при смене ЗНАЧЕНИЯ или ВАЛИДНОСТИ; невалидное
    // — литералом "None" (HA → unknown), а не «0.00» (устройство без датчиков, .168).
    auto diffTemp = [&](const char* key, bool ok, float v, bool wasOk, float prevV) {
        if (!prev_.valid || ok != wasOk || (ok && changed(v, prevV))) {
            stateTopic(key);
            if (ok) {
                snprintf(val, sizeof(val), "%.2f", (double)v);
                pubGuarded(topic, val, false);
            } else {
                pubGuarded(topic, "None", false);
            }
        }
    };
    diffTemp("temp", s.temperatureValid, s.filteredTemperature, prev_.tempValid, prev_.temp);
    diffTemp("sensor0", s.sensor0Valid, s.sensor0Temperature, prev_.s0Valid, prev_.s0);
    diffTemp("sensor1", s.sensor1Valid, s.sensor1Temperature, prev_.s1Valid, prev_.s1);
    if (!prev_.valid || changed(settings().setpoint(), prev_.setpoint)) pubF("setpoint", settings().setpoint());
    if (!prev_.valid || changed(s.activeSetpoint, prev_.activeSetpoint)) pubF("active_setpoint", s.activeSetpoint);

    if (!prev_.valid || s.autoMode != prev_.autoMode)               pubB("auto_mode", s.autoMode);
    if (!prev_.valid || s.scheduleEnabled != prev_.scheduleEnabled) {
        pubB("schedule_enabled", s.scheduleEnabled);
        // Ворота уставки ходят ВМЕСТЕ с расписанием: включили расписание —
        // number.setpoint в HA гаснет, выключили — оживает.
        publishSetpointGate(s.scheduleEnabled);
    }
    if (!prev_.valid || s.relay != prev_.relay)                     pubB("relay", s.relay);
    if (!prev_.valid || s.sensor0Online != prev_.s0Online)          pubB("sensor0_ok", s.sensor0Online);
    if (!prev_.valid || s.sensor1Online != prev_.s1Online)          pubB("sensor1_ok", s.sensor1Online);
    if (!prev_.valid || s.latchNoData != prev_.latchNoData)         pubB("latch_no_data", s.latchNoData);
    if (!prev_.valid || s.clockValid != prev_.clockValid)           pubB("clock_valid", s.clockValid);

    const bool backup = (s.mode == THERMOSTAT_MODE_SENSOR_BACKUP);
    if (!prev_.valid || backup != prev_.backup)                     pubB("sensor_backup", backup);

    if (!prev_.valid || s.mode != prev_.mode) {
        stateTopic("mode"); pubGuarded(topic, s.modeName, false);
    }
    if (!prev_.valid || s.scheduleState != prev_.scheduleState) {
        stateTopic("schedule_state");
        pubGuarded(topic, scheduleStateName((ScheduleState)s.scheduleState), false);
    }

    // --- периодика: раз в TH_MQTT_TELEMETRY_MS повторяем ВСЕ состояния ---
    // Зачем ВСЕ, а не только медленные диагностические значения: начальный залп
    // уходит сразу после discovery, а HA подписывается на state-топики ЧУТЬ
    // позже — первая публикация до него не доходит. Дальше diff шлёт лишь
    // изменившееся, и неизменные сущности (relay, mode, setpoint, clock_valid)
    // висели в HA как «unknown» бесконечно. Полный периодический залп закрывает
    // это окно за один интервал.
    if (!prev_.valid || (uint32_t)(nowMs - lastTelemetryMs_) >= TH_MQTT_TELEMETRY_MS) {
        lastTelemetryMs_ = nowMs;
        publishAllStates();
    }

    // --- запомнить состояние ---
    prev_.valid          = true;
    prev_.temp           = s.filteredTemperature;
    prev_.s0             = s.sensor0Temperature;
    prev_.s1             = s.sensor1Temperature;
    prev_.tempValid      = s.temperatureValid;
    prev_.s0Valid        = s.sensor0Valid;
    prev_.s1Valid        = s.sensor1Valid;
    prev_.setpoint       = settings().setpoint();
    prev_.activeSetpoint = s.activeSetpoint;
    prev_.mode           = s.mode;
    prev_.relay          = s.relay;
    prev_.autoMode       = s.autoMode;
    prev_.scheduleEnabled= s.scheduleEnabled;
    prev_.scheduleState  = s.scheduleState;
    prev_.s0Online       = s.sensor0Online;
    prev_.s1Online       = s.sensor1Online;
    prev_.latchNoData    = s.latchNoData;
    prev_.clockValid     = s.clockValid;
    prev_.backup         = backup;
    prev_.stuckTrips     = s.stuckTrips;
    prev_.netConnected   = api().networkConnected();
}

// ---------------------------------------------------------------------------
//  События
// ---------------------------------------------------------------------------
void MqttManager::emitEvent(ha::Ev type, uint32_t uptimeSeconds, const char* reason) {
    const ha::EventSpec& spec = ha::eventSpec(type);

    Event ev;
    ev.type   = spec.type;         // литералы из словаря: живут в flash, копий нет
    ev.sev    = spec.sev;
    ev.reason = reason;            // nullptr у всех событий, кроме boot
    ev.uptime = uptimeSeconds;
    ev.seq    = s_pubCount;

    const uint8_t next = (uint8_t)((evHead_ + 1) % TH_MQTT_EVENT_RING);
    if (next == evTail_) {
        // Кольцо полно — вытесняем самое старое (событие не должно ронять петлю).
        evTail_ = (uint8_t)((evTail_ + 1) % TH_MQTT_EVENT_RING);
    }
    events_[evHead_] = ev;
    evHead_ = next;
    LOG_I("MQTT", "event %s (%s)", ev.type, ev.sev);
}

void MqttManager::flushEvents() {
    if (link_ != Link::kOnline || port::heapLow()) return;
    // Топик событий — тем же builder'ом, что и stat_t в discovery-конфиге.
    char topic[TH_MQTT_TOPIC_LEN];
    if (ha::buildEventTopic(topic, sizeof(topic), root_) == 0) return;
    while (evTail_ != evHead_) {
        const Event& e = events_[evTail_];
        char json[160];
        int n = snprintf(json, sizeof(json),
                         "{\"type\":\"%s\",\"sev\":\"%s\",\"up\":%u,\"t\":%u,\"seq\":%u",
                         e.type, e.sev, (unsigned)e.uptime,
                         (unsigned)clock().epochUtc(), (unsigned)e.seq);
        // reason есть только у boot; у прочих событий схема остаётся прежней.
        // Хвост дописывается во ТОТ ЖЕ буфер: на ESP8266 строковые литералы
        // лежат в DRAM, и вторая полная строка формата стоила бы ~56 Б.
        if (e.reason && n > 0 && (size_t)n < sizeof(json)) {
            n += snprintf(json + n, sizeof(json) - (size_t)n,
                          ",\"reason\":\"%s\"", e.reason);
        }
        if (n > 0 && (size_t)n < sizeof(json)) {
            snprintf(json + n, sizeof(json) - (size_t)n, "}");
        }
        if (!pubRaw(topic, json, false)) return;   // повторим позже
        evTail_ = (uint8_t)((evTail_ + 1) % TH_MQTT_EVENT_RING);
    }
}

// ---------------------------------------------------------------------------
//  Входящие команды
// ---------------------------------------------------------------------------
void MqttManager::handleIncoming(const char* topic, const char* payload, int len) {
    if (!topic || !payload) return;

    // Grace-окно после (пере)подписки: stale retained-команду не применяем.
    if ((int32_t)(millis() - subGraceUntilMs_) < 0) {
        LOG_I("MQTT", "command dropped in subscribe grace window: %s", topic);
        return;
    }

    char t[TH_MQTT_TOPIC_LEN];
    char err[48];

    // Одна переиспользуемая полезная нагрузка на весь обработчик: web::Payload
    // вырос до ~364 Б (добавлен MqttCfgPayload), а handleIncoming выполняется в
    // САМОЙ глубокой точке стека петли (loop→tick→MQTTClient::loop→колбэк).
    // Обработчик живёт только в потоке loop(), поэтому static безопасен.
    static web::Payload p;

    if (ha::buildCommandTopicKey(t, sizeof(t), root_, "setpoint") &&
        strcmp(topic, t) == 0) {
        float sp = 0.0f;
        if (!mqttcmd::parseSetpointPayload(payload, len, sp, err, sizeof(err))) {
            LOG_W("MQTT", "setpoint command rejected: %s", err);
            return;
        }
        memset(&p, 0, sizeof(p));
        p.settings.present |= web::kHasSetpoint;
        p.settings.setpoint = sp;
        if (!web::postCommandWithPayload(web::Command{web::Cmd::kApplySettings, 0}, p)) {
            LOG_W("MQTT", "setpoint command: queue busy, not applied");
        }
        return;
    }

    if (ha::buildCommandTopicKey(t, sizeof(t), root_, "auto_mode") &&
        strcmp(topic, t) == 0) {
        bool on = false;
        if (!mqttcmd::parseSwitchPayload(payload, len, on, err, sizeof(err))) {
            LOG_W("MQTT", "auto_mode command rejected: %s", err);
            return;
        }
        memset(&p, 0, sizeof(p));
        p.settings.present |= web::kHasAutoMode;
        p.settings.autoMode = on;
        if (!web::postCommandWithPayload(web::Command{web::Cmd::kApplySettings, 0}, p)) {
            LOG_W("MQTT", "auto_mode command: queue busy, not applied");
        }
        return;
    }

    if (ha::buildCommandTopicKey(t, sizeof(t), root_, "schedule_enabled") &&
        strcmp(topic, t) == 0) {
        bool on = false;
        if (!mqttcmd::parseSwitchPayload(payload, len, on, err, sizeof(err))) {
            LOG_W("MQTT", "schedule command rejected: %s", err);
            return;
        }
        memset(&p, 0, sizeof(p));
        p.schedule.enabled   = on;
        p.schedule.hasPoints = false;   // только включение, точки не трогаем
        if (!web::postCommandWithPayload(web::Command{web::Cmd::kApplySchedule, 0}, p)) {
            LOG_W("MQTT", "schedule command: queue busy, not applied");
        }
        return;
    }

    LOG_D("MQTT", "ignored topic %s", topic);
}

// ---------------------------------------------------------------------------
//  Публикация (обёртки)
// ---------------------------------------------------------------------------
// (публикация идёт через pubGuarded() выше: при низкой куче писатели молчат)

// ---------------------------------------------------------------------------
//  Диагностика
// ---------------------------------------------------------------------------
bool MqttManager::configured() const { return settings().mqttEnabled(); }

// Намеренно НЕ спрашиваем сокет (s_client->connected()): этот метод читается из
// HTTP-обработчика, который на ESP32 идёт в задаче AsyncTCP, а сокетом владеет
// loop(). Обращение к сокету из чужой задачи — гонка; link_ же обновляет только
// loop() и это чтение одного байта.
bool MqttManager::connected() const { return link_ == Link::kOnline; }

const char* MqttManager::stateName() const {
    switch (link_) {
        case Link::kOff:        return "off";
        case Link::kIdle:       return "idle";
        case Link::kConnecting: return "connecting";
        case Link::kOnline:     return "online";
    }
    return "off";
}

uint32_t MqttManager::droppedMessages() const {
    return s_client ? (uint32_t)s_client->droppedMessages() : 0;
}

uint32_t MqttManager::publishedCount() const { return s_pubCount; }

// ---------------------------------------------------------------------------
//  Точка входа колбэка (статический контекст библиотеки)
// ---------------------------------------------------------------------------
void onMessageThunk(MQTTClient*, char topic[], char bytes[], int length) {
    mqtt().handleIncoming(topic, bytes, length);
}

MqttManager& mqtt() {
    static MqttManager instance;
    return instance;
}

} // namespace mqtt
} // namespace th

#else  // TH_MQTT_USE == 0

// MQTT выключен сборкой: модуль — пустышка, библиотека не линкуется.
namespace th {
namespace mqtt {
void MqttManager::begin() {}
void MqttManager::tick(uint32_t) {}
void MqttManager::reconfigure() {}
bool MqttManager::configured() const { return false; }
bool MqttManager::connected()  const { return false; }
const char* MqttManager::stateName() const { return "off"; }
uint32_t MqttManager::droppedMessages() const { return 0; }
uint32_t MqttManager::publishedCount() const { return 0; }
MqttManager& mqtt() { static MqttManager i; return i; }
} // namespace mqtt
} // namespace th

#endif // TH_MQTT_USE
