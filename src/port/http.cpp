/**
 * http.cpp — реализация port/http.h.
 *
 * Файл разделён на три части:
 *   1) обёртки, одинаковые на обеих платформах по смыслу (сокет, шифрование
 *      сети, ошибка OTA, mDNS) — каждая закрывает ОДНО расхождение;
 *   2) ветка ESP32: ESPAsyncWebServer. Свой сервер, своя задача, свой способ
 *      отдать файл;
 *   3) ветка ESP8266: ESP8266WebServer и ручной движок потока.
 *
 * Части 2 и 3 не смешиваются: они отвечают за разные способы доставки байт и
 * для каждой платформы нужна ровно одна.
 */
#include "http.h"
#include "target.h"
#include "config.h"
#include "fs.h"     // FS_PARTITION_LABEL — метка раздела для U_SPIFFS [BUG-058]
#include "log.h"
#include "sys.h"   // sysFreeHeap() — ради TH_HTTP_STREAM_DIAG

#include <LittleFS.h>
#include <atomic>

#if !defined(TH_PLATFORM_ESP8266)
#include <ESPAsyncWebServer.h>
#include <WebResponseImpl.h>
// otaPendingVerify()/otaMarkValid() — статусы образа и подтверждение отката.
#include <esp_ota_ops.h>
#endif

namespace port {

bool serverRestartOnModeChange() {
#if defined(TH_PLATFORM_ESP8266)
    // Только ESP8266: там listening-сокет не переживает смену режима Wi-Fi.
    // На ESP32 перезапуск не нужен и actively вредит, см. объявление в http.h.
    return true;
#else
    return false;
#endif
}

bool serverSelfCheckPossible() {
#if defined(TH_PLATFORM_ESP8266)
    // Измерено на стенде 04.10.2026: соединение с собственным адресом не
    // устанавливается ни при 100 мс, ни при 2000 мс, при живом сервере.
    // Проверять сервер изнутри на этой платформе нечем.
    return false;
#else
    // Тот же стенд: `Self-test: TCP to self OK`.
    return true;
#endif
}


// ===========================================================================
//  1) Обёртки, общие для обеих платформ
// ===========================================================================

// Статический экземпляр нужен потому, что вызывающий код держит ССЫЛКУ на
// сокет весь ответ (writeChunked пишет прямо в него порциями). Значит ссылка
// должна вести на объект с временем жизни больше вызова обработчика.
//
// Присваивание копирует сам сокет (дескриптор), а не его содержимое, поэтому
// писать через полученный объект можно столько же, сколько писал через
// исходный. Копия нужна на ESP32, где client() возвращает значение; на
// ESP8266 достаточно взять ссылку как есть.
static WiFiClient s_client;

static Server* s_server = nullptr;

Server* currentServer() { return s_server; }

WiFiClient& httpRawClient(HttpServer& server) {
#if defined(TH_PLATFORM_ESP8266)
    return server.client();
#else
    s_client = server.client();
    return s_client;
#endif
}

WifiSecurity wifiScanSecurity(int index) {
#if defined(TH_PLATFORM_ESP8266)
    return (WiFi.encryptionType(index) != ENC_TYPE_NONE)
             ? WifiSecurity::kSecured : WifiSecurity::kOpen;
#else
    return (WiFi.encryptionType(index) != WIFI_AUTH_OPEN)
             ? WifiSecurity::kSecured : WifiSecurity::kOpen;
#endif
}

// Сканирование сетей. На ПЛАТФОРМЕ различается только то, что при отказе
// esp_wifi_scan_start() ядро ESP32 НЕ ставит ни один бит состояния, то есть
// следующий scanComplete() вернёт -2, а не «идёт». На ESP8266 тот же контракт
// (-1 идёт / -2 отказ) задан макросами WIFI_SCAN_RUNNING/WIFI_SCAN_FAILED,
// поэтому реализация одна; различается только то, что видно в журнале.
//
// [DEBUG] Код возврата печатается при каждом старте. Без него отказ чипа
// неотличим от «сетей ноль»: предыдущая правка порта читала журнал и решила,
// что скан на ESP32 «не завершается», хотя отказ по коду виден сразу.
WifiScanState wifiScanBegin(unsigned maxMsPerChannel) {
    WiFi.scanDelete();               // освобождаем память прошлого скана
#if defined(TH_PLATFORM_ESP8266)
    // У ESP8266 scanNetworks(bool async, bool show_hidden, channel, ssid) —
    // параметра max_ms_per_chan в API НЕТ, и срок скана задаёт сам чип.
    (void)maxMsPerChannel;
    const int code = (int)WiFi.scanNetworks(/*async=*/true, /*show_hidden=*/false);
#else
    const int code = (int)WiFi.scanNetworks(/*async=*/true, /*show_hidden=*/false,
                                            /*passive=*/false,
                                            /*max_ms_per_chan=*/maxMsPerChannel);
#endif
    LOG_I("WIFI", "scan: begin code=%d mode=0x%02X", code,
          (unsigned)WiFi.getMode());
    return (code == WIFI_SCAN_FAILED) ? WifiScanState::kFailed
                                      : WifiScanState::kRunning;
}

// Счётчик хранится здесь, а не перечитывается через scanComplete(): повторный
// вызов после завершения на ESP32 вернул бы -2 (внутренний отсчёт времени
// истёк), и число найденных сетей потерялось бы ровно там, где его читают.
static int s_scanCount = 0;

WifiScanState wifiScanPoll() {
    const int code = (int)WiFi.scanComplete();
    if (code == WIFI_SCAN_FAILED)  return WifiScanState::kFailed;
    if (code == WIFI_SCAN_RUNNING) return WifiScanState::kRunning;
    s_scanCount = code;
    return WifiScanState::kDone;
}

int wifiScanCount() { return s_scanCount; }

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

// Счётчик принятого образа. Обнуляется началом сессии (otaBegin/otaBeginFs),
// растёт из otaWrite(). Живёт в шве, а не в web.cpp: «сколько принято» —
// состояние загрузчика, и читать его полезно и из loop() при отладке по UART
// [шаг 7 плана порта, п. 4]. Значение — байты, ПЕРЕДАННЫЕ загрузчику, а не
// полученные по сети: при отказе write() разница видна сразу.
static size_t s_otaWritten = 0;

bool otaBegin(size_t sizeHint) {
    s_otaWritten = 0;
#if defined(TH_PLATFORM_ESP8266)
    // [BUG-053b] Раньше здесь был Update.begin(sizeHint), где sizeHint — это
    // размер ЗАПРОСА (Content-Length), а не файла: ядро на UPLOAD_FILE_START
    // заполняет upload().totalSize = 0 (это счётчик принятого), точный размер
    // файла неизвестен ДО приёма, а begin с неточным размером давал
    // «Aborted» на end(false) — именно то, что наблюдалось на стенде.
    //
    // Теперь — как в эталонном ESP8266HTTPUpdateServer из состава ядра:
    // begin(maxSketchSpace), то есть с МАКСИМАЛЬНЫМ доступным местом, а
    // фактический размер образа фиксируется в otaEnd() через Update.end(true).
    // Безопасность прежней проверки «не записать обрывок» сохраняется другим
    // путём: eboot-команда пишется ТОЛЬКО при успешном end(), поэтому обрыв
    // загрузки оставляет нетронутой текущую прошивку, а проверка размера
    // файла по факту приёма — в web.cpp на стадии kEnd.
    (void)sizeHint;
    const uint32_t maxSketchSpace =
        (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
    const bool ok = Update.begin(maxSketchSpace);
    // [AUD-013] Загрузчик не должен остаться «занятым»: end() без аргументов
    // сбрасывает состояние сессии (_abort() -> _reset()), и следующая попытка
    // обновления снова может начаться. На ESP8266 у Update нет abort() — end()
    // делает то же (Updater.cpp: _abort() -> _reset()).
    if (!ok) Update.end();
    return ok;
#else
    (void)sizeHint;
    const bool ok = Update.begin(UPDATE_SIZE_UNKNOWN);
    // [AUD-013] Начало приёма не удалось — состояние загрузчика обязано быть
    // сброшено. Иначе он остаётся «занятым» (_size > 0), и ВСЕ следующие
    // попытки обновления отвергаются молча: Update.begin() в этом состоянии
    // возвращает false, НЕ ставя код ошибки, — клиент видел «Ошибка
    // обновления / No Error», и обновить устройство по сети было уже нельзя
    // (стенд 20.10.2026: .105 и .168 после сорванной загрузки).
    if (!ok) Update.abort();
    return ok;
#endif
}

bool otaBeginExact(size_t size) {
#if defined(TH_PLATFORM_ESP32)
    s_otaWritten = 0;
    return Update.begin(size);
#else
    return false;
#endif
}

bool otaBeginFs(size_t sizeHint) {
    s_otaWritten = 0;
#if defined(TH_PLATFORM_ESP8266)
    // Образ файловой системы на ESP8266 пишется В ЖИВУЮ FS-ОБЛАСТЬ
    // (Updater.cpp: ATOMIC_FS_UPDATE не определён — updateStartAddress =
    // FS_start). Секторами владеет LittleFS, поэтому перед первым стиранием
    // монтирование обязано быть снято вызывающим (otaFsPrepare в web.cpp):
    // иначе файловый кэш/журнал напишет в стёртые секторы посреди приёма.
    // Размер задаём точно: free space здесь не существует — область ровно
    // [FS_start, FS_end), и лишний размер = UPDATE_ERROR_SPACE.
    (void)sizeHint;
    const uint32_t fsBytes = (uint32_t)(FS_end - FS_start);
    const bool ok = Update.begin(fsBytes, U_FS);
    // [AUD-013] То же, что и для прошивки (см. комментарий в otaBegin()).
    if (!ok) Update.end();
    return ok;
#else
    // [BUG-058] Образ FS на ESP32 идёт в раздел с подтипом spiffs по метке
    // FS_PARTITION_LABEL ("littlefs" в partitions.csv). UPDATE_SIZE_UNKNOWN
    // здесь раскрывается в размер раздела (Updater.cpp:159-160), и begin
    // отвергает файл крупнее — но наш собственный порог TH_OTA_FS_MAX_SIZE
    // проверяется раньше и даёт внятное сообщение.
    (void)sizeHint;
    const bool ok = Update.begin(UPDATE_SIZE_UNKNOWN, U_SPIFFS, -1, 0,
                                port::FS_PARTITION_LABEL);
    // [AUD-013] То же, что и для прошивки: неудачное начало приёма не должно
    // оставлять загрузчик занятым — иначе следующая попытка отвергается молча.
    if (!ok) Update.end();
    return ok;
#endif
}

bool otaFsProfileMatches(const uint8_t* imagePrefix, size_t size) {
    // LittleFS stores block_size and block_count at byte offsets 24 and 28
    // in the superblock. Those fields are in the first 32 bytes, unlike the
    // root-directory filename marker: on the ESP8266 image its metadata is
    // in the second 8 KiB block (offset 8392), too late to stage safely in
    // the small ESP8266 heap before erasing the live filesystem.
    if (!imagePrefix || size < 32) return false;
    const auto readLe32 = [](const uint8_t* p) -> uint32_t {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    };
    const uint32_t blockSize = readLe32(imagePrefix + 24);
    const uint32_t blockCount = readLe32(imagePrefix + 28);
#if defined(TH_PLATFORM_ESP8266) && TH_FLASH_LAYOUT_ID == 2
    constexpr uint32_t kExpectedBlockSize = 8192;
#elif defined(TH_PLATFORM_ESP32) && TH_FLASH_LAYOUT_ID == 1
    constexpr uint32_t kExpectedBlockSize = 4096;
#else
    return false;
#endif
    return blockSize == kExpectedBlockSize &&
           blockCount == (TH_OTA_FS_MAX_SIZE / kExpectedBlockSize) &&
           (TH_OTA_FS_MAX_SIZE % kExpectedBlockSize) == 0;
}

bool otaEnd() {
#if defined(TH_PLATFORM_ESP8266)
    // [BUG-053b] true = «размер считать по фактически принятому», как в
    // эталонном ESP8266HTTPUpdateServer. evenIfRemaining=false здесь был бы
    // бессмыслен: sizeHint на ESP8266 — размер ЗАПРОСА, а не файла, и сверка
    // против него отвергла бы нормально принятый образ («Aborted»). Защиту
    // от мусорного образа дают: _verifyEnd() ядра (magic/flash-size в
    // заголовке), проверка размера файла по факту в web.cpp и то, что
    // eboot-команда пишется только при успехе.
    return Update.end(true);
#else
    return Update.end(false);
#endif
}

void otaFsFinish() {
    // [BUG-058] После успешной записи образа FS. На ESP8266 записан РОВНО
    // размер образа (begin получал полный размер области; write шёл с начала
    // FS), остаток области мог остаться со старого содержимого — ядро
    // eboot-перелива не делает (ATOMIC_FS_UPDATE выключен), но LittleFS
    // сам разметит пустое место. Ничего дополнительного не требуется.
    // На ESP32 конец записи = содержимое раздела. Отмонтирование делает
    // вызывающий (он же его делал перед begin).
}

size_t otaWrite(const uint8_t* data, size_t len) {
    // Снятие константности здесь, в одном месте: Update.write() принимает
    // uint8_t*, а данные принадлежат приёмнику запроса и не меняются писателем.
    const size_t wrote = Update.write(const_cast<uint8_t*>(data), len);
    s_otaWritten += wrote;
    return wrote;
}

size_t otaWritten() { return s_otaWritten; }

void otaAbort() {
    // end() без аргументов: образ неполон, переключения загрузочного раздела
    // не будет — предыдущая прошивка остаётся рабочей. Ровно то, что web.cpp
    // делал прямым Update.end() в ветках отказа; теперь у действия есть имя.
#if defined(TH_PLATFORM_ESP32)
    Update.abort();
#else
    Update.end();
#endif
}

bool otaHasError() { return Update.hasError(); }

bool otaFinished() { return Update.isFinished(); }

bool otaRawBodyAvailable() {
#if defined(TH_PLATFORM_ESP8266)
    // ESP8266WebServer не имеет потокового приёма тела: оно копится целиком
    // в arg("plain"), и для мегабайтного образа это невозможно физически.
    return false;
#else
    return true;
#endif
}

bool otaPendingVerify() {
#if defined(TH_PLATFORM_ESP8266)
    return false;
#else
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (!running) return false;
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK) return false;
    return state == ESP_OTA_IMG_PENDING_VERIFY;
#endif
}

bool otaMarkValid() {
#if !defined(TH_PLATFORM_ESP8266)
    if (!otaPendingVerify()) return false;
    // [Шаг 7 плана порта, причина 2] Подтверждение ПОСЛЕ самопроверки.
    // Ядро Arduino делало бы это само в initArduino() (esp32-hal-misc.c:
    // verifyOta() по умолчанию true), но тогда образ, падающий в setup(),
    // уже помечен валидным и не откатится никогда. Переопределение
    // verifyRollbackLater() (в разделе ESP32 ниже) откладывает подтверждение
    // до этого вызова — см. otaPendingVerify().
    const auto* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK ||
        esp_ota_get_state_partition(running, &state) != ESP_OK || state != ESP_OTA_IMG_VALID) {
        LOG_E("OTA", "could not confirm the running image");
        return false;
    }
    LOG_I("OTA", "image confirmed valid, rollback window closed");
#endif
    return true;
}

