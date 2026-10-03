/**
 * http.cpp — реализация port/http.h.
 */
#include "http.h"
#include "target.h"

namespace port {

// ---------------------------------------------------------------------------
//  1) Сокет текущего запроса
// ---------------------------------------------------------------------------
// Статический экземпляр нужен потому, что вызывающий код держит ССЫЛКУ на
// сокета весь ответ (writeChunked пишет прямо в него порциями). Значит ссылка
// должна вести на объект с временем жизни больше вызова обработчика.
//
// Присваивание копирует сам сокет (дескриптор), а не его содержимое, поэтому
// писать через полученный объект можно столько же, сколько писал через
// исходный. Копия нужна на ESP32, где client() возвращает значение; на
// ESP8266 достаточно взять ссылку как есть.
static WiFiClient s_client;

WiFiClient& httpRawClient(HttpServer& server) {
#if defined(TH_PLATFORM_ESP8266)
    return server.client();
#else
    s_client = server.client();
    return s_client;
#endif
}

// ---------------------------------------------------------------------------
//  2) Шифрование сети
// ---------------------------------------------------------------------------
WifiSecurity wifiScanSecurity(int index) {
#if defined(TH_PLATFORM_ESP8266)
    return (WiFi.encryptionType(index) != ENC_TYPE_NONE)
             ? WifiSecurity::kSecured : WifiSecurity::kOpen;
#else
    return (WiFi.encryptionType(index) != WIFI_AUTH_OPEN)
             ? WifiSecurity::kSecured : WifiSecurity::kOpen;
#endif
}

// ---------------------------------------------------------------------------
//  3) Ошибка OTA
// ---------------------------------------------------------------------------
const char* otaErrorString() {
#if defined(TH_PLATFORM_ESP8266)
    static String s;                 // на ESP8266 API возвращает String
    s = Update.getErrorString();
    return s.c_str();
#else
    // errorString() возвращает const char*, поэтому копия не нужна.
    return Update.errorString();
#endif
}

// ---------------------------------------------------------------------------
//  4) Обслуживание mDNS
// ---------------------------------------------------------------------------
void mdnsPoll() {
#if defined(TH_PLATFORM_ESP8266)
    // На ESP8266 отправка ответов другим участникам сети выполняется вручную:
    // без этого mDNS-ответы не рассылаются после появления в сети.
    MDNS.update();
#else
    // На ESP32 mDNS обслуживает ESP-NETIF, отдельного вызова не требуется.
#endif
}

} // namespace port
