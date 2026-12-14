/**
 * web.h — Уровень 2: пользовательский интерфейс.
 *
 *   Wi-Fi (STA) + mDNS + HTTP + WebSocket + REST API + Web UI
 *
 * КРИТИЧЕСКОЕ ТРЕБОВАНИЕ [SPEC §21, §29]:
 *   Этот модуль НЕ ВЛИЯЕТ на Thermostat Core. Он только читает снимки
 *   состояния через Thermostat API и вызывает методы API. Управление
 *   реле не зависит ни от Wi-Fi, ни от WebSocket, ни от HTTP-клиентов.
 *
 * Никаких блокирующих вызовов: connect/disconnect выполняются конечным
 * автоматом, HTTP-обработчики только читают ОЗУ и ставят флаги.
 */
#ifndef TH_WEB_H
#define TH_WEB_H

#include <Arduino.h>

namespace th {
namespace web {

/** Инициализация сервера и автомата Wi-Fi. Не блокирует. */
bool begin();

/** Обслуживание. Вызывается каждый проход loop(). */
void loop();

/** Выполнить команды, оставленные сетевыми обработчиками.
 *
 *  Вызывается из loop() ПЕРЕД ядром регулятора, чтобы команда, меняющая
 *  уставку или расписание, была видена регулятору в том же проходе.
 *
 *  На ESP8266 обработчики идут в том же потоке, что и loop(), и очереди
 *  фактически нет: команда выполняется следующим же проходом. На ESP32
 *  обработчики ESPAsyncWebServer идут в задаче AsyncTCP, и очередь — это
 *  единственное, что не даёт им писать в состояние термостата из чужого
 *  потока. Подробности — command_queue.h. */
void serviceCommands();

bool        wifiConnected();
int8_t      wifiRssi();
const char* wifiIp();
const char* wifiHostname();
/** Идёт ли скан сетей: BLE-скан на это время приостанавливается. */
bool        wifiScanInProgress();
bool        fsMounted();          // доступна ли файловая система LittleFS
uint16_t    wsClients();
bool        otaUiIdentity(uint8_t digest[32], bool& present);
bool        otaVerifyRunningUi();
bool        otaHttpStarted();
void        otaSetBootStatus(const char* phase, bool allowUpdates);
void        otaReportHealth(uint32_t minHeap, uint32_t maxGap, uint32_t bootExit);

/** [A-H2] Продлить срок OTA-блокировки реле.
 *  Вызывается из потока загрузки прошивки: пока файл идёт, управление
 *  нагревателем возвращать рано. */
void        otaUploadProgress();

} // namespace web
} // namespace th

#endif // TH_WEB_H