void mdnsPoll() {
#if TH_MDNS_USE && defined(TH_PLATFORM_ESP8266)
    // На ESP8266 отправка ответов другим участникам сети выполняется вручную:
    // без этого mDNS-ответы не рассылаются после появления в сети.
    MDNS.update();
#endif
    // TH_MDNS_USE=0 (env:esp8266) или ESP32: опрашивать нечего. На ESP32 mDNS
    // обслуживает ESP-NETIF, отдельного вызова не требуется; при выключенном
    // флаге респондер не запускался — дёргать его Update() нельзя.
}

namespace {

// [BUG-064] Флаг «приём OTA идёт». Живёт в порту, а не в web-слое, потому
// что спрашивает его порт WS (src/port/ws.cpp): слои ходят только в одну
// сторону — web -> port. web::loop() синхронизирует его со стадией OTA и
// защёлкой реле; otaPrepare() выставляет флаг до закрытия WS-клиентов.
//
// Определение ЗДЕСЬ, в общей секции до раздела «2) ESP32»: код ниже
// #if !defined(TH_PLATFORM_ESP8266) на ESP8266 не компилируется вовсе,
// и определения, перенесённые туда «рядом с ответчиком», дали undefined
// reference при линковке esp8266 (поймано этой же правкой на pio run).
std::atomic<bool> s_otaBusy{false};

} // namespace

void setOtaBusy(bool busy) { s_otaBusy.store(busy); }
bool otaBusy() { return s_otaBusy.load(); }

// ===========================================================================
//  2) ESP32 — ESPAsyncWebServer
// ===========================================================================
#if !defined(TH_PLATFORM_ESP8266)

namespace {

// Текущий запрос. Ставится прослойкой перед вызовом обработчика и снимается
// после: обработчики берут состояние запроса через req()/res(), а не через
// аргумент, иначе пришлось бы менять подписи всех 27 маршрутов.
//
// thread_local ОБЯЗАТЕЛЕН, и это не украшение. ESPAsyncWebServer обслуживает
// запросы из нескольких задач AsyncTCP, а глобальная переменная принадлежит
// всем: вторая задача записывает в неё свой запрос поверх первого, и первый
// обработчик читает ЧУЖОЙ запрос — вплоть до ответа не тому клиенту.
// На стенде это выглядело как «сканирование ничего не находит» при полностью
// исправной прошивке, а в журнале вместо маршрута печатался путь чужого
// запроса, то есть Diagnostics показывали несуществующий адрес.
//
// На ESP8266 такой проблемы нет: там обработчики идут из петли, то есть из
// одного потока, и общий s_req — просто способ не менять подписи.
thread_local AsyncWebServerRequest* s_req = nullptr;

// Сокет для мест web.cpp, которые на ESP8266 пишут в него напрямую. На ESP32
// он всегда не подключён: движка потока здесь нет, и код, который к нему
// обращается, увидит «клиент отвалился» и ничего не сделает.
WiFiClient s_deadClient;

// Экземпляр сервера: создаётся первым on(), слушает после begin().
AsyncWebServer* s_async = nullptr;

// Счётчик потерянных заголовков: см. Response::setHeader.
uint8_t s_headersDropped = 0;

WebRequestMethod toVerb(Method m) {
    switch (m) {
        case Method::kPut:  return AsyncWebRequestMethod::HTTP_PUT;
        case Method::kPost: return AsyncWebRequestMethod::HTTP_POST;
        case Method::kHead: return AsyncWebRequestMethod::HTTP_HEAD;
        case Method::kGet:
        default:            return AsyncWebRequestMethod::HTTP_GET;
    }
}

// Текущий запрос — HEAD? Тело ответа на HEAD не отдаётся (RFC 9110), см.
// Response::send и sendStaticFile: заголовки уходят как у GET, тело — пустое.
bool isHeadRequest() {
    return s_req && s_req->method() == AsyncWebRequestMethod::HTTP_HEAD;
}

} // namespace

