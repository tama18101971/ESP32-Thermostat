/**
 * storage.h — журнал записей в энергонезависимой памяти с wear leveling.
 *
 * ---------------------------------------------------------------------------
 *  ПОЧЕМУ НЕ EEPROM.begin()/commit()
 * ---------------------------------------------------------------------------
 *  Штатная EEPROM-эмуляция ESP8266 занимает РОВНО ОДИН сектор (4096 Б) и её
 *  commit() делает: ESP.flashEraseSector() + ESP.flashWrite() всего сектора.
 *  То есть ОДНА запись настроек = ОДНО стирание сектора. Ресурс сектора
 *  ~10 000 циклов стирания, и он расходуется на каждое сохранение.
 *
 *  Здесь реализована настоящая выравнивание износа:
 *    * область NVS разбита на TH_NVS_SLOT_COUNT слотов по 4096 Б;
 *    * внутри активного слота записи добавляются ТОЛЬКО ВПЕРЁД;
 *    * ESP.flashWrite() не стирает сектор (проверено по исходнику Esp.cpp:
 *      используется spi_flash_write_page_break, который только гасит биты),
 *      поэтому в пределах слота эрэйзов нет вообще;
 *    * стирание происходит только один раз — когда активный слот заполнен,
 *      и затрагивает уже неиспользуемый слот.
 *  Итог: 1 эрэйз на десятки записей вместо 1 эрэйза на 1 запись.
 *
 * ---------------------------------------------------------------------------
 *  ЗАЩИТА ОТ ПОТЕРИ ПИТАНИЯ
 * ---------------------------------------------------------------------------
 *  Каждая запись состоит из заголовка и полезной нагрузки:
 *
 *      +--------------------------+  <- слот + 16 (SlotHeader)
 *      | запись 0: header(20) + payload
 *      | запись 1: header(20) + payload
 *      | ...
 *      +--------------------------+
 *
 *  Порядок записи в Flash: СНАЧАЛА payload, ПОТОМ header.
 *  Следовательно:
 *    * обрыв питания во время записи payload -> header остался 0xFFFFFFFF,
 *      magic не совпал -> запись отброшена;
 *    * обрыв питания во время записи header -> magic/CRC/commit marker
 *      не совпадают -> запись отброшена.
 *  Все ранее записанные записи при этом целы, т.к. пишутся только вперёд.
 *  Запись считается успешной ТОЛЬКО если совпали magic, length, commit marker и CRC.
 *
 * ---------------------------------------------------------------------------
 *  ЗАГРУЗКА
 * ---------------------------------------------------------------------------
 *  1. Для каждого слота проверяем SlotHeader (magic + CRC).
 *  2. Идём по записям, пропуская/останавливаясь на битых.
 *  3. По типу записи выбираем запись с максимальной sequence.
 *  4. Повреждённые записи просто игнорируются.
 *
 * ---------------------------------------------------------------------------
 *  САМОДОСТАТОЧНОСТЬ СЛОТОВ
 * ---------------------------------------------------------------------------
 *  При переходе на новый слот в него переносятся последние записи ВСЕХ типов.
 *  Поэтому любой слот можно стереть в любой момент, не потеряв данных:
 *  более старые слоты всегда содержат копии тех же значений.
 */
#ifndef TH_STORAGE_H
#define TH_STORAGE_H

#include <Arduino.h>
#include <stdint.h>
#include "config.h"
// Заголовок чистой логики: он Arduino не тянет, а объявление точки
// расписания нужно здесь для записи в Flash. Ставится ДО открытия
// #pragma pack(push, 1), чтобы упаковка не задела чужие объявления.
#include "schedule/schedule_logic.h"
#include "storage/flash_wear.h"

namespace th {

// ---------------------------------------------------------------------------
//  Типы записей
// ---------------------------------------------------------------------------
enum RecordType : uint16_t {
    REC_INVALID      = 0,
    REC_SETTINGS     = 1,   // setpoint / hysteresis / k / autoMode
    REC_SENSOR_ADDRS = 2,   // ROM-адреса двух DS18B20
    REC_CYCLE_HISTORY= 3,   // heatingCycles[] / coolingCycles[]
    REC_NETWORK      = 4,   // SSID / пароль / mDNS-имя
    REC_RUNTIME      = 5,   // состояние реле и незавершённый цикл

    // Секрет аутентификации REST API [BUG-003].
    //
    // ВАЖНО: этот тип стоит ПЕРЕД страницами графика, потому что Storage
    // кэширует в ОЗУ все типы с номером меньше REC_GRAPH_P0 (см.
    // cacheable()). Токен читается при каждом HTTP-запросе, поэтому он
    // обязан быть в кэше — чтение Flash на каждый запрос недопустимо.
    //
    // Смена нумерации страниц графика (REC_GRAPH_P0 6->7) делает старые
    // записи графика нечитаемыми: они интерпретируются как записи других
    // типов и отбрасываются по CRC/structureVersion. Это безопасно и
    // осознанно — до исправления loadPersisted() график из Flash всё
    // равно не читался (BUG-006).
    REC_AUTH_TOKEN  = 6,

