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
    // Максимальная длина Sec-WebSocket-Key по RFC 6455 (база64 от 16 байт).
    static const int      WS_MAX_KEY_LEN = 32;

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
    // Сколько ждём завершения заголовков рукопожатия, мс. Клиент, который
    // не дослал запрос за это время, отключается (см. service()).
    static const uint32_t HANDSHAKE_TIMEOUT_MS = 300;

    struct Client {
        WiFiClient sock;
        bool       handshaked = false;
        uint32_t   lastMs     = 0;

        // uint16_t, а не uint8_t: длина буфера 512 не представима в
        // одном байте. При uint8_t счётчик физически не мог достигнуть
        // размера буфера, и проверка «заголовки не поместились» становилась
        // недостижимой — компилятор это показывал как
        // «comparison is always true/false».
        uint16_t   rxLen      = 0;

        // Размер буфера задан реальным браузерным запросом, а не «на глаз».
        // Chrome и Safari шлют User-Agent, Accept, Accept-Language,
        // Accept-Encoding и Sec-WebSocket-* — вместе это 250..500 байт.
        // При 128 байтах заголовки не помещались: handshake() доходил до
        // «буфер полон» и возвращал false, пока клиент не отваливался по
        // таймауту. Браузер видел разрыв соединения ДО ответа 101 и
        // сообщал ERR_CONNECTION_RESET, повторяя попытку бесконечно.
        //
        // Тот же буфер используется для входящих кадров (ping/close), но
        // они малы, а переполнение там обрабатывается сбросом rxLen.
        uint8_t    rx[512];

        // [BUG-014] Накопление заголовков рукопожатия между проходами
        // loop(). Раньше handshake() крутил delay(1) до 300 мс прямо в
        // петле; теперь функция возвращает управление сразу и продолжает
        // на следующем проходе. Счётчик хранится здесь, а не отдельно,
        // чтобы состояние клиента оставалось в одном месте.
        uint16_t   hsLen      = 0;
    };

    void acceptNew();
    void service(uint8_t i);
    /** Возвращает true, когда рукопожатие завершено (в этом же вызове). */
    bool handshake(uint8_t i);
    /** true, если в буфере накопился конец заголовков «\r\n\r\n». */
    static bool hsComplete(const uint8_t* buf, uint16_t len);
    bool sendFrame(uint8_t i, uint8_t opcode, const uint8_t* payload, size_t len);
    void drop(uint8_t i);

    WiFiServer server_;
    Client     clients_[MAX_CLIENTS];
    uint8_t    count_ = 0;
};

} // namespace th

#endif // TH_WEBSOCKET_H
