# MQTT / Home Assistant

Интеграция термостата с Home Assistant через MQTT с автообнаружением
(MQTT Discovery). Работает на **ESP32 и ESP32-C3**. На ESP8266 MQTT **выключен
сборкой** (`-D TH_MQTT_USE=0`, env:esp8266): аппаратная проверка 17.10.2026
показала, что с MQTT свободная куча ESP8266 проседает ниже рабочего порога
(1840..2376 Б при пороге 3072) и под нагрузкой портится поток `/api/status`.
Решение владельца — MQTT только на ESP32/C3; разбор — `OPEN_ISSUES.md` §25.

## 1. Главный инвариант

Регуляция и расписание работают **автономно при полном отсутствии сети, брокера
и HA**. MQTT — часть LEVEL 2 (интерфейс), как Web UI: он не влияет на управление
реле ни при каких условиях. Обрыв брокера, недоступность HA, выключенный
маршрутизатор не меняют поведение отопления.

**MQTT выключен по умолчанию** (адрес брокера пуст). У ненастроенного устройства
поведение прошивки прежнее — попыток подключения нет вовсе, память под MQTT не
выделяется.

## 2. Библиотека и совместимость

Используется `256dpi/MQTT@2.5.3` (ядро lwmqtt, MQTT 3.1.1), версия закреплена в
`platformio.ini` для ESP32 и ESP32-C3. Библиотека:

* публикует payload **произвольной длины** (с 2.5.2) — write-буфер держит только
  заголовок и топик, поэтому discovery-залп не требует временного буфера;
* даёт колбэк без `String`-аллокаций (`onMessageAdvanced`, сырой `char[]`), что
  важно на ESP8266;
* ограничивает **все** операции (включая connect) таймаутом — прошивка задаёт
  1000 мс (`TH_MQTT_OP_TIMEOUT_MS`);
* позволяет явно отбрасывать входящие сообщения больше read-буфера со счётчиком
  (`dropOverflow(true)` / `droppedMessages()`).

Команды **никогда не применяются в колбэке**: колбэк только разбирает сообщение
(чистый парсер `src/mqtt/mqtt_cmd.h`) и кладёт команду в общую очередь
(`src/web/command_queue.h`), которую разбирает `loop()`. Подтверждение — это
публикация ФАКТИЧЕСКОГО состояния из снимка, а не эхо принятого значения.

## 3. Идентификация

* `device_id = "th_" + 8 hex` младших байт MAC (`port::boardChipId`). Стабилен
  для платы, но меняется при переносе прошивки между платформами.
* Корень топиков: `th/<device_id>/...`.
* Discovery-топик: `<prefix>/<component>/<device_id>_<entity>/config`,
  `<prefix>` по умолчанию `homeassistant`.
* `unique_id = <device_id>_<entity>`. Одна `device`-секция на все сущности, так
  что в HA это **одно устройство**. Имя устройства — `Thermostat <chip-id>`
  (например, `Thermostat 10cab100`): у нескольких плат имена уникальны, иначе HA
  добавил бы суффиксы `_2` к сущностям и показал два одинаковых устройства.

## 4. Топики

| Топик | Направление | Retained | Содержимое |
|---|---|---|---|
| `th/<id>/availability` | device→ | да | `online` / `offline` (LWT) |
| `th/<id>/temp/state` | device→ | нет | отфильтрованная температура регулятора |
| `th/<id>/sensor0/state`, `sensor1/state` | device→ | нет | показания DS18B20 по каналам |
| `th/<id>/setpoint/state` | device→ | нет | ручная уставка |
| `th/<id>/setpoint/set` | →device | нет | `{"value":10.0..30.0}` (или голое число) |
| `th/<id>/active_setpoint/state` | device→ | нет | действующая уставка (расписание/ручная) |
| `th/<id>/auto_mode/state`, `/set` | ↔ | нет | `ON`/`OFF` — регулирование |
| `th/<id>/schedule_enabled/state`, `/set` | ↔ | нет | `ON`/`OFF` |
| `th/<id>/relay/state` | device→ | нет | `ON`/`OFF` — выход реле |
| `th/<id>/mode/state` | device→ | нет | `NORMAL` / `SENSOR_BACKUP` / `SAFE` / `BOOT` |
| `th/<id>/schedule_state/state` | device→ | нет | `off` / `active` / `no-time` / `unverified-time` |
| `th/<id>/sensor0_ok/state`, `sensor1_ok/state` | device→ | нет | `ON`/`OFF` — канал онлайн |
| `th/<id>/latch_no_data/state` | device→ | нет | `ON`/`OFF` — защёлка «нет данных» |
| `th/<id>/clock_valid/state` | device→ | нет | `ON`/`OFF` — время известно |
| `th/<id>/sensor_backup/state` | device→ | нет | `ON`/`OFF` — режим SENSOR_BACKUP |
| `th/<id>/uptime/state` | device→ | нет | секунды с загрузки |
| `th/<id>/free_heap/state` | device→ | нет | свободная куча, байты |
| `th/<id>/rssi/state` | device→ | нет | RSSI Wi-Fi, dBm |
| `th/<id>/event` | device→ | нет | `{"type","sev","up","t","seq"}` |