// [Шаг 7 плана порта, причина 2] Отложить подтверждение OTA-образа.
//
// Ядро Arduino в initArduino() помечает новый образ валидным СРАЗУ (слабая
// verifyOta() возвращает true, esp32-hal-misc.c), то есть ДО setup(): прошивка,
// падающая при инициализации, не откатилась бы никогда, а крутилась бы в
// бесконечном ребуте. Слабая verifyRollbackLater() здесь возвращает true, и
// initArduino() оставляет образ в PENDING_VERIFY. Подтверждает его
// port::otaMarkValid() — после того, как setup() прошёл и петля закрутилась
// (первый проход loop() в main.cpp). Пока образ не подтверждён, любой
// перезапуск возвращает загрузчик на предыдущий раздел.
//
// extern "C" обязателен: объявление в ядре — C-символ, и без него линковщик
// не свяжет переопределение со слабой заглушкой.
extern "C" bool verifyRollbackLater() { return true; }

// Сервер создаётся ПЕРВЫМ же on(), до вызова begin(): поднять его раньше нельзя
// (begin() дёргает lwIP, которая на ESP32 ещё не инициализирована), а отбросить
// маршруты нельзя (on() некуда их положить). Порт берётся из того же
// TH_MDNS_DEFAULT_PORT, что и в web.cpp, и begin() его подтверждает.
static AsyncWebServer* ensureServer() {
    if (!s_async) s_async = new AsyncWebServer(TH_MDNS_DEFAULT_PORT);
    return s_async;
}

// --- Request ---

bool Request::hasHeader(const char* name) const {
    return s_req && s_req->hasHeader(name);
}

String Request::header(const char* name) const {
    if (!s_req) return String();
    return s_req->header(name);
}

// Тело запроса на ESP32 НЕ является набором параметров.
//
// На ESP8266WebServer тело, присланное с Content-Type: application/json,
// разбирается ядром и доступно как параметр "plain"; на ESP8266 так же оно
// лежит в arg("plain"), и это совпадение давно закреплено за всеми 27
// маршрутами.
//
// ESPAsyncWebServer устроен иначе: параметры он собирает только из
// form-urlencoded, а тело с другим Content-Type отдаёт ОДИН РАЗ обработчику
// onBody и больше нигде не хранит (WebRequest.cpp:214-219). Поэтому
// arg("plain") на ESP32 был всегда пуст, и PUT /api/settings отвечал
// 400 «empty body» на вполне корректном запросе — то есть настройки нельзя
// было сохранить в принципе.
//
// БУФЕР ОБЩИЙ, А НЕ thread_local, И ЭТО НЕ ОПТИМИЗАЦИЯ, А ТРЕБОВАНИЕ.
// thread_local на FreeRTOS размещается в СТЕКЕ задачи. У задачи ipc0
// (AsyncTCP) стек 4096 Б, и добавленные 1025 Б вызывали
// «A stack overflow in task ipc0 has been detected» — то есть плата уходила
// в перезагрузку ровно в момент сохранения настроек.
//
// Общий буфер безопасен лишь при одном условии, и оно проверяется явно:
// тело отдаётся только тому запросу, для которого оно начало собираться
// (s_bodyReq). Если две задачи возьмут тела одновременно, второе вытеснит
// первое, и первый запрос получит пустое тело и честный 400 — а НЕ чужие
// данные. Отказ должен быть заметным и безопасным, а не тихо верным.
static char     s_body[TH_HTTP_MAX_BODY + 1] = {0};
static uint16_t s_bodyLen = 0;
static AsyncWebServerRequest* s_bodyReq = nullptr;
constexpr uint16_t kBodyOverflow = 0xFFFF;

static void onRequestBody(AsyncWebServerRequest* r, uint8_t* data, size_t len,
                          size_t index, size_t total) {
    (void)total;
    if (index == 0) {                     // первый кусок — начало тела
        s_bodyLen = 0;
        s_bodyReq = r;
    }
    if (s_bodyReq != r) return;           // тело уже перехвачено другим
    if (s_bodyLen == kBodyOverflow) return;
    if ((uint32_t)s_bodyLen + len > TH_HTTP_MAX_BODY) {
        s_bodyLen = kBodyOverflow;
        return;
    }
    memcpy(s_body + s_bodyLen, data, len);
    s_bodyLen = (uint16_t)(s_bodyLen + len);
    s_body[s_bodyLen] = '\0';
}

static bool bodyAsPlain(const AsyncWebServerRequest* r) {
    return r && s_bodyReq == r && s_bodyLen != 0 && s_bodyLen != kBodyOverflow;
}

bool Request::hasArg(const char* name) const {
    if (!s_req) return false;
    // post=true — «искать среди параметров тела». Именно так на ESP8266 тело
    // PUT лежит под именем "plain", и именно так его ищет web.cpp, то есть
    // имя параметра переносить не нужно.
    if (s_req->hasParam(name, true)) return true;
    // [BUG-058] Query-аргументы на ESP32 живут в _params с _isForm=false
    // (WebRequest.cpp:_addGetParams делает emplace_back(name, value) без
    // form=true), поэтому их ищет hasParam(name, false). Без этой строки
    // /api/update?fs=1 на ESP32 НЕ ВИДЕЛ маркера FS-образа: запрос шёл в
    // прошивку и отвергался порогом прошивки («rejected firmware size
    // 1704156»). На ESP8266 ветка ниже недостижима — там hasArg смотрит
    // и в query, и в тело через ядро.
    if (s_req->hasParam(name, false)) return true;
    return name && strcmp(name, "plain") == 0 && bodyAsPlain(s_req);
}

String Request::arg(const char* name) const {
    if (!s_req) return String();
    const AsyncWebParameter* p = s_req->getParam(name, true);
    if (!p) p = s_req->getParam(name, false);   // query-аргумент, см. hasArg
    if (p) return p->value();
    if (name && strcmp(name, "plain") == 0 && bodyAsPlain(s_req)) {
        return String(s_body, s_bodyLen);
    }
    return String();
}

String Request::uri() const {
    return s_req ? s_req->url() : String();
}

uintptr_t Request::identity() const {
    return reinterpret_cast<uintptr_t>(s_req);
}

void Request::onDisconnect(void (*handler)(uintptr_t)) const {
    if (auto* request = s_req) {
        request->onDisconnect([request, handler]() { handler(reinterpret_cast<uintptr_t>(request)); });
    }
}

Method Request::method() const {
    if (!s_req) return Method::kGet;
    switch (s_req->method()) {
        case AsyncWebRequestMethod::HTTP_PUT:  return Method::kPut;
        case AsyncWebRequestMethod::HTTP_POST: return Method::kPost;
        case AsyncWebRequestMethod::HTTP_HEAD: return Method::kHead;
        default:        return Method::kGet;
    }
}

// --- Response ---

// [P2-1/ESP32] Накопительный режим страницы, собираемой частями.
//
// ЗАЧЕМ. Страница обновления прошивки (~1.9 КБ) и страница-подтверждение
// собираются последовательностью setContentLengthUnknown() → send("") →
// sendContent_P(...) → endChunked(). На ESP8266 это честный chunked-поток
// ядра. На ESP32 так просто нельзя: AsyncWebServerResponse создаётся и
// отправляется в одном вызове send(), «дописывать» отправленное нечем — и
// прежнее решение было заглушкой, из-за чего страница OTA показывалась
// ПУСТОЙ (маленькое окно с одной кнопкой «Закрыть», 06.10.2026).
//
// КАК. В накопительном режиме (включается setContentLengthUnknown())
// тело КОПИТСЯ в String, а endChunked() отправляет его одним обычным
// beginResponse()+send(). Куча отдаёт ~2.5 КБ на время ответа — на ESP32
// это несущественно (SRAM 320 КБ против 50 КБ на ESP8266, ради которых
// и заводился PROGMEM-путь).
namespace {
String  s_pageBody;
int     s_pageCode    = 200;
String  s_pageType;
bool    s_pagePending = false;
} // namespace

// Заголовки, заданные до send().
//
// На ESP8266WebServer sendHeader() копит их в общий буфер _responseHeaders,
// который ядро подставит в СЛЕДУЮЩИЙ ответ. Здесь ответа ещё нет, поэтому
// заголовки копятся здесь же и применяются при сборке ответа. Порядок вызовов
// «setHeader(), затем send()» в обработчиках поэтому даёт тот же результат,
// что и на ESP8266, а не отправляет пустой ответ вместо запрошенного.
struct HeaderSlot { const char* name; const char* value; };
HeaderSlot s_headers[4];

void Response::setHeader(const char* name, const char* value) {
    if (!s_req || s_req->isSent()) return;
    for (auto& h : s_headers) {
        if (!h.name) { h.name = name; h.value = value; return; }
    }
    // Мест четыре, и все четыре используются только в обработчике 401/202.
    // Переполнение молчать нельзя: потерянный заголовок выглядил бы как
    // «аутентификация сломалась», поэтому лишнее просто не добавляется, а
    // счётчик показывает это в журнале при отладке.
    s_headersDropped++;
}

void Response::applyHeaders(AsyncWebServerResponse* r) {
    for (auto& h : s_headers) {
        if (h.name) r->addHeader(h.name, h.value);
    }
    for (auto& h : s_headers) { h.name = nullptr; h.value = nullptr; }
}

// Ответ на HEAD: заголовки как у GET (Content-Length — длина тела GET-ответа),
// само тело не отдаётся (RFC 9110: ответ на HEAD — те же заголовки, что и на
// GET, но без тела). Без этого класса пришлось бы выбирать: лить тело впустую
// (лишний трафик, HEAD /app.js унёс бы весь файл) либо отдавать
// Content-Length: 0 (врал бы о размере ресурса health-check'ам и прокси).
//
// Пишет только заголовки и сразу завершает ответ: _finished() читает _state,
// база доводит запрос до закрытия соединения как у обычного ответа.
class HeadOnlyResponse : public AsyncWebServerResponse {
public:
    HeadOnlyResponse(int code, const char* contentType, size_t contentLength) {
        setCode(code);
        if (contentType && *contentType) setContentType(contentType);
        setContentLength(contentLength);
        addHeader("Connection", "close", false);
    }