    // Часовые агрегаты графика [SPEC §13] — хранятся ПОСТРАНИЧНО.
    //
    // Почему восемь типов записей, а не один: Storage держит в кэше только
    // ПОСЛЕДНЮЮ запись каждого типа (поле cache_), и rotate() переносит
    // ровно её. Одна запись типа «график» содержала бы лишь последний час,
    // а 168 агрегатов по 10 байт (1680 Б) не влезают в лимит payload
    // STORAGE_MAX_PAYLOAD = 192 Б.
    //
    // Поэтому агрегаты разбиты на 8 «страниц» — отдельных типов записей.
    // Заполненная страница пишется один раз и больше не переписывается:
    // износ равен 1 записи на 18 часов (~1,3 записи в сутки), а не
    // 24 записи в сутки, как было бы при почасовой записи одиночного
    // агрегата. Суммарная глубина: 8 * 18 = 144 часа (6 суток).
    REC_GRAPH_P0     = 7,   // страница 0
    REC_GRAPH_P1     = 8,
    REC_GRAPH_P2     = 9,
    REC_GRAPH_P3     = 10,
    REC_GRAPH_P4     = 11,
    REC_GRAPH_P5     = 12,
    REC_GRAPH_P6     = 13,
    REC_GRAPH_P7     = 14,  // страница 7 (самая свежая)

    // Расписание уставки. Тип добавлен ПОСЛЕ страниц графика, а не перед
    // ними, и это осознанное решение: вставка сдвинула бы нумерацию
    // REC_GRAPH_P0..P7 на единицу, и уже записанные страницы графика стали бы
    // читаться как соседние (у них та же длина 184 байта, поэтому проверка по
    // длине их бы не отбросила) — то есть история за неделю тихо сдвинулась
    // бы на час. Расписание для этого не стоит.
    //
    // По той же причине тип кэшируется явно (см. Storage::cacheIndex()).
    REC_SCHEDULE    = 15,  // суточное расписание: точки и признак «включено»

    // Настройки MQTT / Home Assistant. Тип добавлен ПОСЛЕ расписания и страниц
    // графика, а не перед ними: вставка сдвинула бы нумерацию REC_GRAPH_P0..P7
    // (у них та же длина, и проверка по длине их бы не отбросила) — история за
    // неделю тихо сдвинулась бы на час. По той же причине тип кэшируется явно
    // (см. Storage::cacheIndex()): rotate() переносит НЕкэшируемые типы, читая
    // их как GraphPage, и MqttSettingsPayload (176 Б) не совпал бы по длине с
    // GraphPage (184 Б) — то есть настройки MQTT терялись бы при первом обороте
    // кольца слотов. Прошивка без MQTT-записи = MQTT выключен, миграция не нужна.
    REC_MQTT        = 16,  // реквизиты брокера и prefix discovery

    // Имена BLE-датчиков (план 10). Append-only номер после REC_MQTT: вставка
    // перед страницами графика сдвинула бы их нумерацию. Кэшируется явно по
    // той же причине, что расписание и MQTT: иначе rotate() прочитал бы запись
    // как GraphPage (184 Б) и потерял её при первом обороте кольца слотов.
    REC_BLE_NAMES   = 17,

