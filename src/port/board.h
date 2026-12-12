/**
 * port/board.h — выводы и активные уровни.
 *
 * ЗАЧЕМ ЭТОТ СЛОЙ, А НЕ ПРЯМОЙ digitalWrite.
 *
 * 1) Активный уровень. Реле управляется активным уровнем, который различается
 *    между платами. Раньше активность была зашита в код: safety.cpp писал LOW
 *    как «реле выключено», а web.cpp писал LOW как «светодиод включён». Одна
 *    и та же команда значила противоположное в двух файлах, и плата с активным
 *    высоким реле была бы собрана «вроде бы правильно» и не работала.
 *    Теперь уровень задаёт сборка (TH_RELAY_ACTIVE_LOW / TH_STATUS_LED_ACTIVE_LOW),
 *    а код говорит «реле включено» / «реле выключено».
 *
 * 2) Бут-страпинги. Требование из config.h — реле физически не может включиться
 *    на этапе загрузки чипа. Для этого пин реле обязан быть НЕ страпинговым.
 *    Списки страпингов различаются принципиально:
 *      ESP8266: GPIO0, GPIO2, GPIO15
 *      ESP32:   GPIO0, GPIO2, GPIO5, GPIO12
 *      ESP32-C3: GPIO2, GPIO8, GPIO9  (GPIO9 выбирает напряжение флеша)
 *    Раньше это было записано как static_assert(TH_RELAY_PIN == 16, "...ESP8266
 *    boot strap..."), то есть проверка называла конкретные пины ESP8266 и
 *    срабатывала при любой смене платы. Теперь проверка спрашивает список
 *    страпингов у платформы (src/port/<платформа>/strap_pins.h), и тот же
 *    static_assert на каждой плате говорит «реле на страпинговом пине» и
 *    называет платформу.
 *
 * ЧТО НЕ ДЕЛАЕТСЯ. Никаких analog*, attachInterrupt и прочих периферий:
 * в проекте их нет ни разу (проверено), и заглушки под них были бы
 * непроверяемым кодом.
 */
#ifndef TH_PORT_BOARD_H
#define TH_PORT_BOARD_H

#include <stdint.h>

#include "target.h"

// Список страпингов включается ЗДЕСЬ, а не в board.cpp, потому что он нужен
// на этапе компиляции: static_assert требует constexpr-функцию, определённую
// до точки использования. Объявления здесь было бы недостаточно.
#if defined(TH_PLATFORM_ESP8266)
#  include "esp8266/strap_pins.h"
#elif defined(TH_PLATFORM_ESP32)
#  include "esp32/strap_pins.h"
#endif

namespace port {

#if defined(TH_PLATFORM_ESP8266)
using esp8266::isStrapPin;
#elif defined(TH_PLATFORM_ESP32)
using esp32::isStrapPin;
#endif

/** Пины, участвующие в процедуре загрузки. Вызывается только из
 *  static_assert, поэтому и она constexpr. */
constexpr bool isStrapPinForBoard(uint8_t gpio) { return isStrapPin(gpio); }

/** Пины, запрещённые для реле именно потому, что они страпинговые.
 *  Термостат греет помещение, и ошибка здесь стоит дороже, чем опечатка. */
constexpr bool relayPinIsForbidden() { return isStrapPinForBoard(TH_RELAY_PIN); }

/** Инициализация выводов и принудительное выключение реле.
 *
 *  Вызывается ПЕРВЫМ в setup() (main.cpp -> safety::begin()), до создания
 *  Thermostat и до всего прочего. Пины реле и светодиода переводятся в
 *  выход и выставляются в состояние «реле выключено, светодиод погашен».
 *
 *  На ESP8266 светодиод активен низ, и GPIO2 обязан быть LOW при загрузке —
 *  состояние «погашен» совпадает с требованием загрузчика. На плате с
 *  активным высоким светодиодом это уже не так, и за это отвечает
 *  TH_STATUS_LED_ACTIVE_LOW, а не код.
 */
void boardInit();

/** Управление реле. on = true означает «реле включено» независимо от
 *  электрического уровня. Единственная функция в проекте, которой разрешено
 *  трогать пин реле кроме boardInit().
 *
 *  Инвариант [BUG-001]: пин и логическое состояние thermostat().relayState()
 *  обязаны меняться вместе. Поэтому здесь нет отдельного «аварийного
 *  выключения» — этим занимается Thermostat::applyLatch(). */
bool boardSetRelay(bool on);  // true, если применено запрошенное состояние

/** Временная аппаратная защёлка реле для OTA. Включение защёлки и запись OFF
 *  сериализованы с boardSetRelay(), поэтому уже выполняющийся цикл регулятора
 *  не сможет выставить GPIO обратно в ON после OTA-команды. */
void boardSetRelayInhibited(bool inhibited);

// Timer runs in the platform system task, outside the thermostat loop.
void boardArmRelayWatchdog(uint32_t timeoutMs);
void boardFeedRelayWatchdog();
bool boardRelayWatchdogTripped();

/** Управление индикаторным светодиодом. on = true означает «светодиод горит». */
void boardSetLed(bool on);

/** Уникальный идентификатор микросхемы, 4 байта.
 *
 *  Нужен генератору токена аутентификации и генератору пароля точки доступа
 *  (auth.cpp). На ESP8266 это ESP.getChipId(); на ESP32 — младшие 3 байта
 *  MAC-адреса интерфейса Wi-Fi STA.
 *
 *  ВНИМАНИЕ, ЭТО МЕНЯЕТ СЕКРЕТ У КАЖДОГО УСТРОЙСТВА ПРИ ПЕРЕНОСЕ ПРОШИВКИ
 *  НА ДРУГУЮ ПЛАТФОРМУ. Так и должно быть: секрет привязан к микросхеме, а
 *  не к алгоритму. Но владельцу придётся заново прочитать токен из журнала
 *  и внести его в Web UI. Это следствие переноса, а не дефект.
 *
 *  Первые три байта результата совпадают с первыми тремя байтами MAC STA на
 *  обеих платформах, потому что на ESP8266 chip ID и есть эти байты. Именно
 *  поэтому токен выводится только в журнал, а не в открытый /api/status.
 */
void boardChipId(uint8_t out[4]);

} // namespace port