    void _respond(AsyncWebServerRequest* request) override {
        String head;
        _assembleHead(head, request->version());
        request->client()->add(head.c_str(), head.length());
        request->client()->send();
        _state = RESPONSE_END;
    }

    bool _sourceValid() const override { return true; }
};

// Ответ на HEAD текущему запросу: заголовки уходят как у GET, тело — нет.
// Возвращает ответ, готовый к applyHeaders() + send(); nullptr — если это не
// HEAD и нужен обычный ответ с телом.
static AsyncWebServerResponse* headOnlyResponse(int code,
                                                const char* contentType,
                                                size_t contentLength) {
    if (!isHeadRequest()) return nullptr;
    return new HeadOnlyResponse(code, contentType, contentLength);
}

void Response::sendStaticHtml(const char* body, size_t length) {
    if (!s_req || s_req->isSent()) return;
    constexpr auto type = "text/html; charset=utf-8";
    auto* response = headOnlyResponse(200, type, length);
    if (!response) {
        response = s_req->beginResponse(200, type, reinterpret_cast<const uint8_t*>(body), length);
    }
    if (!response) return;
    applyHeaders(response);
    s_req->send(response);
}

void Response::send(int code, const char* contentType, const String& body) {
    if (s_pagePending) {
        s_pageCode = code;
        s_pageType = contentType;
        s_pageBody += body;
        return;
    }
    if (!s_req || s_req->isSent()) return;
    AsyncWebServerResponse* r = headOnlyResponse(code, contentType, body.length());
    if (!r) {
        r = s_req->beginResponse(code, String(contentType), body);
    }
    if (!r) return;
    applyHeaders(r);
    // [Шаг 7] Ответ обязан уйти НЕМЕДЛЕННО, даже когда тело запроса ещё не
    // принято (отказ на kStart приёма образа). Обычный send() библиотеки
    // только ПОМЕЩАЕТ ответ в запрос, а пишет его _send() на КОНЦЕ тела
    // (WebRequest.cpp:1261-1277): rejectUpload() к этому моменту закрывает
    // клиента, _send() не выполняется никогда, и клиент видит «пустой ответ»
    // вместо «bad image size» (стенд 15.10, curl: (52) Empty reply).
    // pause() перед send() — штатный приём этой библиотеки: send() у
    // приостановленного запроса пишет ответ сразу и ставит _sent, после чего
    // поздний второй ответ (хвост handleUpdatePost) уже не подменяет первый.
    s_req->pause();
    s_req->send(r);
}

void Response::send(int code, const char* contentType, const char* body) {
    if (s_pagePending) {
        s_pageCode = code;
        s_pageType = contentType;
        s_pageBody += body;
        return;
    }
    // send() ignores a second response without taking ownership of it.
    if (!s_req || s_req->isSent()) return;
    AsyncWebServerResponse* r =
        headOnlyResponse(code, contentType, body ? strlen(body) : 0);
    if (!r) {
        r = s_req->beginResponse(code, String(contentType), String(body));
    }
    if (!r) return;
    applyHeaders(r);
    // См. комментарий в перегрузке выше: немедленная запись ответа.
    s_req->pause();
    s_req->send(r);
}

void Response::sendContent(const char* body) {
    if (s_pagePending) {
        s_pageBody += body;
        return;
    }
    // Вне накопительного режима дописывать нечем (см. [P2-1/ESP32] выше):
    // вызов остаётся пустым, чтобы страница подтверждения показалась
    // пустой, а не зависла — прежнее поведение сохранено.
}

void Response::sendContent_P(const char* body) {
    if (s_pagePending) {
        s_pageBody += body;   // на ESP32 PROGMEM читается обычным указателем
        return;
    }
}

void Response::uploadKeepAlive(uint16_t idleSec) {
    // AsyncWebServer на ESP32 сам закрывает простаивающие соединения,
    // ядерной петли _uploadReadByte здесь нет.
    (void)idleSec;
}

bool Response::clientWritable() {
    // [BUG-055] На ESP32 всегда true: сокет не живёт в объекте (rawClient()
    // - мёртвый клиент, его availableForWrite() возвращает 0 ВСЕГДА после
    // приёма тела), а накопительный режим и так отправит ответ целиком,
    // когда мы завершим его endChunked().
    return true;
}

void Response::endChunked() {
    if (!s_pagePending) {
        // Потоком на ESP32 управляет AsyncWebServer, и он закрывает его сам.
        return;
    }
    s_pagePending = false;
    if (!s_req) return;
    AsyncWebServerResponse* r =
        headOnlyResponse(s_pageCode, s_pageType.c_str(), s_pageBody.length());
    if (!r) {
        r = s_req->beginResponse(s_pageCode, s_pageType, s_pageBody);
    }
    if (!r) return;
    applyHeaders(r);
    s_req->send(r);
    s_pageBody = String();
}

void Response::setContentLengthUnknown() {
    s_pagePending = true;
    s_pageCode    = 200;
    s_pageType    = "text/plain";
    s_pageBody    = String();
}

// ---------------------------------------------------------------------------
//  Потоковая отдача через заполняющий обратный вызов
// ---------------------------------------------------------------------------

bool chunkedStreamAvailable() {
#if defined(TH_PLATFORM_ESP8266)
    return false;
#else
    return true;
#endif
}

bool uiSingleBundle() {
    // ESP32/C3 (data32/): UI грузит шесть модулей отдельными файлами.
    return false;
}

namespace {

// [BUG-067] Токен активного потока. Нужен, чтобы ответ, переживший своё
// соединение, не читал состояние уже начавшегося следующего потока: его
// провайдер видит чужой токен и возвращает 0 (конец СВОЕГО документа).
// 0 — ответ без состояния (HEAD); такие ответы не делят g_stream.
uint32_t s_providerToken = 0;
StreamClosedHandler s_streamClosed = nullptr;

} // namespace

void setChunkedStreamClosedHandler(StreamClosedHandler handler) {
    s_streamClosed = handler;
}

bool beginChunkedStream(int code, const char* contentType,
                        const char* cacheControl, const char* contentEncoding,
                        ContentProvider provider, uint32_t token) {
#if defined(TH_PLATFORM_ESP8266)
    // На ESP8266 потоком управляет web.cpp из петли: ответ нельзя пережить
    // границу обработчика средствами ядра, см. объявление в http.h.
    (void)code; (void)contentType; (void)cacheControl; (void)contentEncoding;
    (void)provider; (void)token;
    return false;
#else
    (void)code;
    if (!s_req || !provider) return false;
    // Токен публикуется ДО ответа: провайдер, вызванный из задачи AsyncTCP,
    // увидит его уже при первом обращении.
    if (token != 0) s_providerToken = token;
    // [BUG-067] Разрыв клиента обязан освободить состояние потока в web.cpp.
    // Провайдер — единственный, кто сообщает «документ окончен»; после RST
    // сетевой стек его больше не зовёт, и без этого уведомления g_stream
    // навсегда остаётся занятым (все GET-API отвечают 503 до перезагрузки).
    // Токен захватывается в лямбду: старое соединение может закрыться уже
    // после старта следующего потока, и тогда трогать его состояние нельзя.
    if (token != 0) {
        const uint32_t streamToken = token;
        s_req->onDisconnect([streamToken]() {
            StreamClosedHandler h = s_streamClosed;
            if (h) h(streamToken);
        });
    }
    // [BUG-052] Ответ БЕЗ обрамления тела: ни Content-Length, ни
    // Transfer-Encoding. Браузер получает полный валидный JSON и НАВСЕГДА
    // ждёт продолжения, потому что конца тела ждать неоткуда — тело по
    // HTTP/1.1 отграничивается либо длиной, либо chunked, либо разрывом
    // соединения, а разрыва не происходит. Симптом на стенде 05.10.2026:
    //   * curl доволен — он читает до закрытия и отдаёт JSON целиком;
    //   * fetch в браузере виснет 12 с и роняет отрисовку графика;
    //   * /api/status при этом работает, у него Content-Length есть.
    //
    // ПРИЧИНА — НЕВЕРНОЕ ПРЕДПОЛОЖЕНИЕ О ФОРКЕ, а не сеть. Раньше здесь стояло
    // `beginResponse(contentType, (size_t)0, onStreamContent)` с комментарием
    // «len = 0 означает "длина неизвестна", то есть ответ уходит chunked'ом».
    // В ЭТОМ ФОРКЕ ЭТО НЕ ТАК: перегрузка
    // `beginResponse(const char*, size_t, AwsResponseFiller, ...)` создаёт
    // обычный AsyncResponse с _chunked = false, и заголовок
    // Transfer-Encoding пишется только при _chunked (WebResponses.cpp,
    // _addHeader). Chunked-ответ здесь только один — AsyncChunkedResponse,
    // а он создаётся beginChunkedResponse()/sendChunked().
    //
    // Проверено на стенде: у /api/graph и /api/graph/history не было ни того,
    // ни другого заголовка, а у ESP8266 в том же проекте стоит
    // Transfer-Encoding: chunked и браузер отдаёт документ за 61 мс.
    // Каждый ответ несёт СВОЙ провайдер в замыкании, а не общий указатель.
    // Иначе HEAD во время потока или «старый» ответ после снятия потока
    // подменял бы провайдер и читал чужой документ [BUG-067]. Токен в
    // замыкании отсекает ответ, переживший смену активного потока.
    auto filler = [provider, token](uint8_t* data, size_t len, size_t index) -> size_t {
        (void)index;   // смещение наполненного сервер ведёт сам
        if (token != 0 && s_providerToken != token) return 0;
        return provider ? provider(data, len) : 0;
    };
    AsyncWebServerResponse* r =
        s_req->beginChunkedResponse(contentType, filler);
    if (!r) return false;
    if (cacheControl) r->addHeader("Cache-Control", cacheControl);
    if (contentEncoding) {
        r->addHeader("Content-Encoding", contentEncoding);
        r->addHeader("Vary", "Accept-Encoding");
    }
    s_req->send(r);
    return true;
#endif
}

