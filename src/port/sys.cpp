/**
 * sys.cpp — реализация sys.h.
 *
 * Различие платформ здесь настоящее: на ESP8266 функции живут в объекте ESP
 * (класс Esp), на ESP32 — свободные функции ESP-IDF с другими именами.
 * Отсюда #if, и отсюда же необходимость самого слоя: без него эти имена
 * разошлись бы по main.cpp, api.cpp и web.cpp.
 */
#include "sys.h"
#include "target.h"

#if defined(TH_PLATFORM_ESP8266)
#  include <ESP8266WiFi.h>
#else
#  include <esp_system.h>
#endif

namespace port {

#if defined(TH_PLATFORM_ESP8266)

uint32_t sysFreeHeap() { return ESP.getFreeHeap(); }
void     sysRestart()  { ESP.restart(); }

bool sysRestartSafeFromHandler() {
    // [BUG-056] Обработчик web-слоя выполняется в loop(), send() ядра
    // синхронный — ответ уже вылит в сокет к моменту возврата.
    return true;
}

const char* sysPlatformName() { return "esp8266"; }

#else  // ESP32 / ESP32-C3

uint32_t sysFreeHeap() { return (uint32_t)esp_get_free_heap_size(); }
void     sysRestart()  { esp_restart(); }

bool sysRestartSafeFromHandler() {
    // [BUG-056] Обработчик идёт в задаче AsyncTCP, send() только ставит
    // ответ в очередь; рестарт прямо здесь выльет неотправленный ответ.
    return false;
}

const char* sysPlatformName() { return "esp32"; }

#endif

} // namespace port
