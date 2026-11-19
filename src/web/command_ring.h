/**
 * web/command_ring.h — кольцо команд и типы полезной нагрузки.
 *
 * ЧИСТАЯ логика: заголовок не тянет Arduino-API (кроме config.h, откуда берутся
 * размеры строк MQTT), не содержит мьютекса и не знает, кто его вызывает.
 * Поэтому правило «один слот payload; второй писатель получает false» проверяется
 * нативным тестом (test_algorithm_equivalence) — как и прочие чистые правила
 * проекта. Синхронизация (единственное, что зависит от платформы/потоков) живёт
 * в command_queue.cpp.
 *
 * Контракт кольца:
 *   * кольцо команд без данных (kScanWifiRequest, kReboot, ...) — на N слотов;
 *   * слот полезной нагрузки ОДИН на всю очередь. Второй пост команды с данными
 *     до разбора очереди получает false (HTTP отвечает 503), а не молча затирает
 *     первую запись. Кольцо на N команд того же не может: две команды с данными
 *     просто сели бы рядом.
 */
#ifndef TH_WEB_COMMAND_RING_H
#define TH_WEB_COMMAND_RING_H

#include <stdint.h>
#include "config.h"

namespace th {
namespace web {

/** Команда, которую loop() обязан выполнить.
 *
 *  Список закрытый и намеренно короткий: каждая команда здесь — это действие,
 *  наблюдаемое снаружи. Всё, что не меняет состояние термостата, командами
 *  не является и остаётся в обработчике. */
enum class Cmd : uint8_t {
    kNone = 0,
    kScanWifiRequest,   ///< запустить скан сетей; результат асинхронный по определению
    kReboot,            ///< перезагрузка после ответа
    kFactoryReset,      ///< сброс к заводским после ответа
    kApEnable,          ///< поднять точку доступа для смены сети
    kApplySettings,     ///< применить нормализованные настройки из payload
    kApplySchedule,     ///< применить нормализованное расписание из payload
    kApplyNetwork,      ///< применить реквизиты сети из payload
    kApplyMqtt,         ///< применить реквизиты брокера MQTT из payload
    kBleSelect,         ///< выбрать источник температуры (DS18B20 / BLE MAC)
    kBleRename          ///< переименовать BLE-датчик
};

/** Нормализованные настройки — ровно то, что уже проверено обработчиком.
 *
 *  Меняемое состояние намеренно: обработчик обязан НОРМАЛИЗОВАТЬ те же данные,
 *  которые поедут в loop(), иначе проверка и применение разойдутся, и ошибка
 *  проявится не в ответе, а через цикл петли на живом устройстве.
 *
 *  Маска present обязательна, а не избыточна. Тело PUT бывает частичным («меняю
 *  только уставку»), и если бы в полезную нагрузку попадали значения всех полей,
 *  loop() переустановил бы и неприсланные — а установщик помечает настройки
 *  грязными, то есть каждый частичный PUT вызывал бы лишнюю запись во Flash. */
enum : uint8_t {
    kHasSetpoint   = 1 << 0,
    kHasHysteresis = 1 << 1,
    kHasK          = 1 << 2,
    kHasAutoMode   = 1 << 3,
    kHasUtcOffset  = 1 << 4
};

struct SettingsPayload {
    uint8_t  present;
    float    setpoint;
    float    hysteresis;
    float    k;
    bool     autoMode;
    int32_t  utcOffsetMin;
};

/** Точка расписания. 4 байта — та же упаковка, что и у ScheduleEntryRecord. */
struct SchedulePoint {
    uint8_t  hour;
    uint8_t  minute;
    int16_t  setpointCenti;
};

struct SchedulePayload {
    uint8_t        count;
    bool           enabled;
    /// Были ли точки в теле запроса вообще. Обязателен по той же причине,
    /// что `present` у настроек: «только включение» и «точек нет» складываются
    /// в одни и те же count == 0, а setEntries(0) законно ОЧИЩАЕТ расписание —
    /// без признака частичный PUT стирал бы точки молча.
    bool           hasPoints;
    SchedulePoint  points[8];   ///< TH_SCHEDULE_MAX_POINTS == 8
};

struct NetworkPayload {
    char    ssid[33];
    char    pass[65];
    char    host[33];
    uint8_t staChannel;
    bool hasPassword;
    bool hasSsid;
};

/** Нормализованные реквизиты брокера MQTT (PUT /api/mqtt).
 *
 *  Строки уже приведены к границам и завершены '\0'. Пароль уже слит с текущим:
 *  обработчик подставляет сохранённый пароль, если ключ "password" в теле
 *  отсутствовал, поэтому здесь лежит ГОТОВОЕ значение (пустое = стереть). */
struct MqttCfgPayload {
    char     host[TH_MQTT_HOST_LEN];
    char     user[TH_MQTT_USER_LEN];
    char     password[TH_MQTT_PASS_LEN];
    char     prefix[TH_MQTT_PREFIX_LEN];
    uint16_t port;
    bool     enabled;
};

#if TH_BLE_USE
/** Выбор источника температуры: kind 0 = DS18B20, 1 = BLE-датчик с MAC. */
struct BleSelectPayload {
    uint8_t kind;       // 0 = ds18b20, 1 = ble
    uint8_t mac[6];
};

/** Переименование BLE-датчика: MAC + нормализованное имя. */
struct BleRenamePayload {
    uint8_t mac[6];
    uint8_t len;
    char    name[TH_BLE_MAX_NAME_BYTES];
};
#endif

struct Payload {
    SettingsPayload settings;
    SchedulePayload schedule;
    NetworkPayload  network;
    MqttCfgPayload  mqtt;
#if TH_BLE_USE
    BleSelectPayload bleSelect;
    BleRenamePayload bleRename;
#endif
};

struct Command {
    Cmd     kind = Cmd::kNone;
    uint8_t arg  = 0;
};

/** Несёт ли команда полезную нагрузку. */
inline bool commandCarriesPayload(Cmd k) {
    return k == Cmd::kApplySettings || k == Cmd::kApplySchedule ||
           k == Cmd::kApplyNetwork  || k == Cmd::kApplyMqtt ||
           k == Cmd::kBleSelect     || k == Cmd::kBleRename;
}

/** Кольцо команд с ОДНИМ слотом payload.
 *
 *  Без синхронизации: потокобезопасность обеспечивает вызывающий (в проекте —
 *  std::mutex в command_queue.cpp). Здесь только порядок публикации: тело слота
 *  пишется ДО публикации команды, потребитель видит команду и после этого
 *  читает уже готовое тело. */
template <uint8_t N>
class CommandRing {
public:
    /** Поставить команду без данных. */
    bool post(const Command& c) { return postImpl(c, nullptr); }