// Состояние текущей порции загрузки.
//
// thread_local здесь уместен и обязателен: загрузка идёт в задаче AsyncTCP, и
// два параллельных приёма не должны видеть чужую порцию. Размер структуры
// намеренно мал (единицы байт на задачу) — про буфер на 1 КБ в стеке задачи
// уже было сказано в onRequestBody(), и повторять ту ошибку нельзя.
//
// ESP8266WebServer отдаёт загрузку трёхшаговым протоколом (kStart, kWrite,
// kEnd) и web.cpp написан ровно под него. ESPAsyncWebServer отдаёт её одним
// обратным вызовом с параметрами (index, data, len, final), то есть другой
// формой. Чтобы web.cpp остался ОДИН кодом на обеих платформах, порт
// переводит форму ESP32 в форму ESP8266.
enum class UploadStep : uint8_t { kNone = 0, kStart, kWrite, kEnd };


struct UploadState {
    UploadStep stage      = UploadStep::kNone;
    uint8_t*    buffer     = nullptr;
    size_t      length     = 0;   // сколько байт в текущей порции
    size_t      total      = 0;   // размер всего файла
    size_t      index      = 0;   // смещение текущей порции
    // Точен ли total как размер файла. Raw body ([шаг 7]) — да: total там
    // равен Content-Length и файлу; multipart — нет: тело больше файла на
    // boundary-оверхед [BUG-053b]. Сбрасывается каждым началом сессии.
    bool        exact      = false;
    String      name;
};
thread_local UploadState s_upload;

UploadStage Response::uploadStage() const {
    switch (s_upload.stage) {
        case UploadStep::kStart: return UploadStage::kStart;
        case UploadStep::kWrite: return UploadStage::kWrite;
        case UploadStep::kEnd:   return UploadStage::kEnd;
        default:                  return UploadStage::kNone;
    }
}

String Response::uploadName() const { return s_upload.name; }
size_t Response::uploadTotalSize() const { return s_upload.total; }
size_t Response::uploadCurrentSize() const { return s_upload.length; }
size_t Response::uploadOffset() const { return s_upload.index; }
uint8_t* Response::uploadBuffer() const { return s_upload.buffer; }
bool Response::uploadSizeExact() const { return s_upload.exact; }

String Response::clientIp() const {
    if (!s_req) return String();
    AsyncClient* cl = s_req->client();
    if (!cl) return String();
    const uint32_t raw = cl->getRemoteAddress();
    if (raw == 0) return String();   // соединение ещё не несёт адреса
    return IPAddress((uint8_t)( raw        & 0xFF),
                     (uint8_t)((raw >>  8) & 0xFF),
                     (uint8_t)((raw >> 16) & 0xFF),
                     (uint8_t)((raw >> 24) & 0xFF)).toString();
}

void Response::clientFlush() {
    // Ответ уходит сетевой задачей AsyncTCP; принудительная отправка не нужна.
}

size_t Response::clientWritable() const {
    return 0;   // см. объявление в http.h: на этой платформе решает сетевой стек
}

void Response::clientStop() {
    if (s_req) s_req->client()->close();
}

// --- Server ---

void Server::on(const char* path, Method method, Handler handler) {
    s_async = ensureServer();
    // Строгое сопоставление пути — НЕ опция, а необходимость.
    //
    // Если передать в on() обычную строку, библиотека определяет тип
    // сопоставления как BackwardCompatible, а он устроен так:
    //     (_value == path) || path.startsWith(_value + "/")
    // То есть маршрут "/api/wifi" отдаёт свой ответ и на "/api/wifi/scan".
    //
    // На стенде это выглядело как «кнопка сканирования не работает, найдено 0
    // сетей»: запрос скана исправно доходил до устройства, но обрабатывался
    // маршрутом /api/wifi, то есть панель получала JSON настроек сети вместо
    // списка сетей. Скан не запускался НИ РАЗУ, а интерфейс показывал
    // правдивый, но не тот ответ. Тем же способом ломался /api/graph/history
    // (его перехватывал /api/graph) и /api/update/confirm (его перехватывал
    // /api/update) — то есть это был не один отказ, а три молчаливых.
    //
    // На ESP8266 такой проблемы нет: ESP8266WebServer сравнивает путь точно.
    auto wrap = [handler](AsyncWebServerRequest* r) {
        // Имя маршрута печатается на САМОМ входе в прослойку, до установки
        // s_req. Нужно потому, что обработчик не может доказать, что он
        // вызван: из задачи AsyncTCP теряются вторые и третьи строки вывода,
        // и «в журнале пусто» неотличимо от «маршрут не совпал». Уровень INFO,
        // а не WARN: /api/status опрашивается постоянно, и WARN на каждом
        // запросе превратил бы журнал в поток ложной тревоги.
        LOG_I("HTTP", "ROUTE %s", r->url().c_str());
        s_req = r;
        handler();
        s_req = nullptr;
    };
    s_async->on(AsyncURIMatcher::exact(path), toVerb(method),
                wrap,
                nullptr,
                // Тело запроса обязано быть подписано ЗДЕСЬ: иначе библиотека
                // отдаст его один раз в пустоту и нигде не сохранит, а
                // arg("plain") останется пустым. См. onRequestBody() выше.
                onRequestBody);
    if (method == Method::kGet) {
        // HEAD обслуживается тем же обработчиком, что и GET: health-check'и и
        // прокси проверяют существование ресурса, а тело им не нужно. Тело
        // подавляется ниже — в Response::send, sendStaticFile и
        // streamRespondHead (web.cpp).
        s_async->on(AsyncURIMatcher::exact(path),
                    AsyncWebRequestMethod::HTTP_HEAD,
                    wrap,
                    nullptr,
                    onRequestBody);
    }
}


void Server::on(const char* path, Method method, Handler uploadHandler,
                Handler postHandler) {
    s_async = ensureServer();
    s_async->on(AsyncURIMatcher::exact(path), toVerb(method),
                // Обычный обработчик: он выполнится, когда файл принят целиком,
                // и отдаст ответ страницы прошивки.
                [postHandler](AsyncWebServerRequest* r) {
                    s_req = r;
                    s_upload.stage = UploadStep::kNone;
                    if (postHandler && !r->isSent()) postHandler();
                    s_upload.stage = UploadStep::kNone;
                    s_upload.buffer = nullptr;
                    s_req = nullptr;
                    // [BUG-060] s_upload.total в этой ветке не трогаем: здесь
                    // он мог быть установлен обработчиком загрузки ЭТОГО же
                    // запроса — и должен сохраняться до сброса в ветке ниже
                    // (где он честно обнуляется при kEnd-вызове).
                },
                // Обработчик загрузки. В этом форке ESPAsyncWebServer он возвращает void и
                // НЕ передаёт ожидаемый размер (в отличие от me-no-dev), поэтому
                // общий размер берём из заголовка Content-Length.
                [uploadHandler](AsyncWebServerRequest* r, const String& filename,
                                size_t index, uint8_t* data, size_t len,
                                bool final) {
                    s_req = r;
                    s_upload.name = filename;
                    s_upload.index = index;
                    s_upload.exact = false;   // multipart: total — размер запроса
                    if (s_upload.total == 0 && r->hasHeader("Content-Length")) {
                        s_upload.total = (size_t)r->header("Content-Length").toInt();
                    }

                    if (index == 0) {
                        // kStart выдаётся на ЛЮБОМ первом вызове, включая
                        //final = true. Файл может прийти одним куском, и если
                        // ждать kStart до появления «следующего» вызова, его не
                        // будет никогда: обработчик завершится, ничего не
                        // будет записано, а страница честно сообщит «ошибка
                        // обновления» без кода. На стенде так и вышло — POST на
                        // 1 МБ отвечал «Ошибка обновления / No Error».
                        s_upload.stage  = UploadStep::kStart;
                        s_upload.buffer = data;
                        s_upload.length = len;
                        if (uploadHandler) uploadHandler();
                    }
                    if (len > 0) {
                        s_upload.stage  = UploadStep::kWrite;
                        s_upload.buffer = data;
                        s_upload.length = len;
                        if (uploadHandler) uploadHandler();
                    }
                    if (final) {
                        // Замыкающий вызов: web.cpp здесь делает Update.end(),
                        // то есть завершает запись во flash-память.
                        s_upload.stage  = UploadStep::kEnd;
                        s_upload.buffer = nullptr;
                        s_upload.length = 0;
                        if (uploadHandler) uploadHandler();
                    }
                    s_upload.stage  = UploadStep::kNone;
                    s_upload.buffer = nullptr;
                    s_upload.length = 0;
                    // [BUG-060] СБРОС РАЗМЕРА ЗАПРОСА ОБЯЗАТЕЛЕН на последнем
                    // вызове загрузки: если final=false (обрыв клиента), тоже
                    // сбрасываем — соединение больше не вернётся. Без сброса
                    // total переживает запрос (условие «total == 0» ниже уже
                    // не выполняется), и КАЖДЫЙ следующий POST /api/update
                    // отвергается порогом от СТАРОГО Content-Length: стенд
                    // 06.10 13:44 — ESP32 навсегда печатал «rejected size
                    // 2097372» на любой файл после первой отклонённой
                    // ESP8266-попытки, пока не перезагрузится.
                    s_upload.total  = 0;
                    s_req = nullptr;
                },
                // [Шаг 7 плана порта] Raw body: файл приходит ГОЛЫМ телом
                // (Content-Type: application/octet-stream, без multipart),
                // и его размер известен ДО первой записи — параметр total
                // равен Content-Length и равен файлу. Это позволяет отвергать
                // негодный размер ещё до otaBegin(): защита [BUG-005]
                // работает в исходном виде, без +512 поправки на
                // boundary-оверхед [BUG-053b].
                //
                // ВАЖНО: onBody для multipart НЕ вызывается (WebRequest.cpp
                // ведёт такие тела в _parseMultipartPostByte), то есть два
                // источника выше и ниже не смешиваются НИКОГДА. И наоборот:
                // этот обработчик получает и тела настроек (JSON), поэтому
                // работает только у маршрута загрузки, а не у всех.
                //
                // Форма стадий та же (kStart → kWrite… → kEnd), что и у
                // multipart выше, — web.cpp написан под неё и не меняется.
                [uploadHandler](AsyncWebServerRequest* r, uint8_t* data,
                                size_t len, size_t index, size_t total) {
                    s_req = r;
                    s_upload.index = index;
                    s_upload.total = total;    // точный размер файла
                    s_upload.exact = true;
                    if (index == 0) {
                        // Имя файла в raw body нет — приходит заголовком.
                        s_upload.name = r->hasHeader("X-File-Name")
                                            ? r->header("X-File-Name")
                                            : String("raw.bin");
                        // kStart выдаётся на ЛЮБОМ первом куске, включая
                        // пустой запрос: иначе документ из одного вызова не
                        // получит стадии вовсе (см. комментарий в multipart).
                        s_upload.stage  = UploadStep::kStart;
                        s_upload.buffer = data;
                        s_upload.length = len;
                        if (uploadHandler) uploadHandler();
                    }
                    if (len > 0) {
                        s_upload.stage  = UploadStep::kWrite;
                        s_upload.buffer = data;
                        s_upload.length = len;
                        if (uploadHandler) uploadHandler();
                    }
                    if (index + len >= total) {
                        s_upload.stage  = UploadStep::kEnd;
                        s_upload.buffer = nullptr;
                        s_upload.length = 0;
                        if (uploadHandler) uploadHandler();
                    }
                    s_upload.stage  = UploadStep::kNone;
                    s_upload.buffer = nullptr;
                    s_upload.length = 0;
                    // [BUG-060] Сброс размера на каждом завершении вызова —
                    // та же дисциплина, что и у multipart: если тело оборвалось
                    // на середине, финального стадийного вызова не будет, и
                    // живой total пережил бы запрос. Каждый источник ставит
                    // его заново у себя, поэтому между raw- и multipart-
                    // сессиями состояние не переносится.
                    s_upload.total  = 0;
                    s_req = nullptr;
                });
}

