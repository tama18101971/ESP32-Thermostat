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

bool        wifiConnected();
int8_t      wifiRssi();
const char* wifiIp();
const char* wifiHostname();
bool        fsMounted();          // доступна ли файловая система LittleFS
uint16_t    wsClients();

/** [A-H2] Продлить срок OTA-блокировки реле.
 *  Вызывается из потока загрузки прошивки: пока файл идёт, управление
 *  нагревателем возвращать рано. */
void        otaUploadProgress();

} // namespace web
} // namespace th

#endif // TH_WEB_H