    REC_TYPE_MAX     = 17
};

// Максимальный размер полезной нагрузки одной записи.
#define STORAGE_MAX_PAYLOAD   192u
// Смещение первой записи от начала слота (после SlotHeader).
#define STORAGE_SLOT_HDR_SIZE 16u

// ---------------------------------------------------------------------------
//  Заголовки (размеры кратны 4 => выравненные операции SPI Flash)
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct RecordHeader {       // 20 байт
    uint32_t magic;         // 'REC1' = 0x31434552
    uint32_t sequence;      // глобальная монотонная последовательность
    uint16_t type;          // RecordType
    uint16_t length;        // длина payload
    uint32_t crc;           // CRC32(type, length, payload)
    uint32_t commit;        // 0xC0DEC0DE ^ sequence — маркер завершения
};

struct SlotHeader {         // 16 байт
    uint32_t magic;         // 'SLS1' = 0x314C4C53
    uint32_t baseSeq;       // sequence первой записи слота
    uint32_t reserved;      // TH_FLASH_LAYOUT_ID; 0 = legacy untagged slot
    uint32_t crc;           // CRC32 первых трёх полей
};

// ---------------------------------------------------------------------------
//  Полезные нагрузки (контракт между модулями и NVS)
// ---------------------------------------------------------------------------
// Биты flags записи настроек. Источник истины один — SettingsStore
// (src/settings/settings.cpp); здесь перечислены, чтобы формат записи был
// описан целиком в одном месте.
#define SETTINGS_FLAG_AUTO_MODE  0x1u   // бит 0: автоматический режим разрешён
#define SETTINGS_FLAG_UTC_OFFSET 0x2u   // бит 1: reserved = смещение в минутах
struct SettingsPayload {    // 24 байта
    float    setpoint;
    float    hysteresis;
    float    k;
    uint32_t flags;         // см. SETTINGS_FLAG_* выше
    // Смещение часов относительно UTC, минуты, знаковое int16 в младших
    // двух байтах. Поле занимало место, которое не читалось, поэтому ни
    // размер записи, ни её версия не изменились: переход на прошивку с
    // часами не сбрасывает уставку, гистерезис и k.
    uint32_t reserved;
    uint32_t structureVersion;
};

// Реестр известных датчиков (тип REC_SENSOR_ADDRS).
//
// [PLAN_SENSOR_HOTSWAP] Было 24 байта и ровно два адреса — привязка канала к
// ROM была вечной, и замена датчика требовала factory reset. Теперь это реестр
// из четырёх слотов, а канал ссылается на слот (sensor_pool.h).
//
// structureVersion = 2. Запись версии 1 (24 байта) при чтении отбрасывается
// целиком: Storage::read() сверяет длину (storage.cpp, «структура изменилась —
// данные непригодны»), поэтому миграция v1 → v2 не нужна и безопасна —
// теряются только привязки датчиков, но не настройки.
struct SensorAddrsPayload { // 49 байт: 32 + 4 + 9 + 4
    uint8_t  rom[4][8];     // известные ROM-адреса (реестр)
    uint8_t  known[4];      // 1 = слот валиден и адрес подтверждён на шине
    uint8_t  reserved[9];   // до 32
    uint32_t structureVersion;  // = 2
};

// История циклов, версия 2.
//
// [v3] К каждому циклу был добавлен МОМЕНТ ОКОНЧАНИЯ в Unix-времени.
//
// [D-07] Прошлая версия записи (88 байт, CYCLE_HISTORY_VERSION = 2): начало
// не хранилось и восстанавливалось как endEpoch − seconds. При правке часов
// посреди цикла (SNTP выставил время с расхождением в минуты) дата начала
// уезжала ровно на величину правки: цикл длиной 20 минут выглядел как идущий
// с 19:56 до 20:14. Начало теперь хранится явно, а вычисление осталось
// запасным путём для записей прежней версии.
//
// Миграция построчная: запись прежней версии читается в отдельную структуру
// (Storage::read() сверяет длину, поэтому в одну структуру обе не влезают), а
// отсутствующие начала остаются нулями — то есть «начало неизвестно», и
// подставляется расчётное значение. Уставка, сеть и датчики лежат в других
// записях и не страдают в любом случае.
//
// Важно: массивы heating/cooling ОСТАЛИСЬ в точности такими же, потому что
// на них завязан SENSOR_BACKUP (взвешенная оценка длительности фазы) и
// lastHeating()/lastCooling(). Время — ДОПОЛНЕНИЕ к истории, а не замена
// длительности: подменить duration эпохой значило бы убрать из резерва
// единственный источник, которым он пользуется.
struct CycleHistoryPayloadV2 { // 88 байт, версия 2 — только для чтения
    uint32_t heating[CYCLE_HISTORY_SIZE];
    uint32_t cooling[CYCLE_HISTORY_SIZE];
    uint32_t heatingEnd[CYCLE_HISTORY_SIZE];  // epoch UTC окончания, 0 = неизвестно
    uint32_t coolingEnd[CYCLE_HISTORY_SIZE];
    uint8_t  heatingCount;
    uint8_t  coolingCount;
    uint8_t  reserved[2];
    uint32_t structureVersion;
};

struct CycleHistoryPayload { // 128 байт, версия 3
    uint32_t heating[CYCLE_HISTORY_SIZE];
    uint32_t cooling[CYCLE_HISTORY_SIZE];
    uint32_t heatingEnd[CYCLE_HISTORY_SIZE];  // epoch UTC окончания, 0 = неизвестно
    uint32_t coolingEnd[CYCLE_HISTORY_SIZE];
    // [D-07] epoch UTC НАЧАЛА, 0 = неизвестно (запись прежней версии, либо
    // время тогда ещё не было известно — например, цикл начался до первой
    // синхронизации).
    uint32_t heatingStart[CYCLE_HISTORY_SIZE];
    uint32_t coolingStart[CYCLE_HISTORY_SIZE];
    uint8_t  heatingCount;
    uint8_t  coolingCount;
    uint8_t  reserved[2];
    uint32_t structureVersion;
};

// Точка суточного расписания объявлена в schedule/schedule_logic.h и
// включается отсюда: это одновременно формат записи в Flash и входные данные
// чистой логики расписания. Держать копию структуры в двух заголовках
// означало бы, что они разъедутся (и отформатируются по-разному), а
// обнаружится это только по испорченному расписанию в поле.
//
// Уставка хранится ЦЕЛЫМИ СОТЫМИ, а не float: ровно так же, как температуры
// в GraphHour, и по той же причине — float в записи округляется при каждом
// чтении, а значение расписания должно возвращаться ровно тем, каким его
// ввели.
//
// Расписание уставки (тип REC_SCHEDULE). 44 байта.
//
// Порядок записи: enabled/count/reserved, затем точки, затем версия.
// Версия в конце — как у всех остальных записей журнала: прерванная запись
// не пройдёт проверку длины/CRC, и читается предыдущая целая.
struct SchedulePayload {      // 40 байт: 4 + 8*4 + 4
    uint8_t  enabled;
    uint8_t  count;            // сколько точек заполнено, 0..TH_SCHEDULE_MAX_POINTS
    uint8_t  reserved[2];
    ScheduleEntryRecord e[TH_SCHEDULE_MAX_POINTS];
    uint32_t structureVersion;
};

// Настройки MQTT / Home Assistant (тип REC_MQTT). 176 байт.
//
// ОЗУ-копия живёт в SettingsStore (как net_), а эта запись — её отложенное
// сохранение тем же debounce-механизмом. Размер выведен из STORAGE_MAX_PAYLOAD
// (192 Б): 64 + 28 + 52 + 24 + 2 (port) + 1 (flags) + 1 (reserved) + 4 (version)
// = 176. static_assert ниже обязателен: отбраковка записи идёт по ДЛИНЕ, и при
// нехватке места настройки MQTT отбрасывались бы тихо.
//
// Пустой host означает «MQTT выключен» — это и есть состояние по умолчанию,
// поэтому отдельного «включено без брокера» не бывает: флаг enabled без host
// не имеет смысла, и нормализация (SettingsStore) при пустом host сбрасывает
// enabled. Пароль хранится как есть (LAN-брокер, TLS нет) и НИКОГДА не
// отдаётся через API — только признак наличия (hasPassword).
#define MQTT_FLAG_ENABLED   0x1u   // бит 0: MQTT разрешён (host не пуст)
struct MqttSettingsPayload {    // 176 байт
    char     host[TH_MQTT_HOST_LEN];        // брокер: имя или IP
    char     user[TH_MQTT_USER_LEN];
    char     password[TH_MQTT_PASS_LEN];
    char     prefix[TH_MQTT_PREFIX_LEN];    // discovery prefix, "homeassistant"
    uint16_t port;                          // 1883 по умолчанию
    uint8_t  flags;                         // см. MQTT_FLAG_* выше
    uint8_t  reserved;
    uint32_t structureVersion;
};

// Имена BLE-датчиков и выбранный источник (тип REC_BLE_NAMES).
//
// v2 (192 байта): к именам добавлен один байт pref — выбор источника:
//   бит 7       — 1 = предпочтителен BLE, 0 = DS18B20;
//   биты 0..6   — индекс записи в entries (действителен при бите 7).
// Индекс, а не MAC: MAC уже лежит в entries, а свободный байт только один.
// Для безымянного датчика selectBle создаёт запись с именем по умолчанию,
// поэтому у сохранённого выбора всегда есть индекс.
//
// v1 (191 байт) остаётся читаемым один раз для миграции: BleNamesPayloadV1.
// Storage::read() сверяет длину, поэтому v2-чтение v1-записи не удаётся, и
// Service::loadNames() явно пробует старый размер.
struct BleNameRecord {          // 31 байт
    uint8_t mac[6];
    uint8_t len;                // 1..TH_BLE_MAX_NAME_BYTES
    char    name[TH_BLE_MAX_NAME_BYTES];
};
struct BleNamesPayload {        // 192 байта, версия 2
    uint32_t      structureVersion;
    uint8_t       count;
    BleNameRecord entries[TH_BLE_MAX_NAMES];
    uint8_t       pref;         // см. BLE_NAMES_PREF_* ниже
};
struct BleNamesPayloadV1 {      // 191 байт, версия 1 — только чтение
    uint32_t      structureVersion;
    uint8_t       count;
    BleNameRecord entries[TH_BLE_MAX_NAMES];
};

struct NetworkPayload {     // 143 байта: 33 + 65 + 33 + 1 + 7 + 4
    char     ssid[33];
    char     password[65];
    char     hostname[33];
    uint8_t  staChannel;     // 1..13 — канал роутера. Нужен, чтобы точка доступа
                             // и STA работали на одном канале: иначе ESP8266
                             // прыгает между ними и рвёт связь.
    uint8_t  reserved[7];
    // [BUG-018] Версия разметки. Занимает место, которое раньше было
    // неиспользуемым, поэтому размер структуры и расход NVS не меняются.
    //
    // ВНИМАНИЕ: записи, созданные прошивкой без этого поля, содержат в
    // offset 140 нули (перед записью структура memset), то есть версию 0,
    // и будут отвергнуты. Сетевые настройки вернутся к значениям из
    // прошивки — осознанный разовый сброс при переходе на проверку версий.
    uint32_t structureVersion;
};

struct RuntimePayload {     // 16 байт
    uint8_t  relayOn;       // состояние реле в момент последнего сохранения
    uint8_t  reserved[3];
    uint32_t cycleSeconds;  // длительность незавершённого цикла
    uint32_t structureVersion;
    // [D-07] Момент начала ТЕКУЩЕЙ фазы цикла (включение реле — начало
    // нагрева, выключение — начало охлаждения), epoch UTC, 0 = время тогда
    // ещё не знали. Занимает бывший reserved2: размер записи и версия не
    // изменились, а в записях прежней прошивки при выключенном реле здесь
    // ноль — то есть ровно «начало неизвестно».
    uint32_t cycleStartEpoch;
};

// Секрет аутентификации REST API [BUG-003]. 21 байт.
struct AuthTokenPayload {
    char     token[TH_AUTH_TOKEN_LEN];  // завершающий '\0' входит в размер
    uint32_t structureVersion;
};

// Часовой агрегат графика [SPEC §13].
//
// В ОЗУ живут 5-минутные точки (кольцо на 24 часа), они не переживают
// перезагрузку. Для длительной истории сохраняем ЧАСОВЫЕ агрегаты: за час
// температура меняется медленно, поэтому min/max/avg за час несут ту же
// информацию, что и 12 точек по 5 минут, но занимают 10 байт вместо 144.
#pragma pack(push, 1)
struct GraphHour {          // 10 байт
    uint16_t hourIdx;       // час от базового часа (не Unix-время!)
    int16_t  minCenti;      // минимум температуры за час, *100
    int16_t  maxCenti;      // максимум температуры за час, *100
    int16_t  avgCenti;      // среднее температуры за час, *100
    uint16_t relaySec;      // секунд работы реле за этот час
};

// Страница агрегатов. Размер подобран под STORAGE_MAX_PAYLOAD = 192:
//   4 + 18 * 10 = 184 байта  <=  192
//
// hourIdx — индекс часа ОТ БАЗОВОГО, а не абсолютное Unix-время.
// У ESP8266 нет RTC, а NTP не подключён: абсолютное время после
// перезагрузки неизвестно. Индекс от базы переживает перезагрузку и
// однозначно задаёт порядок, а календарную дату восстанавливает UI
// (baseEpochHour + hourIdx), если время когда-то было известно.
struct GraphPage {          // 184 байта
    uint16_t baseHourIdx;   // hourIdx первого агрегата страницы
    uint8_t  count;         // сколько агрегатов заполнено (0..18)
    uint8_t  structureVersion;
    GraphHour h[TH_GRAPH_PAGE_HOURS];
};
#pragma pack(pop)

static_assert(sizeof(GraphHour) == 10, "GraphHour must stay 10 bytes");
static_assert(sizeof(GraphPage) <= STORAGE_MAX_PAYLOAD,
              "GraphPage must fit into STORAGE_MAX_PAYLOAD (192 bytes)");

// Смещение типа записи страницы в диапазоне REC_GRAPH_P0..REC_GRAPH_P7.
static inline uint16_t graphPageType(uint8_t page) {
    return (uint16_t)(REC_GRAPH_P0 + page);
}

// Базовый час. Определяется один раз при первой записи страницы и дальше
// не меняется: он превращает hourIdx в календарное время.



// Версии записей. Поднимаются ТОЛЬКО при смене формата: поля добавляются
// без них нельзя, потому что отбраковка идёт по длине, а не по версии.
#define CYCLE_HISTORY_VERSION   3u
#define SCHEDULE_VERSION        1u
#define MQTT_SETTINGS_VERSION   1u
#define BLE_NAMES_VERSION       2u
#define BLE_NAMES_PREF_BLE      0x80u
#define BLE_NAMES_PREF_IDX_MASK 0x7Fu
#define BLE_NAMES_PREF_NONE     0x7Fu

static_assert(sizeof(ScheduleEntryRecord) == 4,
              "ScheduleEntryRecord must stay 4 bytes (Flash layout)");
static_assert(sizeof(SchedulePayload) == 40,
              "SchedulePayload must stay 40 bytes (Flash layout)");
static_assert(sizeof(SchedulePayload) <= STORAGE_MAX_PAYLOAD,
              "SchedulePayload must fit into STORAGE_MAX_PAYLOAD");
// Настройки MQTT. Размер обязан быть ровно 176: отбраковка записи идёт по
// ДЛИНЕ, и при расхождении настройки MQTT молча терялись бы при чтении.
static_assert(sizeof(MqttSettingsPayload) == 176,
              "MqttSettingsPayload must stay 176 bytes (Flash layout)");
static_assert(sizeof(MqttSettingsPayload) <= STORAGE_MAX_PAYLOAD,
              "MqttSettingsPayload must fit into STORAGE_MAX_PAYLOAD");
// Имена BLE. Размер v2 обязан быть ровно 192 (v1 — 191) и <= 192:
// отбраковка идёт по длине, поэтому v1 читается отдельной структурой.
static_assert(sizeof(BleNameRecord) == 31,
              "BleNameRecord must stay 31 bytes (Flash layout)");
static_assert(sizeof(BleNamesPayload) == 192,
              "BleNamesPayload must stay 192 bytes (v2 Flash layout)");
static_assert(sizeof(BleNamesPayloadV1) == 191,
              "BleNamesPayloadV1 must stay 191 bytes (v1 Flash layout)");
static_assert(sizeof(BleNamesPayload) <= STORAGE_MAX_PAYLOAD,
              "BleNamesPayload must fit into STORAGE_MAX_PAYLOAD");
// [v3] История циклов выросла с 48 до 88 байт. Проверка обязательна: при
// нехватке места в записи отбраковка по длине отбросила бы историю целиком,
// то есть SENSOR_BACKUP остался бы без данных тихо.
// [D-07] Версия 3 добавила начала циклов: 88 -> 128 байт.
static_assert(sizeof(CycleHistoryPayloadV2) == 88,
              "CycleHistoryPayloadV2 must stay 88 bytes (v2 layout, read-only)");
static_assert(sizeof(CycleHistoryPayload) == 128,
              "CycleHistoryPayload must stay 128 bytes (v3, with cycle starts)");
static_assert(sizeof(CycleHistoryPayload) <= STORAGE_MAX_PAYLOAD,
              "CycleHistoryPayload must fit into STORAGE_MAX_PAYLOAD");

// [AUD-026] Размеры остальных записей тоже обязаны быть зафиксированы:
// отбраковка идёт по ДЛИНЕ, поэтому добавление поля в структуру молча
// обнуляло бы запись (сеть, секрет, настройки) — без единого предупреждения
// компилятора и без записи в журнал.
static_assert(sizeof(SettingsPayload) == 24,
              "SettingsPayload must stay 24 bytes (Flash layout)");
static_assert(sizeof(NetworkPayload) == 143,
              "NetworkPayload must stay 143 bytes (Flash layout)");
static_assert(sizeof(RuntimePayload) == 16,
              "RuntimePayload must stay 16 bytes (Flash layout)");
static_assert(sizeof(AuthTokenPayload) == 21,
              "AuthTokenPayload must stay 21 bytes (Flash layout)");
static_assert(sizeof(SensorAddrsPayload) == 49,
              "SensorAddrsPayload must stay 49 bytes (Flash layout)");

static_assert(sizeof(RecordHeader) == 20, "RecordHeader must stay 20 bytes (4-byte aligned)");
static_assert(sizeof(SlotHeader)  == 16, "SlotHeader must stay 16 bytes (4-byte aligned)");

// ---------------------------------------------------------------------------
//  Storage
// ---------------------------------------------------------------------------
struct StorageDiagnostics {
    uint32_t writes = 0;
    uint32_t erases = 0;
    uint32_t rotations = 0;
    uint32_t eraseMsLast = 0;
    uint32_t eraseMsMax = 0;
    uint32_t writeError = 0;
    uint32_t writeErrors = 0;
    uint32_t deferred = 0;
    uint32_t duplicates = 0;
    FlashRetry retry;
    FlashWearInfo wear;
};

class Storage {
public:
    bool begin();