void Server::onNotFound(Handler handler) {
    s_async = ensureServer();
    s_async->onNotFound([handler](AsyncWebServerRequest* r) {
        s_req = r;
        handler();
        s_req = nullptr;
    });
}

void Server::begin(uint16_t port) {
    s_server = this;
    // ВНИМАНИЕ, ПОРЯДОК. Сервер создаётся и начинает слушать ЗДЕСЬ, а маршруты
    // добавляются ПОСЛЕ. Это не обычный порядок «сначала маршруты», и на
    // ESP8266 он безразличен, а на ESP32 обязателен: пока сервер не создан,
    // on() некуда добавлять обработчик, и все маршруты были бы отброшены
    // молча. Маршруты при этом можно добавлять и после старта прослушивания:
    // сопоставление идёт в момент запроса, а не при регистрации.
    //
    // И второе: в форке esp32async/ESPAsyncWebServer конструктор НЕ вызывает
    // begin(). В me-no-dev вызывал, и код, написанный по той привычке,
    // компилировался и молча не слушал порт — отсюда ERR_CONNECTION_REFUSED при
    // полностью успешной загрузке.
    s_async = ensureServer();
    s_async->begin();
}

// [L-01] На ESP32 поток и очередь соединений — забота сетевого стека, и
// приложению никогда не надо уступать слот: AsyncWebServer сервирует клиентов
// параллельно. Поэтому ответ всегда «никто не ждёт». Метод существует ради
// общего web.cpp, а не ради этой платформы — см. http.h.
bool Server::pendingClient() { return false; }

void Server::stop() {
    if (!s_async) return;
    // ТОЛЬКО end(), БЕЗ delete. И это не экономия, а требование: удаление
    // экземпляра уничтожает вместе с ним таблицу маршрутов, а восстановить её
    // порт не может - маршруты регистрирует web.cpp, и он вызывает stop()/
    // begin() из startApFallback() уже ПОСЛЕ регистрации. На ESP8266 тот же
    // вызов безвреден, потому что ESP8266WebServer::close() закрывает сокет и
    // маршруты оставляет, то есть платформы расходились молча: на ESP32 после
    // подъёма точки доступа каждый маршрут отвечал 404 "Not found".
    s_async->end();
}

void Server::poll() {
    // У ESPAsyncWebServer нет handleClient(): сервер обслуживает себя в
    // собственной задаче, и вызов из loop() не только не нужен, а невозможен.
    //
    // Проверено на стенде 04.10.2026 (пункт 6.7 шага 6 плана порта), а не
    // предположено: при пустом poll() на ESP32 отвечают ВСЕ маршруты —
    // /api/status, /api/graph, /api/export, статика Web UI и рукопожатие
    // WebSocket. Метода handleClient() в форке нет вовсе, так что «проверить»
    // здесь можно было только тем, что ответы вообще приходят без опроса.
    //
    // Проводку, которая это делает, видно рядом: begin() создаёт сервер и
    // вызывает его begin(), а тот поднимает задачу AsyncTCP. Отсюда же
    // следует, почему потоковая отдача на ESP32 идёт провайдером из этой
    // задачи, а не из web::loop(), и почему бюджет прохода к ней не
    // применяется (см. streamBudgetLeft() в src/web/web.cpp).
}

void Server::prepareRequestHeaders() {
    // Ядро ESP32 разбирает все заголовки само, делать нечего.
}

WiFiClient& Server::rawClient() { return s_deadClient; }

// --- Статика ---

static std::atomic<unsigned> fileReaders{0};

unsigned staticFileReaders() { return fileReaders.load(); }

struct StaticFileLease {
    StaticFileLease() { ++fileReaders; }
    ~StaticFileLease() { --fileReaders; }
};

// Reverse base destruction closes the native file response before releasing its lease.
class TrackedFileResponse : private StaticFileLease, public AsyncFileResponse {
public:
    TrackedFileResponse(fs::File file, const char* path, const char* type)
        : AsyncFileResponse(std::move(file), path, type) {}
};

bool sendStaticFile(const char* path, const char* contentType,
                    const char* contentEncoding, const char* cacheControl,
                    bool legacyNoCache,
                    bool (*beginStream)(const char* path, size_t size,
                                        const char* contentType),
                    const char* contentSecurityPolicy) {
    if (!s_req || !path) return false;

// Заголовки добавляются к ответу, а не к запросу: addHeader() в этой
// библиотеке есть только у AsyncWebServerResponse, а отправить ответ можно
// один раз. beginResponse() создаёт ответ, send() его отправляет — ровно
// тот порядок, который на ESP8266 выполняет ядро само.
    AsyncWebServerResponse* r = nullptr;
    if (isHeadRequest()) {
        // The local OTA probe must fail if GET could not read this resource.
        File f = LittleFS.open(path, "r");
        if (f) f.setBufferSize(64);
        uint8_t first;
        if (!f || !f.size() || f.read(&first, 1) != 1) return false;
        const size_t sz = f.size();
        f.close();
        r = new HeadOnlyResponse(200, contentType, sz);
    } else {
        File file = LittleFS.open(path, "r");
        if (!file) return false;
        // AsyncFileResponse already buffers the payload. Avoid another 4 KiB
        // stdio buffer for each concurrent asset fetched on a cold page load.
        file.setBufferSize(512);
        r = new TrackedFileResponse(std::move(file), path, contentType);
    }
    if (!r) return false;
    if (contentEncoding) {
        r->addHeader("Content-Encoding", contentEncoding);
        r->addHeader("Vary", "Accept-Encoding");
    }
    if (cacheControl) r->addHeader("Cache-Control", cacheControl);
    if (contentSecurityPolicy) r->addHeader("Content-Security-Policy", contentSecurityPolicy);
    if (legacyNoCache) {
        r->addHeader("Pragma", "no-cache");
        r->addHeader("Expires", "0");
    }
    s_req->send(r);

(void)beginStream;   // на ESP32 отдаёт сетевой стек, а не ручной движок
    return true;
}

// ===========================================================================
//  3) ESP8266 — ESP8266WebServer и ручной движок потока
// ===========================================================================
#else

// --- Request ---

void Request::onDisconnect(void (*)(uintptr_t)) const {}
size_t Response::uploadOffset() const { return 0; }
unsigned staticFileReaders() { return 0; }

bool Request::hasHeader(const char* name) const {
    return s_server && s_server->raw().hasHeader(name);
}

String Request::header(const char* name) const {
    return s_server ? s_server->raw().header(name) : String();
}

bool Request::hasArg(const char* name) const {
    return s_server && s_server->raw().hasArg(name);
}

String Request::arg(const char* name) const {
    return s_server ? s_server->raw().arg(name) : String();
}

String Request::uri() const {
    return s_server ? s_server->raw().uri() : String();
}

uintptr_t Request::identity() const {
    // ESP8266WebServer serializes request handling in loop(). The remote port
    // identifies the active connection across the upload and post callbacks.
    if (!s_server) return 0;
    WiFiClient& client = s_server->raw().client();
    if (!client.connected()) return 0;
    return (uintptr_t)client.remotePort() + 1u;
}

Method Request::method() const {
    if (!s_server) return Method::kGet;
    switch (s_server->raw().method()) {
        case HTTP_PUT:  return Method::kPut;
        case HTTP_POST: return Method::kPost;
        case HTTP_HEAD: return Method::kHead;
        default:        return Method::kGet;
    }
}

// --- Response ---

void Response::setHeader(const char* name, const char* value) {
    if (s_server) s_server->raw().sendHeader(name, value);
}

