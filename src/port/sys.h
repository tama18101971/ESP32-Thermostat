/**
 * port/sys.h — системные вызовы: свободная куча и перезагрузка.
 *
 * ЗАЧЕМ. ESP.getFreeHeap() и ESP.restart() существуют только на ESP8266.
 * На ESP32 это esp_get_free_heap_size() и esp_restart(). Прямой вызов
 * означал бы #ifdef в логике (main.cpp, api.cpp, web.cpp), то есть платформа
 * проникла бы в код, который о ней ничего не знает.
 *
 * СМЫСЛОВОЕ РАЗЛИЧИЕ, О КОТОРОМ НУЖНО ЗНАТЬ. На ESP8266 getFreeHeap()
 * отдаёт ОДИН общий остаток. На ESP32 то же самое, но остаётся 300-500 КБ
 * вместо 15 КБ у ESP8266, поэтому порог TH_HEAP_LOW_WARN, откалиброванный по
 * ESP8266, на ESP32 сработал бы сразу и молчал бы в лог. Потому порог и
 * задаётся сборкой (TH_HEAP_LOW_WARN в build_flags), а не константой здесь.
 */
#ifndef TH_PORT_SYS_H
#define TH_PORT_SYS_H

#include <stdint.h>

namespace port {

/** Свободная куча в байтах. Значение, пригодное для сравнения с порогом
 *  TH_HEAP_LOW_WARN из config.h. */
uint32_t sysFreeHeap();

/** Перезагрузка чипа.
 *
 *  Вызывается только после явных flush() всего, что живёт в ОЗУ
 *  (settings, cycleHistory, schedule, graphHistory) — иначе последние
 *  изменения настроек будут потеряны.
 *
 *  На ESP32 перезагрузка НЕ отменяет откат OTA: образ, загруженный как
 *  кандидат, после рестарта считается неподтверждённым, и загрузчик вернёт
 *  предыдущий. Подтверждение делает port::otaMarkValid() — см. port/ota.h. */
void sysRestart();

} // namespace port

#endif // TH_PORT_SYS_H