    /** Читает последнее валидное значение типа type в out.
     *
     *  Базовые типы берутся из кэша в ОЗУ. Типы страниц графика
     *  (REC_GRAPH_P0..P7) кэша не имеют и читаются из Flash напрямую:
     *  это экономит ~1.6 КБ ОЗУ, необходимых стеку.
     *  @return true, если запись найдена, CRC валиден и скопирована. */
    bool read(uint16_t type, void* out, size_t len);

    bool exists(uint16_t type) const;

    /** Добавляет запись в журнал. При необходимости переносит данные
     *  на следующий слот (единственный момент со стиранием). */
    bool write(uint16_t type, const void* data, size_t len);

    /** Стирает все слоты. Используется только при factory reset. */
    bool eraseAll();
    void service(uint32_t nowMs);

    // --- Диагностика ---
    uint32_t sequence()   const { return nextSeq_; }
    uint32_t writes()     const { return statWrites_; }
    uint32_t erases()     const { return statErases_; }
    uint32_t rotations()  const { return statRotations_; }
    // Время стирания одного слота, мс: последнее и худшее с момента загрузки.
    // Замер риска R2 (эрэйз на ESP32 медленнее, чем на ESP8266), шаг 11.
    uint32_t eraseMsLast() const { return statEraseMsLast_; }
    uint32_t eraseMsMax()  const { return statEraseMsMax_; }
    uint32_t lastError()  const { return lastError_; }
    uint32_t writeErrors() const { return statWriteErrors_; }
    uint32_t deferredWrites() const { return statDeferredWrites_; }
    uint32_t duplicateWrites() const { return statDuplicateWrites_; }
    uint32_t retryInMs(uint32_t now) const { return retry_.remaining(now); }
    bool     writeFailed() const { return retry_.failed(); }
    const FlashWearInfo& wearInfo() const { return wear_.info(); }
    StorageDiagnostics diagnostics() const;
    bool     ready()      const { return ready_; }
    uint32_t baseAddr()   const { return base_; }
    uint32_t activeSlot() const { return active_; }

private:
    // Кэш последней записи каждого БАЗОВОГО типа.
    //
    // ОЗУ на ESP8266 крайне ограничено: массив Cache на все 14 типов
    // по 200 байт давал 2800 Б. Вместе с кольцом агрегатов графика это
    // оставляло на стек ~1.5 КБ, и ESP уходил в WDT (rst cause:2) ещё до
    // первого вывода в порт.
    //
    // Поэтому восемь страниц графика (REC_GRAPH_P0..P7) в кэш НЕ входят:
    // они читаются из Flash напрямую через readUncached(). Выигрыш
    // ~1.6 КБ ОЗУ возвращает стек к рабочему объёму.
    //
    // [v3] Расписание кэшируется, хотя его номер 15 и формально он не меньше
    // REC_GRAPH_P0. Правило «кэшируются типы до страниц графика» оказалось
    // слишком узким: rotate() переносит некешируемый тип, читая его как
    // GraphPage, то есть расписание молча потерялось бы при первом же
    // обороте кольца слотов (раз в несколько дней). Теперь решение вынесено
    // в одну функцию, а не размазано по вызывающим.
    //
    // Индекс в массив cache_ — НЕ номер типа: у 15-го типа ячейка 7.
    static uint8_t cacheIndex(uint16_t type) {
        if (type < REC_GRAPH_P0) return (uint8_t)type;      // 0..6: базовые
        if (type == REC_SCHEDULE) return REC_GRAPH_P0;       // 15 -> ячейка 7
        if (type == REC_MQTT)     return REC_GRAPH_P0 + 1;   // 16 -> ячейка 8
#if TH_BLE_USE
        if (type == REC_BLE_NAMES) return REC_GRAPH_P0 + 2;  // 17 -> ячейка 9
#endif
        return 0xFF;                                         // страницы графика
    }
    static bool cacheable(uint16_t type) { return cacheIndex(type) != 0xFF; }