void Response::send(int code, const char* contentType, const String& body) {
    if (s_server) s_server->raw().send(code, contentType, body);
}

void Response::send(int code, const char* contentType, const char* body) {
    if (s_server) s_server->raw().send(code, contentType, body);
}

void Response::sendContent(const char* body) {
    if (s_server) s_server->raw().sendContent(body);
}

void Response::sendContent_P(const char* body) {
    // [P2-1] Ядро умеет читать тело прямо из flash, не копируя его в ОЗУ.
    if (s_server) s_server->raw().sendContent_P(body);
}

void Response::uploadKeepAlive(uint16_t idleSec) {
    // [BUG-054] Ставится на кStart стадии приёма OTA, до проверок токена и
    // размера: отвергнутый клиент всё равно докачивает тело, и его обрыв
    // вешает ядерную петлю _uploadReadByte навсегда (while(!available() &&
    // connected()) yield() без таймаута). Probe на неответ - RST -
    // connected() = false - ядро выходит штатно.
    if (s_server) s_server->raw().client().keepAlive(idleSec);
}

bool Response::clientWritable() {
    // [BUG-055] Реальное окно сокета приёма. rawClient() здесь НЕ годится:
    // он возвращает объект, куда движок потока копит ссылку на соединение,
    // а окно надо спрашивать у ЖИВОГО клиента ядра. Вызывается один раз
    // перед страницей успеха OTA: клиенты с живым окном заберут страницу.
    return s_server && s_server->raw().client().availableForWrite() > 0;
}

void Response::endChunked() {
    if (s_server) s_server->raw().sendContent_P("", 0);
}

void Response::setContentLengthUnknown() {
    if (s_server) s_server->raw().setContentLength(CONTENT_LENGTH_UNKNOWN);
}

UploadStage Response::uploadStage() const {
    if (!s_server) return UploadStage::kNone;
    switch (s_server->raw().upload().status) {
        case UPLOAD_FILE_START: return UploadStage::kStart;
        case UPLOAD_FILE_WRITE: return UploadStage::kWrite;
        case UPLOAD_FILE_END:   return UploadStage::kEnd;
        default:                return UploadStage::kNone;
    }
}

size_t Response::uploadTotalSize() const {
    if (!s_server) return 0;
    // [BUG-053b] На ESP8266 upload().totalSize — это СЧЁТЧИК ПРИНЯТОГО
    // (0 на UPLOAD_FILE_START, сумма к END), а не размер запроса. Проверка
    // размера файла на kStart по нему давала «rejected size 0 bytes» на
    // ЛЮБОЙ файл. Размер, известный ДО приёма, — это contentLength запроса
    // (ядро копирует Content-Length в upload().contentLength при START);
    // файл меньше запроса на multipart-оверхед (~0.5 КБ), что учтено
    // границами MIN/MAX в web.cpp. Семантика метода — «размер запроса»,
    // такая же, как на ESP32.
    return s_server->raw().upload().contentLength;
}

size_t Response::uploadCurrentSize() const {
    if (!s_server) return 0;
    return s_server->raw().upload().currentSize;
}

uint8_t* Response::uploadBuffer() const {
    if (!s_server) return nullptr;
    return s_server->raw().upload().buf;
}

String Response::uploadName() const {
    if (!s_server) return String();
    return s_server->raw().upload().filename;
}

bool Response::uploadSizeExact() const {
    // На ESP8266 raw body невозможен (см. otaRawBodyAvailable): total всегда
    // Content-Length запроса с multipart-оверхедом [BUG-053b].
    return false;
}

String Response::clientIp() const {
    if (!s_server) return String();
    return s_server->raw().client().remoteIP().toString();
}

void Response::clientFlush() {
    if (s_server) s_server->raw().client().flush();
}

size_t Response::clientWritable() const {
    if (!s_server) return 0;
    const int n = s_server->raw().client().availableForWrite();
    return n > 0 ? (size_t)n : 0;
}

void Response::clientStop() {
    if (s_server) s_server->raw().client().stop();
}

// --- Server ---

// [L-01] Очередь на обслуживание. Смысл — в http.h; здесь только платформенная
// часть. Оба вопроса ядра Arduino ESP8266 публичные: WiFiServer::hasClient()
// и WiFiServer::hasMaxPendingClients(), доступ — через getServer() у
// ESP8266WebServer. Именно getServer(), а не обращение к члену: _server у
// библиотеки защищённый, а доступ к нему нужен ровно один раз и только здесь.
bool Server::pendingClient() {
    WiFiServer& srv = raw().getServer();
    return srv.hasClient() || srv.hasMaxPendingClients();
}

// [2.0.15] ОДИН обработчик маршрута вместо двух (GET + HEAD).
//
// У ядра ESP8266WebServer каждый on() — это new FunctionRequestHandler<...>
// плюс clone() его Uri: ~90 Б кучи на маршрут, и живёт объект до разрушения
// сервера, то есть навсегда. Регистрация HEAD отдельным on() удваивала эти
// объекты: 23 GET-маршрута давали +~2 КБ и опускали idle-кучу с ~7,6 до ~5,0 КБ
// (замер на стенде .109, 15.10.2026). После этого залп соединений браузера при
// Ctrl+F5 проваливал кучу ниже TH_HTTP_STREAM_HEAP_FLOOR, и КАЖДАЯ отдача
// отвечала 503 «device busy, retry» или рвалась на середине тела.
//
// Здесь GET и HEAD обслуживает ОДИН объект: canHandle() принимает оба глагола.
// Тело на HEAD отдавать не нужно — ядро само глушит его (sendContent() выходит
// на HTTP_HEAD), а ручной поток подавляет тело в streamRespondHead() (web.cpp),
// различая метод через Request::method(). Цена объекта — даже меньше штатного
// GET-обработчика ядра: одна функция вместо двух std::function и без clone Uri.
//
// ПУТЬ обязан быть статической строкой (все вызовы Server::on() передают
// литералы): объект хранит указатель, а не копию, — копия String снова стоила бы
// кучи на каждом маршруте, ровно то, что здесь и убирается.
class GetHeadHandler : public RequestHandler {
public:
    GetHeadHandler(const char* path, Server::Handler fn) : path_(path), fn_(fn) {}

    bool canHandle(HTTPMethod method, const String& uri) override {
        if (method != HTTP_GET && method != HTTP_HEAD) return false;
        return uri == path_;   // точное совпадение — как у Uri по умолчанию
    }

    bool handle(ESP8266WebServer& server, HTTPMethod method,
                const String& uri) override {
        (void)server; (void)method; (void)uri;
        if (fn_) fn_();
        return true;
    }

private:
    const char*      path_;
    Server::Handler  fn_;
};

void Server::on(const char* path, Method method, Handler handler) {
    s_server = this;
    // Обёртка нужна, потому что обработчик у ESP8266WebServer не имеет
    // аргументов, а принимает его библиотека с указателем на this. Сама она
    // ничем не занимается: состояние и так доступно через req()/res().
    switch (method) {
        case Method::kPut:
            raw().on(path, HTTP_PUT, [handler]() { handler(); });
            break;
        case Method::kPost:
            raw().on(path, HTTP_POST, [handler]() { handler(); });
            break;
        case Method::kGet:
        default:
            // GET и HEAD — одним объектом (см. GetHeadHandler выше). Отдельного
            // raw().on(path, HTTP_HEAD, ...) здесь быть НЕ должно: он удваивает
            // обработчики ядра и стоит ~2 КБ кучи на весь набор маршрутов.
            raw().addHandler(new GetHeadHandler(path, handler));
            break;
    }
}

void Server::on(const char* path, Method method, Handler uploadHandler,
                Handler postHandler) {
    s_server = this;
    // [BUG-053] Порядок аргументов здесь — НЕ вопрос стиля: у ядра
    // on(uri, method, fn, ufn) третий аргумент — ГЛАВНЫЙ обработчик запроса,
    // четвёртый — обработчик стадий multipart-загрузки. С 03.10.2026 они были
    // перепутаны, и на ESP8266 OTA через web не работал вообще: наш
    // обработчик стадий вызывался ОДИН раз после полного разбора тела (когда
    // стадия уже kNone — все ветки молча пропускались), а финальный
    // обработчик — НА КАЖДУЮ стадию загрузки (curl с файлом давал по три
    // «update failed» на один POST: START/WRITE/END). На ESP32 порядок
    // правильный (там on принимает onRequest/onUpload/onBody явно).
    auto wrap = [](Handler h) { return [h]() { if (h) h(); }; };
    switch (method) {
        case Method::kPut:
            raw().on(path, HTTP_PUT, wrap(postHandler), wrap(uploadHandler));
            break;
        case Method::kPost:
            raw().on(path, HTTP_POST, wrap(postHandler), wrap(uploadHandler));
            break;
        case Method::kGet:
        default:
            raw().on(path, HTTP_GET, wrap(postHandler), wrap(uploadHandler));
            break;
    }
}

void Server::onNotFound(Handler handler) {
    s_server = this;
    raw().onNotFound([handler]() { handler(); });
}