    /** Поставить команду с данными. false, если слот payload уже занят или
     *  кольцо полно. */
    bool post(const Command& c, const Payload& p) { return postImpl(c, &p); }

    /** Снять ближайшую команду. false, если очередь пуста. */
    bool pop(Command& out, Payload& outPayload) {
        if (tail_ == head_) return false;

        out = ring_[tail_];
        tail_ = (uint8_t)((tail_ + 1) % N);

        // Тело отдаётся ТОЛЬКО той команде, для которой оно предназначено.
        if (payloadUsed_ && payloadCmd_ == out.kind) {
            outPayload = payload_;
            payloadUsed_ = false;
            payloadCmd_  = Cmd::kNone;
        } else {
            outPayload = Payload();
        }
        return true;
    }

    /** Сколько команд ждут выполнения. */
    uint8_t pending() const {
        return (uint8_t)((head_ + N - tail_) % N);
    }

private:
    bool postImpl(const Command& c, const Payload* p) {
        if (c.kind == Cmd::kNone) return true;

        const bool carries = commandCarriesPayload(c.kind);

        if (carries) {
            if (payloadUsed_) return false;
            // Тело слота пишется ДО публикации команды в кольце.
            if (p) payload_ = *p;
            else   payload_ = Payload();
            payloadCmd_  = c.kind;
            payloadUsed_ = true;
        }

        const uint8_t next = (uint8_t)((head_ + 1) % N);
        // Один слот оставляется свободным намеренно: иначе «голова == хвост»
        // означало бы и пустую, и полную очередь, и требовало бы счётчика.
        if (next == tail_) {
            if (carries) {                      // команда не встала — тело тоже нет
                payloadUsed_ = false;
                payloadCmd_  = Cmd::kNone;
            }
            return false;
        }

        ring_[head_] = c;
        head_ = next;              // публикация: тело видно потребителю после этого
        return true;
    }

    Command ring_[N];
    uint8_t head_ = 0;   ///< следующий слот для записи — пишет только продюсер
    uint8_t tail_ = 0;   ///< следующий слот для чтения — пишет только потребитель

    Payload payload_;
    Cmd     payloadCmd_  = Cmd::kNone;
    bool    payloadUsed_ = false;
};

} // namespace web
} // namespace th

#endif // TH_WEB_COMMAND_RING_H
