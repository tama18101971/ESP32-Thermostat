/**
 * port/fs.h — монтирование файловой системы Web UI.
 *
 * ЗАЧЕМ ОТДЕЛЬНЫЙ ШОВ, ЕСЛИ `LittleFS.h` ПОДКЛЮЧАЕТСЯ ОБЕИМИ ПЛАТФОРМАМИ.
 *
 * Именно из-за этого его и не было. До 03.10.2026 здесь считалось, что
 * LittleFS «подключается одинаково на обеих платформах» (так и написано в
 * net_headers.h), и `web.cpp` вызывал `LittleFS.begin()` напрямую. На ESP8266
 * это верно: у него файловая система одна, она и есть весь доступный флеш.
 *
 * На ESP32 флеш разбит НА РАЗДЕЛЫ, и ядро ищет раздел по МЕТКЕ. Метка берётся
 * из `CONFIG_LITTLEFS_PARTITION_LABEL`, а `LittleFS.begin()` без аргументов
 * подставляет туда `"spiffs"`. Раздел в partitions.csv назван `littlefs`, и
 * поиск не находил ничего:
 *
 *   E esp_littlefs: partition "spiffs" could not be found.
 *   E esp_littlefs: Failed to initialize LittleFS.
 *   E LittleFS.cpp:95 begin(): Mounting LittleFS failed! Error: 261
 *   LittleFS mount failed - Web UI unavailable.
 *
 * То есть на ESP32 Web UI просто не отдавался, а прошивка продолжала работать и
 * выглядела исправной: API отвечал, точка доступа поднималась, `/` уходил в
 * запасную страницу. Железо единственный источник истины здесь и сработало.
 *
 * ПОЧЕМУ НЕ ПЕРЕИМЕНОВАТЬ РАЗДЕЛ В `spiffs`. Это сработало бы в одну строку и
 * действительно так делают в примерах Arduino, но здесь раздел назван
 * `littlefs`, и подпись у него LittleFS. Метка `spiffs` у литила бы читаться
 * как «здесь SPIFFS», а это ровно тот тип расхождения между именем и смыслом,
 * который проект в остальных местах не допускает. Имя раздела — это данные
 * partitions.csv, а не флаги компиляции; подменять его ради чужого дефолта
 * означало бы переименовать ради согласия с чужим значением по умолчанию.
 *
 * ЧТО ЗДЕСЬ НАМЕРЕННО НЕТ. Форматирование при неудаче: `formatOnFail = false`.
 * Раздел, который не смонтировался, нельзя молча перезаписать — сначала надо
 * понять почему. И заголовок объявлен, а не определён здесь, потому что
 * web.cpp работает с объектом `LittleFS` напрямую (файлы,.exists, open), и
 * подменять его типом-обёрткой значило бы затронувать всю раздачу контента.
 */
#ifndef TH_PORT_FS_H
#define TH_PORT_FS_H

#include "target.h"

#include <LittleFS.h>

namespace port {

/** Метка раздела с LittleFS в partitions.csv.
 *
 *  Должна совпадать с колонкой Name строки `littlefs`. Это единственное
 *  платформенное значение в монтировании: ESP8266 меток разделов не знает.
 */
static const char* const FS_PARTITION_LABEL = "littlefs";

/** Базовый путь внутри раздела и число одновременных файлов.
 *
 *  Оба значения — дефолты ядра ESP32. Проставлены явно, чтобы отличие от
 *  ESP8266 читалось, а не обнаруживалось при смене версии ядра.
 */
static const char* const FS_BASE_PATH  = "/littlefs";
static const int         FS_MAX_OPEN   = 10;

/** Смонтировать LittleFS. true — файловая система доступна.
 *
 *  На ESP8266 аргументов нет вовсе: там целый флеш и одна файловая система.
 *  На ESP32 передаётся метка раздела — без неё ядро ищет "spiffs" и не находит
 *  ничего, см. заголовок файла.
 */
inline bool fsBegin() {
#if defined(TH_PLATFORM_ESP8266)
    (void)FS_PARTITION_LABEL;
    (void)FS_BASE_PATH;
    (void)FS_MAX_OPEN;
    return LittleFS.begin();
#else
    return LittleFS.begin(false, FS_BASE_PATH, (uint8_t)FS_MAX_OPEN,
                          FS_PARTITION_LABEL);
#endif
}

} // namespace port

#endif // TH_PORT_FS_H