void Server::begin(uint16_t port) {
    s_server = this;
    raw().begin(port);
    // [L-01] TCP_NODELAY здесь НЕ включается, и это проверенное решение.
    //
    // Гипотеза была обычной: с выключенным Nagle lwIP шлёт каждую порцию
    // сразу, не дожидаясь подтверждения предыдущей, и файл UI уходит быстрее;
    // ESP8266 принимает одно соединение за раз, значит остальные запросы
    // браузера ждут в очереди ровно это время. Но замер 11.10.2026 на стенде
    // (ESP8266, 192.0.2.109, Ethernet) показал обратное:
    //
    //   с NoDelay    /api/status 10 запросов -> 1 полный, 9 «heap critical
    //                                 - aborting stream status» (провал до
    //                                 ~1100 свободного, обрыв посередине);
    //   без NoDelay  /api/status 10 запросов -> 10 полных, куча 6.0–7.5 КБ.
    //
    // Механизм: Nagle в lwIP2 — это ЗАДЕРЖКА отправки, а не форматирование.
    // Выключение его превращает каждый 512-байтный чанк в отдельную посылку,
    // и lwIP начинает держать больше TCP-очередей... то есть ровно тот
    // потребитель кучи, из-за которого крэш blob'а и доказан (см. mem:
    // esp8266_slow_client_crash). Получалась обратная задача: вместо
    // ускорения — обрыв chunked-ответа на середине, то есть ровно симптом
    // «страница после обновления грузится не полностью».
    //
    // Вывод оставлен здесь как факт, а не как комментарий на будущее:
    // строка ниже выглядит безобидно и будет восстанавливаться снова.
    // raw().getServer().setNoDelay(true);
}

// На ESP8266 потоковой отдаче через обратный вызов нет и быть не может:
// ответ здесь живёт в сокете, а сокет закрывает обработчик петли. Объявления
// нужны лишь для того, чтобы web.cpp собирался одинаково на обеих
// платформах; вызывающий код сначала спрашивает chunkedStreamAvailable() и
// сюда не доходит.
bool chunkedStreamAvailable() { return false; }

// [BUG-067] Здесь поток ведёт петля, и пропажу сокета она замечает сама
// (streamService). Обратный вызов разрыва на этой платформе не нужен.
void setChunkedStreamClosedHandler(StreamClosedHandler) {}

bool uiSingleBundle() {
    // ESP8266 (data/): шесть страниц-модулей собраны в один /pages.js [L-03],
    // отдельных файлов в образе нет — держать их маршруты значило бы платить
    // ядру ~90 Б кучи за каждый мёртвый on().
    return true;
}

bool beginChunkedStream(int code, const char* contentType,
                        const char* cacheControl, const char* contentEncoding,
                        ContentProvider provider, uint32_t token) {
    (void)code; (void)contentType; (void)cacheControl; (void)contentEncoding;
    (void)provider; (void)token;
    return false;
}

void Server::stop() {
    raw().stop();
}

void Server::prepareRequestHeaders() {
    // Список живёт здесь, в порту: знание о том, КАКИЕ именно заголовки
    // ESP8266WebServer не разбирает сам, — платформенное, и в web.cpp ему
    // не место. Разбор ведётся по константам проекта, а не по строкам.
    static const char* keys[] = {
        TH_AUTH_HEADER,          // X-Auth-Token: без него секрет не проверяется
        "Origin",                // CSRF: без него проверка молча проходит
        "Host",
        "Content-Length",        // объявленный размер тела для журнала
        "Accept-Encoding"        // gzip-раздача статики
    };
    static const size_t kMaxKeys = 16;
    size_t count = sizeof(keys) / sizeof(keys[0]);
    const char* bridge[kMaxKeys];

    if (count > kMaxKeys) count = kMaxKeys;   // страховка от правки списка
    for (size_t i = 0; i < count; ++i) bridge[i] = keys[i];
    // ESP8266WebServer::collectHeaders принимает массив const char* и копирует
    // ключи в свой, поэтому мост собирается здесь: типы снаружи не совпадут.
    //
    // Ветки на count == 0 нет намеренно: collectHeaders(nullptr, 0)
    // разрешается в вариативный шаблон, а не в перегрузку с массивом, и не
    // компилируется.
    raw().collectHeaders(bridge, count);
}

void Server::poll() {
    raw().handleClient();
}

WiFiClient& Server::rawClient() {
    return raw().client();
}

// --- Статика ---

bool sendStaticFile(const char* path, const char* contentType,
                    const char* contentEncoding, const char* cacheControl,
                    bool legacyNoCache,
                    bool (*beginStream)(const char* path, size_t size,
                                        const char* contentType),
                    const char* contentSecurityPolicy) {
    (void)contentEncoding; (void)cacheControl; (void)legacyNoCache;

    // Файл открывает вызывающий: только он знает про g_stream. Порт на этой
    // платформе отвечает за доставку, а не за подготовку.
    //
    // contentType уходит в обратный вызов, а не теряется: движок потока пишет
    // заголовки ответа сам, мимо ядра сервера. Раньше он здесь игнорировался, и
    // любой файл отдавался как «text/html; charset=utf-8» — браузер отвергал
    // с такой меткой таблицу стилей, и страница приходила без оформления.
    if (!beginStream) return false;
    File f = LittleFS.open(path, "r");
    if (!f || f.size() == 0) return false;
    return beginStream(path, (size_t)f.size(), contentType);
}

#endif // TH_PLATFORM_ESP8266

#if TH_HTTP_STREAM_DIAG
// ===========================================================================
//  ВРЕМЕННАЯ ДИАГНОСТИКА отдачи файла на ESP8266. СНЯТЬ после нахождения
//  причины падения под медленным клиентом. Управляется одним числом:
//  TH_HTTP_STREAM_DIAG в include/config.h — поставить 0, и весь блок вместе
//  с полем в JSON компилируется в ноль.
//
//  Блок общий для обеих плаформ, а не внутри ветки ESP8266: txFlushWrite() в
//  web.cpp собирается везде и зовёт streamWriteRaw() безусловно.
//
//  Размеренные и уже опровергнутые версии: см. mem:esp8266_slow_client_crash.
// ===========================================================================

// minFreeHeap/minMaxBlock стартуют на «замеров не было», а не на нуле: ноль
// свободной кучи — реальное значение, и подменять им «ещё не мерили» нельзя.
static const uint32_t kNoSample = 0xFFFFFFFFUL;

static StreamDiag s_diag = { 0, 0, 0, 0, 0, 0, kNoSample, kNoSample, 0 };

const StreamDiag& streamDiag() { return s_diag; }

// Ручка стенда для розыска падения, см. TH_HTTP_STREAM_DIAG_DELAY_US.
// Ноль означает «не задано, действует умолчание из config.h».
static uint32_t s_delayUs = 0;

void setStreamWriteDelayUs(uint32_t us) { s_delayUs = us; }

uint32_t getStreamWriteDelayUs() { return s_delayUs; }

uint32_t effectiveStreamWriteDelayUs() {
    return s_delayUs ? s_delayUs : (uint32_t)TH_HTTP_STREAM_DIAG_DELAY_US;
}

void resetStreamDiag() {
    s_diag.writes        = 0;
    s_diag.bytes         = 0;
    s_diag.shortWrites   = 0;
    s_diag.blockedWrites = 0;
    s_diag.errMemSuspect = 0;
    s_diag.zeroWrites    = 0;
    s_diag.minFreeHeap   = kNoSample;
    s_diag.minMaxBlock   = kNoSample;
    s_diag.lastWritable  = 0;
}

/** Наибольший СПЛОШНОЙ свободный блок кучи.
 *
 *  Отдельно от суммы: pbuf под сегмент TCP нужен сплошной. На ESP8266 это
 *  `umm_max_block_size()`.
 *
 *  Ноль означает «на этой платформе не измеряется», а не «блоков нет»:
 *  иначе ноль на ESP32 читался бы как катастрофа. */
static uint32_t maxFreeBlock() {
#if defined(TH_PLATFORM_ESP8266)
    return (uint32_t)ESP.getMaxFreeBlockSize();
#else
    return 0;
#endif
}

size_t streamWriteRaw(const char* data, size_t len, size_t writableBefore) {
    if (!s_server) return 0;
    // rawClient(), а не raw().client(): raw() есть только у ESP8266, а эта
    // функция собирается на обеих платформах. На ESP32 движок потока не
    // работает вовсе, поэтому клиент там заведомо мёртвый, и вызов сюда не
    // доходит: web.cpp спрашивает chunkedStreamAvailable() и выходит раньше.
    WiFiClient& cl = s_server->rawClient();

    s_diag.writes++;
    s_diag.lastWritable = (uint32_t)writableBefore;

    // Замеры кучи — ДО записи. После неё pbuf'ы уже либо перетекли внутрь
    // lwIP, либо освободились, и момент перед записью единственный, где видно
    // состояние, в котором lwIP вот-вот будет выделять память.
    const uint32_t freeNow  = sysFreeHeap();
    const uint32_t blockNow = maxFreeBlock();
    if (freeNow  < s_diag.minFreeHeap) s_diag.minFreeHeap = freeNow;
    if (blockNow < s_diag.minMaxBlock) s_diag.minMaxBlock = blockNow;

    // ЭКСПЕРИМЕНТ. Занятость CPU БЕЗ уступки: delayMicroseconds() не
    // подвешивает CONT, в отличие от delay(). Подробнее — в config.h.
    const uint32_t delayUs = effectiveStreamWriteDelayUs();
    if (delayUs > 0) delayMicroseconds(delayUs);

    const uint32_t t0    = millis();
    const size_t   got   = cl.write(reinterpret_cast<const uint8_t*>(data), len);
    const uint32_t spent = millis() - t0;

    s_diag.bytes += (uint32_t)got;
    if (got == 0) s_diag.zeroWrites++;

    if (got < len) {
        s_diag.shortWrites++;        // КЛЮЧЕВОЙ ПРИЗНАК: сокет отчитал свободное место, а запись всё равно
        // не прошла. Именно так снаружи выглядит ERR_MEM от tcp_write, который
        // ядро глотает молча (см. ClientContext::_write_some(): break и уход в
        // ожидание). Отличать от обычного противодавления обязательно.
        if (writableBefore > got + 64UL) s_diag.errMemSuspect++;
    }

    // Застряла на всём окне таймаута: write() не смогла завершить даже то, что
    // было свободно, и ждала внутри себя.
    if (spent >= TH_HTTP_STREAM_WRITE_MS) s_diag.blockedWrites++;

    return got;
}
#endif // TH_HTTP_STREAM_DIAG

} // namespace port
