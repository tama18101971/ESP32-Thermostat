/**
 * websocket.h — минимальный WebSocket-сервер (RFC 6455, только исходящие
 *                текстовые кадры + обработка close/ping от клиента).
 *
 * ПОЧЕМУ СВОЯ РЕАЛИЗАЦИЯ:
 *   Готовой библиотеки ESP8266WebSocketServer нет ни в ядре ESP8266,
 *   ни в реестре PlatformIO (репозиторий Links2004 удалён), а тянуть
 *   ESPAsyncWebServer ради одной рассылки — лишняя зависимость в проекте,
 *   где критична предсказуемость. Термостату не нужны permessage-deflate,
 *   фрагментация и бинарные протоколы — нужен только поток JSON.
 *
 *   Сервер не принимает сообщений от клиента, кроме ping/close, поэтому
 *   парсер входящих кадров намеренно минимален.
 *
 * Использует base64::encode() и sha1() из ядра ESP8266.
 */
#ifndef TH_WEBSOCKET_H
#define TH_WEBSOCKET_H

#include <Arduino.h>
#include <ESP8266WiFi.h>

namespace th {

class WebSocketServer {
public:
    static const uint8_t MAX_CLIENTS = 4;
    static const uint16_t WS_PORT    = 81;

    WebSocketServer() : server_(WS_PORT) {}

    /** Запуск сервера (по умолчанию порт 81). */
    bool begin(uint16_t port = WS_PORT);

    /** Остановка сервера и разрыв всех клиентов.
     *  Нужна при смене режима Wi-Fi: ESP8266 пересоздаёт сетевой стек,
     *  и слушающий сокет, созданный до переключения, перестаёт работать. */
    void stop();

    /** Обслуживание: accept + чтение/отправка. Не блокирует. */
    void loop();

    uint16_t clientCount() const { return count_; }

    /** Рассылка текстового кадра всем подключённым клиентам. */
    void broadcastText(const char* text);

private:
    struct Client {
        WiFiClient sock;
        bool       handshaked = false;
        uint32_t   lastMs     = 0;
        uint8_t    rxLen      = 0;
        uint8_t    rx[128];
    };

    void acceptNew();
    void service(uint8_t i);
    bool handshake(uint8_t i);
    bool sendFrame(uint8_t i, uint8_t opcode, const uint8_t* payload, size_t len);
    void drop(uint8_t i);

    WiFiServer server_;
    Client     clients_[MAX_CLIENTS];
    uint8_t    count_ = 0;
};

} // namespace th

#endif // TH_WEBSOCKET_H