    struct Cache {
        uint8_t  data[STORAGE_MAX_PAYLOAD];
        uint16_t len;
        uint32_t seq;
        uint32_t damagedSeq;
        bool     valid;
    };

    struct SlotInfo {
        bool     headerValid;
        bool     appendable;   // хвост слота свободен (0xFF)
        uint32_t baseSeq;
        uint32_t maxSeq;
        uint32_t endOffset;    // конец последней валидной записи
        uint32_t recordCount;
    };

    // --- журнал ---
    bool     scanSlot(uint32_t slot, SlotInfo& info);
    bool     validateRange() const;
    bool     appendRecord(uint16_t type, const void* data, size_t len);
    void     cacheRecord(uint16_t type, const void* data, size_t len, uint32_t seq);
    bool     rotate(uint16_t type, const void* data, size_t len);
    void     loadSlots();
    bool     startMutation();
    bool     finishMutation(bool ok);
    void     publishDiagnostics();
    bool     writeSlotHeader(uint32_t slot, uint32_t baseSeq);
    bool     tailIsErased(uint32_t slot, uint32_t fromOffset) const;
    // При переносе страниц отличаем отсутствующую запись от ошибки чтения.
    bool     readUncached(uint16_t type, void* out, size_t len, bool* ioError = nullptr);

