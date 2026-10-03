/**
 * port/net_headers.h — подключает платформенные заголовки сети и OTA.
 *
 * ЗАЧЕМ ОТДЕЛЬНЫЙ ФАЙЛ, А НЕ #if В web.cpp.
 *
 * Правило проекта: #if по платформе допустим только в src/port/. Причина не в
 * эстетике. Платформенная связность в этом проекте API-уровневая, и если
 * разнести её по исходникам, то через полгода её нельзя будет ни найти, ни
 * перечислить: разбирать придётся весь каталог. Здесь ровно одно место,
 * где названы платформенные заголовки, и по нему видно, что именно различается.
 *
 * ЧТО РАЗЛИЧАЕТСЯ И ПОЧЕМУ:
 *   ESP8266: класс WiFi называется ESP8266WiFi, HTTP-сервер ESP8266WebServer,
 *            mDNS в ESP8266mDNS.h, а объект OTA — класс Updater, объявленный в
 *            Updater.h.
 *   ESP32:   те же сущности называются WiFi, WebServer, ESPMDNS.h, а OTA —
 *            класс UpdateClass в Update.h.
 * Имена методов совпадают, поэтому меняются только заголовки.
 *
 * LittleFS подключается одинаково на обеих платформах, поэтому вынесен из
 * сюда и включается вызывающим кодом.
 *
 * ЧТО ЗДЕСЬ ПОКА НЕТ (см. Шаги 6-7 плана). Сейчас используются СИНХРОННЫЕ
 * ESP8266WebServer/WiFi-вызовы, потому что вся потоковая выдача написана
 * вручную поверх сырого сокета. При переводе на ESPAsyncWebServer этот файл
 * добавит #include <ESPAsyncWebServer.h> и <AsyncWebSocket.h>, а web.cpp
 * перестанет обращаться к g_server.client() напрямую.
 */
#ifndef TH_PORT_NET_HEADERS_H
#define TH_PORT_NET_HEADERS_H

#include "target.h"

#if defined(TH_PLATFORM_ESP8266)
#  include <ESP8266WiFi.h>
#  include <ESP8266WebServer.h>
#  include <ESP8266mDNS.h>
#  include <Updater.h>
#else
#  include <WiFi.h>
#  include <WebServer.h>
#  include <ESPMDNS.h>
#  include <Update.h>
#endif

namespace port {

/** Тип HTTP-сервера, одинаковый для обеих платформ.
 *
 *  Ядра называют его по-разному: ESP8266WebServer на ESP8266 и WebServer
 *  на ESP32. Здесь это имя выравнивается один раз, чтобы остальной код
 *  говорил «сервер», а не «сервер такой-то платформы».
 *
 *  ВНИМАНИЕ, ЧТО ЭТО НЕ ДЕЛАЕТ. Одного переименования класса недостаточно,
 *  чтобы web.cpp собрался на обеих платформах. Различаются ещё и:
 *    * collectHeaders() — есть только у ESP8266 (нужна там, где ядро не
 *      разбирает все заголовки; на ESP32 разбирает, и обход не нужен);
 *    * setContentLength(CONTENT_LENGTH_UNKNOWN) — на ESP32 чанковой отдачи
 *      с этим вызовом нет;
 *    * клиентский сокет, доступный обработчику, — на ESP8266 это
 *      ESP8266WebServer::client(), и именно он используется для ручной
 *      выдачи в g_txBuf.
 *  Полный переход на ESPAsyncWebServer (Шаг 6 плана) снимает и эти
 *  расхождения разом. До него этот псевдоним закрывает только имя класса,
 *  чтобы следующий список ошибок был честным, а не кашей из-за одного слова.
 */
#if defined(TH_PLATFORM_ESP8266)
using HttpServer = ::ESP8266WebServer;
#else
using HttpServer = ::WebServer;
#endif

} // namespace port

#endif // TH_PORT_NET_HEADERS_H