Топики команд (`/set`) устройство **никогда не публикует** — только слушает.

У `number.setpoint` есть ВТОРАЯ тема доступности `th/<id>/setpoint/available`
(`online`/`offline`), помимо темы устройства: пока расписание включено, ручная
уставка на реле не влияет, поэтому сущность переводится в `unavailable` (в
discovery — `availability` из двух тем, `availability_mode: all`). Остальные
сущности используют только тему доступности устройства.

Состояния **не retained**: устройство публикует их при подключении, при изменении
(diff, 1 Гц) и ПОЛНЫМ залпом раз в 60 с (`TH_MQTT_TELEMETRY_MS`). Полный
периодический залп обязателен: начальный залп уходит раньше, чем HA успевает
подписаться на state-топики, поэтому без него неизменные сущности (relay, mode,
setpoint, clock_valid) оставались в HA как `unknown` (дефект [MQ-2] §25).

Невалидные показания (`temperature`/`sensor0`/`sensor1` при отсутствии данных —
`temperatureValid`/`sensor0Valid`/`sensor1Valid` = false) публикуются литералом
`None` → HA показывает `unknown`. Пустой payload HA при числовом `device_class`
игнорирует, поэтому `0.00` оставался бы как «настоящий» 0 °C (дефект [MQ-5] §25).

## 5. Сущности Home Assistant

| Компонент | Entity | Топик состояния | Примечание |
|---|---|---|---|
| `sensor` | Temperature | `temp/state` | device_class temperature, °C |
| `sensor` | Sensor 0 / 1 | `sensor0/state`, `sensor1/state` | °C |
| `sensor` | Active setpoint | `active_setpoint/state` | °C |
| `number` | Setpoint | `setpoint/state` + `/set` | min 10, max 30, step 0.5; недоступен при включённом расписании |
| `switch` | Regulation | `auto_mode/state` + `/set` | регулирование вкл/выкл |
| `switch` | Schedule | `schedule_enabled/state` + `/set` | расписание вкл/выкл |
| `binary_sensor` | Relay | `relay/state` | power |
| `sensor` | Mode | `mode/state` | |
| `sensor` | Schedule state | `schedule_state/state` | |
| `binary_sensor` | Sensor backup | `sensor_backup/state` | problem |
| `binary_sensor` | Sensor 0/1 online | `sensor0_ok/state`, `sensor1_ok/state` | diagnostic, connectivity |
| `binary_sensor` | Latch no data | `latch_no_data/state` | diagnostic, problem |
| `binary_sensor` | Clock valid | `clock_valid/state` | diagnostic, connectivity |
| `sensor` | Uptime | `uptime/state` | diagnostic, duration |
| `sensor` | Free heap | `free_heap/state` | diagnostic |
| `sensor` | WiFi RSSI | `rssi/state` | diagnostic, signal_strength |
| `event` | Event | `event` | см. §7 |

`climate`-сущности **нет намеренно**: прошивка не различает нагрев/охлаждение
как пользовательские режимы (один выход реле; фазы SENSOR_BACKUP — внутренняя
механика), а расписание перебивает ручную уставку. Имитировать неподдерживаемые
режимы нельзя.

## 6. Команды и ограничения

| Команда | Топик | Payload | Ограничение |
|---|---|---|---|
| Уставка | `setpoint/set` | `{"value":X}` или `X` | зажим 10…30 (как HTTP); NaN — отказ |
| Регулирование | `auto_mode/set` | `ON`/`OFF` (`1`/`0`) | bool |
| Расписание | `schedule_enabled/set` | `ON`/`OFF` (`1`/`0`) | только включение; точки не трогает |