    // --- низкий уровень ---
    // Всё обращение к флешу идёт через port::flashJournal(), который адресует
    // область журнала СМЕЩЕНИЯМИ ОТ ЕЁ НАЧАЛА, а не физическими адресами.
    // Поэтому slotAddr() — это просто арифметика слотов, одинаковая на всех
    // платформах; где физически лежит область, решает реализация в src/port/.
    // Раньше здесь был вычет TH_FLASH_MAP_BASE, потому что ESP.flash* на
    // ESP8266 принимают смещения относительно 0x40200000. Этот вычет переехал
    // в port::FlashJournal для ESP8266 и для ESP32 был бы бессмыслен.
    bool     flashRead(uint32_t off, void* dst, size_t len) const;
    bool     flashWrite(uint32_t off, const void* src, size_t len);
    bool     flashEraseSlot(uint32_t slot, uint32_t replacementSeq = 0);
    void     journalState(uint32_t& base, uint32_t& mask) const;
    /** Смещение слота ОТ НАЧАЛА ОБЛАСТИ ЖУРНАЛА. */
    uint32_t slotAddr(uint32_t slot) const {
        return slot * TH_NVS_SECTOR_SIZE;
    }

    static uint32_t crc32(const void* data, size_t len);

    // --- состояние ---
    // Кэш для типов 0..REC_GRAPH_P0-1: настройки, адреса датчиков,
    // история циклов, сеть, runtime-состояние и токен аутентификации.
    // Страницы графика (REC_GRAPH_P0..P7) сюда не входят: они читаются
    // из Flash напрямую, см. cacheable().
    //
    // Массив занимает (REC_GRAPH_P0 + 1) * sizeof(Cache). Именно отказ от кэша
    // страниц графика (экономия ~1.6 КБ) вернул стек к рабочему объёму и
    // вывел ESP из бесконечного WDT — поэтому расширять кэш нужно с
    // осторожностью. REC_AUTH_TOKEN = 6 добавил ровно одну ячейку (+196 Б),
    // [v3] добавил ещё одну (+196 Б) на расписание. Это доли процента от
    // свободной кучи, но следующая ячейка будет стоить того же, поэтому новые
    // типы по-прежнему стоит держать НЕкешируемыми, если их не нужно читать
    // на каждом HTTP-запросе.
    bool     ready_ = false;
    uint32_t base_ = 0;      // физический баз области NVS (только для журнала)
    uint32_t nextSeq_ = 1;
    int16_t  active_ = -1;
    SlotInfo slots_[TH_NVS_SLOT_COUNT];
    // Ячейка 0..6 — базовые типы, ячейка 7 — расписание (REC_SCHEDULE),
    // ячейка 8 — MQTT (REC_MQTT). Страницы графика не хранятся: читаются из
    // Flash напрямую. REC_MQTT кэшируется по той же причине, что и расписание:
    // rotate() не умеет переносить некешируемый тип, кроме страниц графика.
    Cache    cache_[REC_GRAPH_P0 + 2 + (TH_BLE_USE ? 1 : 0)];

