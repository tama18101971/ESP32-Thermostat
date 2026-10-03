/**
 * time.cpp — реализация port/time.h.
 *
 * Различие платформ в итоге свелось к ОДНОМУ: откуда берётся метка времени,
 * измеренная NTP-сервером.
 *
 *   ESP8266 — готовый геттер ядра sntp_get_current_timestamp().
 *   ESP32   — lwip в этой версии такого геттера не отдаёт, поэтому метку
 *             приносит колбэк sntp_set_time_sync_notification_cb(),
 *             вызываемый из задачи таймера ESP-IDF.
 *
 * Всё остальное (configTime с тремя серверами, settimeofday) совпадает, и
 * подробности этого совпадения разобраны в port/time.h.
 */
#include "time.h"
#include "target.h"
#include "log.h"

#include <string.h>

#if defined(TH_PLATFORM_ESP8266)
#  include <Arduino.h>
#  include <sys/time.h>
// sntp_get_current_timestamp() — из SDK-заголовка tools/sdk/include/sntp.h;
// time.h его не подтягивает. Объявление «легаси-NОС-SDK», в lwip2 его нет,
// поэтому включается именно этот заголовок, а не lwip/apps/sntp.h.
#  include <sntp.h>
#else
#  include <Arduino.h>
#  include <sys/time.h>
// esp_sntp.h из lwip: объявляет sntp_set_time_sync_notification_cb().
// Второй путь в include не нужен — Arduino подключает lwip сам.
#  include <esp_sntp.h>
#endif

namespace port {

#if defined(TH_PLATFORM_ESP8266)

// ---------------------------------------------------------------------------
//  ESP8266 — всё родное
// ---------------------------------------------------------------------------

void timeSetSystem(int64_t epochUtc) {
    struct timeval tv;
    tv.tv_sec  = (time_t)epochUtc;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
}

void timeRequestSntp(const char* const* servers, size_t count) {
    // Ядро принимает до трёх серверов и перебирает их само.
    // configTime() требует ровно три указателя, поэтому список короче трёх
    // добивается повторением: пустой сервер сломал бы перебор.
    const char* s1 = (servers && count > 0) ? servers[0] : "pool.ntp.org";
    const char* s2 = (servers && count > 1) ? servers[1] : s1;
    const char* s3 = (servers && count > 2) ? servers[2] : s1;

    // Смещение намеренно 0: ядро применяет его к localtime(), а местное время
    // в проекте считается самостоятельно из настройки utcOffsetMin. Если бы
    // здесь стояло смещение, часы и настройка разошлись бы на глаз:
    // в /api/status было бы одно, в localtime() другое.
    configTime(0, 0, s1, s2, s3);
}

uint32_t timeSntpStamp() { return (uint32_t)sntp_get_current_timestamp(); }

#else  // ESP32 / ESP32-C3

// ---------------------------------------------------------------------------
//  ESP32
// ---------------------------------------------------------------------------

// Метка, измеренная сервером, и защита от гонки с обработчиком.
//
// Гонка реальна: sntp_set_time_sync_notification_cb() вызывается из задачи
// таймера ESP-IDF, то есть параллельно с loop(), а читает значение Clock.
// Значение — 32-битное целое, поэтому даже несинхронизированные чтение и
// запись дадут одно из двух значений, а НИКОГДА не «полуслово». Значит
// критическая секция здесь не нужна: она защищала бы от несуществующей
// опасности ценой двух вызовов на каждый ответ.
static uint32_t s_lastStamp = 0;

static void onSntpSync(struct timeval* tv) {
    // Единственное место на ESP32, где значение приходит из другой задачи.
    // Обработчик НЕ трогает состояние Clock и даже не читает его — только
    // запоминает метку. Решение «считать ли это ответом» принимает clock.cpp,
    // сопоставляя значение с меткой момента запроса, и это решение принимается
    // в его темпе и в его потоке.
    if (tv == nullptr) return;
    s_lastStamp = (uint32_t)tv->tv_sec;
}

void timeSetSystem(int64_t epochUtc) {
    struct timeval tv;
    tv.tv_sec  = (time_t)epochUtc;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
}

void timeRequestSntp(const char* const* servers, size_t count) {
    const char* s1 = (servers && count > 0) ? servers[0] : "pool.ntp.org";
    const char* s2 = (servers && count > 1) ? servers[1] : s1;
    const char* s3 = (servers && count > 2) ? servers[2] : s1;

    // Колбэк ставится ДО configTime(): он перезапускает клиент, и ответ может
    // прийти уже после возврата, но установка обработчика после запроса
    // создала бы окно, в котором первый ответ прошёл бы мимо.
    //
    // Смысл колбэка разобран в clock.cpp, пункт 5 tick(): без него единственным
    // признаком синхронизации осталось бы расхождение системного времени с
    // ходом millis(), а оно молчит ровно тогда, когда ответ СОВПАЛ с тем, что
    // уже стояло, — то есть у устройства с исправным RTC признак не появился бы
    // никогда.
    sntp_set_time_sync_notification_cb(onSntpSync);

    configTime(0, 0, s1, s2, s3);
}

uint32_t timeSntpStamp() { return s_lastStamp; }

#endif // TH_PLATFORM_*

} // namespace port