// ---------------------------------------------------------------------------
//  Компиляционная гарантия безопасности загрузки.
//
//  Этот assert — смысловой, а не формальный: он охраняет требование
//  «реле физически не может включиться на этапе загрузки чипа» (config.h).
//  Он остаётся здесь, а не удаляется при переносе на другую плату.
// ---------------------------------------------------------------------------
static_assert(port::relayPinIsForbidden() == false,
              "TH_RELAY_PIN is a boot-strap pin of this platform: a heating "
              "relay must never sit on a pin that decides boot mode or flash "
              "voltage. Check the strap-pin list for this platform and pick "
              "another GPIO.");

static_assert(TH_RELAY_PIN != TH_ONEWIRE_PIN,
              "Relay and 1-Wire must not share a pin.");

static_assert(TH_RTC_SDA_PIN != TH_RTC_SCL_PIN,
              "I2C SDA and SCL must not share a pin.");

static_assert(TH_RTC_SDA_PIN != TH_ONEWIRE_PIN,
              "I2C SDA and 1-Wire must not share a pin.");

static_assert(TH_RTC_SCL_PIN != TH_ONEWIRE_PIN,
              "I2C SCL and 1-Wire must not share a pin.");

#if TH_STATUS_LED_USE
static_assert(TH_STATUS_LED_PIN != TH_RELAY_PIN,
              "Status LED and relay must not share a pin.");
#endif

// ---------------------------------------------------------------------------
//  Зеркало реле (второй котёл). Макрос задаётся только там, где зеркало есть
//  (сейчас — env:esp32-c3); guard обязателен именно в этой форме: неопределённый
//  макрос в #if читается препроцессором как 0, и голый #if TH_RELAY2_PIN >= 0
//  «включил» бы пин 0 — страпинг на всех платформах.
// ---------------------------------------------------------------------------
#if defined(TH_RELAY2_PIN) && TH_RELAY2_PIN >= 0
static_assert(port::isStrapPinForBoard(TH_RELAY2_PIN) == false,
              "TH_RELAY2_PIN is a boot-strap pin of this platform: the mirror "
              "relay must never sit on a pin that decides boot mode or flash "
              "voltage. Check the strap-pin list for this platform and pick "
              "another GPIO.");

static_assert(TH_RELAY2_PIN != TH_RELAY_PIN,
              "Mirror relay and relay must not share a pin.");

static_assert(TH_RELAY2_PIN != TH_ONEWIRE_PIN,
              "Mirror relay and 1-Wire must not share a pin.");

static_assert(TH_RELAY2_PIN != TH_RTC_SDA_PIN,
              "Mirror relay and I2C SDA must not share a pin.");

static_assert(TH_RELAY2_PIN != TH_RTC_SCL_PIN,
              "Mirror relay and I2C SCL must not share a pin.");

#  if TH_STATUS_LED_USE
static_assert(TH_RELAY2_PIN != TH_STATUS_LED_PIN,
              "Mirror relay and status LED must not share a pin.");
#  endif
#endif

#endif // TH_PORT_BOARD_H