    uint32_t statWrites_ = 0;
    uint32_t statErases_ = 0;
    uint32_t statRotations_ = 0;
    uint32_t statEraseMsLast_ = 0;
    uint32_t statEraseMsMax_ = 0;
    uint32_t statWriteErrors_ = 0;
    uint32_t statDeferredWrites_ = 0;
    uint32_t statDuplicateWrites_ = 0;
    uint32_t lastError_ = 0;
    FlashRetry retry_;
    FlashWear wear_;
    StorageDiagnostics diagnostics_;
};

// Единственный экземпляр NVS-журнала.
Storage& storage();

} // namespace th

// ВАЖНО: закрываем УРОВЕНЬ упаковки, открытый выше для RecordHeader и
// SlotHeader. Без этого #pragma pack(1) протекает во все заголовки,
// которые включают storage.h (settings.h, history.h, thermostat.h), и
// далее в классы, объявленные после них, — например port::WsServer.
// Упакованные классы получают другие sizeof и смещения, что приводит к
// порче памяти и перезагрузке ESP ещё до первого вывода в порт
// (симптом: rst cause:2, отсутствие баннера THERMOSTAT START).
#pragma pack(pop)

// [PLAN_SENSOR_HOTSWAP] Реестр датчиков обязан занимать ровно столько, сколько
// указано в комментарии структуры: Storage::read() отбрасывает запись по
// ДЛИНЕ, и любое расхождение превращает обновление прошивки в потерю привязок
// датчиков. static_assert ловит это на этапе сборки, а не на стенде.
static_assert(sizeof(th::SensorAddrsPayload) == 49,
              "SensorAddrsPayload must stay 49 bytes (v2 sensor registry)");
static_assert(sizeof(th::SensorAddrsPayload) <= STORAGE_MAX_PAYLOAD,
              "SensorAddrsPayload must fit into STORAGE_MAX_PAYLOAD");

// Версия реестра датчиков. Поднимается только при смене ФОРМАТА записи; поля
// добавляются без неё нельзя, потому что отбраковка идёт по длине.
#define SENSOR_ADDRS_VERSION 2u

#endif // TH_STORAGE_H
