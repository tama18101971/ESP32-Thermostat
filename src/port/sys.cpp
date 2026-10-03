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

#else  // ESP32 / ESP32-C3

uint32_t sysFreeHeap() { return (uint32_t)esp_get_free_heap_size(); }
void     sysRestart()  { esp_restart(); }

#endif

} // namespace port