Всё остальное — read-only. Управление GPIO/регистрами не предоставляется.

**Уставка и расписание.** HA пишет ту же РУЧНУЮ уставку, что и Web UI. При
активном расписании она хранится, но действует точка расписания (существующая
семантика). Текущее состояние видно в `schedule_state` — по нему автоматизация в
HA может сама блокировать `number`.

**Retained-команды.** Включатели идемпотентны. Дополнительно входящие сообщения,
пришедшие в окно `TH_MQTT_SUB_GRACE_MS` (500 мс) после (пере)подписки,
отбрасываются — защита от stale retained-команды сразу после ребута устройства.

## 7. События

Публикуются на **переходе** состояния (дубли подавлены), в топик
`th/<id>/event`:

`boot`, `mode_safe`, `mode_backup`, `mode_recovered`, `sensor_lost`,
`sensor_restored`, `sensor_stuck`, `clock_lost`, `clock_restored`,
`wifi_restored`, `mqtt_restored`.

Payload: `{"type":"...","sev":"info|warn|alarm","up":<секунды>,"t":<epoch>,"seq":<n>}`.
Событие `boot` дополнительно несёт поле `"reason"` — причину последней
перезагрузки (`port::sysResetReason()`), один из токенов: `power_on`,
`external`, `software_restart`, `hardware_watchdog`, `software_watchdog`,
`interrupt_watchdog`, `task_watchdog`, `other_watchdog`, `exception`,
`brownout`, `sdio`, `deep_sleep`, `unknown`. Токены едины для ESP8266 и ESP32.

Тип и важность берутся из единого словаря `ha::eventTable` (`src/mqtt/ha_discovery.h`)
— из него же строится список `event_types` в discovery-конфиге, поэтому список и
фактически отправляемые события не могут разъехаться. `boot` объявляется один раз
за загрузку — на первом успешном подключении (раньше устройство опубликовать
ничего не может).

События живут в кольце на 8 записей в ОЗУ на время недоступности брокера и
сбрасываются при восстановлении связи. **В Flash события не пишутся**:
обесточивание устройство сообщить не может, а износ Flash ради истории, которую
HA и так ведёт, не оправдан. Детекция длительной недоступности — на стороне HA
(по `availability`/LWT).

## 8. Настройка брокера и HA

1. Настройки → «MQTT / Home Assistant»: адрес брокера, порт, при необходимости
   пользователь и пароль, префикс discovery, галочка «включить MQTT».
2. В HA должен быть настроен MQTT-брокер (интеграция MQTT). Discovery включён по
   умолчанию; если префикс изменён, укажите его в интеграции.
3. Через несколько секунд сущности появятся под одним устройством
   `th_<chip id>`.

REST: `GET /api/mqtt` — открытый маршрут (состояние, без пароля),
`PUT /api/mqtt` — за токеном (`X-Auth-Token`), как прочие изменяющие запросы.

## 9. Ограничения

* **Нет TLS.** Только локальный брокер в доверенной сети; трафик не шифруется.
* **Пароль брокера не покидает устройство**: ни `GET /api/mqtt`, ни Web UI его не
  отдают (только признак `hasPassword`).
* **Обесточивание не сообщается** (см. §7).
* **Проверка в реальном HA** — за владельцем: код, сборки и нативные тесты
  готовы, но сценарии HA и замер кучи на ESP8266 — на железе.
* Сборка без MQTT: `-D TH_MQTT_USE=0` (библиотека не линкуется).

## 10. Где что лежит

| Файл | Назначение |
|---|---|
| `src/mqtt/mqtt.{h,cpp}` | менеджер: connect/backoff/LWT/подписки/публикации/события |
| `src/mqtt/ha_discovery.h` | чистый конструктор discovery-конфигов (нативно тестируется) |
| `src/mqtt/mqtt_cmd.h` | чистые парсеры: реквизиты брокера и входящие команды |
| `src/web/command_ring.h` | кольцо команд (один слот payload) |
| `src/web/json_scan.h` | минимальный разбор JSON |
| `include/config.h` | `TH_MQTT_*` |
| `src/storage/storage.h` | `REC_MQTT` (тип 16) |
| `src/settings/settings.{h,cpp}` | ОЗУ-копия и отложенная запись настроек MQTT |
