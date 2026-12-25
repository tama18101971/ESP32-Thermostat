/**
 * web.cpp — Уровень 2: Wi-Fi + mDNS + REST API + WebSocket + Web UI.
 */
#include "web.h"
#include "command_queue.h"
#include "config.h"
#include "log.h"
#include "thermostat/api.h"
#include "settings/settings.h"
#include "history/history.h"
#include "safety/safety.h"
#include "thermostat/thermostat.h"
#include "temperature/temperature.h"
#include "clock/clock.h"
#include "schedule/schedule.h"
#include "port/board.h"
#include "port/atomic.h"
#include "port/http.h"
#include "port/sys.h"
// WebSocket — тоже через порт, и на двух платформах это РАЗНЫЕ реализации:
// ESP8266 остался на своём RFC 6455 (шаг 2 плана признал ESP8266 + Async
// NO-GO по памяти), ESP32 переведён на AsyncWebSocket. Причина, по которой
// это не две копии web.cpp, — в src/port/ws.h.
#include "port/ws.h"
// Сетевой стек, файловая система и OTA. Заголовки платформенные, и подставляет
// их src/port/net_headers.h — чтобы #if по платформе жил только в src/port/,
// а web.cpp получал уже готовый набор.
#include "port/net_headers.h"
#include "port/fs.h"

#include "auth/auth.h"
#include "mqtt/mqtt.h"
#include "web/json.h"
#include "web/json_scan.h"
#if TH_FREEZE_PROTECT
#include "web/freeze_json.h"
#endif
#if TH_BLE_USE
#include "ble/ble_service.h"
#include "ble/ble_names.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <memory>
#include <new>
#include "ota/littlefs_geometry.h"
#include "ota/ui_store.h"
#include "port/ota_runtime.h"
#include "recovery_page.h"

namespace th {
namespace web {

// ===========================================================================
//  Объекты
// ===========================================================================
// Тип сервера выровнен в src/port/net_headers.h: ESP8266WebServer на ESP8266,
// WebServer на ESP32. Ядро ESP32 называет его иначе, но здесь важен факт
// «это тот же сервер, что и раньше», а не имя класса.
// Сервер - через прослойку port::Server, а не через библиотеку: обработчики и
// маршруты не должны знать, стоит ли за ними ESP8266WebServer или
// ESPAsyncWebServer. Иначе пришлось бы держать две копии этого файла.
// Ядро ESP32 называло сервер иначе, поэтому псевдоним HttpServer остался в
// port/net_headers.h - но теперь им пользуется только сам порт.
static port::Server   g_server;
static port::WsServer g_ws;
static port::Atomic<bool> g_fsMounted{false};

#if TH_RELIABLE_OTA
static ota::UiStore g_ui;
static size_t g_uiUsedBytes = 0;
static size_t g_uiTotalBytes = 0;
static port::OtaMutex g_updateMutex;
static port::Atomic<bool> g_otaAllowed{false};
static port::Atomic<const char*> g_trialStatus{"starting"};
static port::Atomic<uint32_t> g_trialMinHeap{0};
static port::Atomic<uint32_t> g_trialMaxGap{0};
static port::Atomic<uint32_t> g_trialBootExit{0};
static port::Atomic<bool> g_serverStarted{false};

static uint8_t uiPlatform() {
    return strcmp(TH_TARGET_NAME, "esp32-c3-devkitm-1") == 0 ? 2 : 1;
}

static void measureUiFilesystem() {
    const bool mounted = g_fsMounted.load();
    g_uiTotalBytes = mounted ? LittleFS.totalBytes() : 0;
    g_uiUsedBytes = mounted ? LittleFS.usedBytes() : 0;
}
#endif

// --- OTA-обновление по локальной сети [SPEC §25: без облака] --------------
//
// Сервер уже есть в ядре ESP8266, поэтому новая зависимость не нужна.
//
// ГЛАВНОЕ: во время прошивки ESP перестаёт выполнять loop(), а цикл
// прошивки занимает секунды. Обычный watchdog safety при этом сработал бы
// через 15 с и погасил реле — но это означало бы, что отопление молча
// выключается ПОСЛЕ установки новой прошивки. Поэтому перед началом
// обновления реле выключается явно и блокируется через safety::otaLock().
//
// Раньше здесь было написано «heating не возобновляется, пока пользователь
// не подтвердит, что всё в порядке». Это описание старого поведения, которое
// упразднено: блокировка снимается при закрытии окна обновления, при отказе
// записи и при перезагрузке после успешной прошивки. Действующий порядок
// описан в safety::otaLock() и в разделе 4.5 OPEN_ISSUES.md.
//
// Маршруты OTA собраны вручную (см. ниже), а не готовой формой
// ESP8266HTTPUpdateServer: нужен русский интерфейс и обязательное
// принудительное отключение реле ДО записи во Flash.
static port::Atomic<bool> g_otaActive{false}; // идёт прошивка
static port::Atomic<bool> g_otaRelayOff{false}; // реле принудительно отключено на время OTA
// [AUD-012] Метка последнего прогресса OTA-сессии. Обновляется на каждой
// порции загрузки (otaUploadProgress). Если сессия оборвалась без kEnd
// (закрытая вкладка, обрыв связи), прогресс прекращается — и петля снимает
// зависший g_otaActive по этому таймауту. Раньше флаг оставался в true
// навсегда: port::setOtaBusy(true) глушил WebSocket, и живые кадры не шли
// до перезагрузки.
static port::Atomic<uint32_t> g_otaLastProgressMs{0};
// Единственный владелец всех стадий одной OTA-загрузки. На ESP32 значение
// равно адресу AsyncWebServerRequest; ESP8266 обслуживает запросы последовательно.
static port::Atomic<uintptr_t> g_otaOwnerRequest{0};
static port::Atomic<bool> g_otaFsUnmounted{false};
static port::Atomic<bool> g_otaUnlockPending{false};
static port::Atomic<bool> g_otaFlushPending{false};
static port::Atomic<bool> g_otaRestartPending{false};
#if !TH_RELIABLE_OTA
// До первого стирания принимаем 32-байтовый префикс FS-образа в статический
// буфер и сверяем сигнатуру и геометрию LittleFS superblock с профилем этой
// платы. Root-directory маркер ESP8266 расположен за пределами этого префикса.
static uint8_t g_otaFsPreflight[32] = {0};
static port::Atomic<size_t> g_otaFsPreflightUsed{0};
static port::Atomic<bool> g_otaFsStarted{false};
// Сколько байт образа принято загрузчику — port::otaWritten() [шаг 7 плана
// порта, п. 4]. Счётчик живёт в шве и обновляется otaWrite(): «принято»
// означает «передано загрузчику», а не «получено по сети». Раньше считалось
// здесь и бралось не из Update.size(): успешный end() сбрасывает состояние
// загрузчика, и size() после него всегда 0 — на стенде журнал печатал
// «0 bytes written» при удачной прошивке.
// [BUG-058] false = прошивка (U_FLASH), true = образ файловой системы (U_FS).
// Задаётся аргументом ?fs=1 маршрута /api/update на стадии kStart; запрос без
// аргумента — прошивка. Влияние: вызывается otaBeginFs() вместо otaBegin(),
// порог размера — TH_OTA_FS_*, а после успешного end() НЕ требуется
// подтверждение рестартом — рестарт нужен в обоих случаях.
static port::Atomic<bool> g_otaIsFs{false};

static bool otaFsPreflightValid() {
    static const uint8_t kLittleFsMagic[8] = {
        'l', 'i', 't', 't', 'l', 'e', 'f', 's'
    };
    const size_t used = g_otaFsPreflightUsed.load();
    if (used < sizeof(kLittleFsMagic)) return false;
    bool hasLittleFsMagic = false;
    for (size_t i = 0; i + sizeof(kLittleFsMagic) <= used; ++i) {
        if (memcmp(g_otaFsPreflight + i, kLittleFsMagic,
                   sizeof(kLittleFsMagic)) == 0) {
            hasLittleFsMagic = true;
            break;
        }
    }
    if (!hasLittleFsMagic) return false;
    return port::otaFsProfileMatches(g_otaFsPreflight, used);
}
#endif

// --- Wi-Fi автомат ---------------------------------------------------------
enum WifiState : uint8_t { WST_IDLE = 0, WST_CONNECTING, WST_CONNECTED };
static WifiState g_wifiState = WST_IDLE;
static uint32_t  g_wifiAttemptMs = 0;
static uint32_t  g_wifiConnectStartMs = 0;
static char      g_ssid[33]  = {0};
static char      g_pass[65]  = {0};
static char      g_host[33]  = {0};
static char      g_ip[16]    = {0};
// Состояние светодиода: режим мигания и фаза мигания.
enum : uint8_t {
    TH_LED_MODE_OFF    = 0,   // не горит
    TH_LED_MODE_AP     = 1,   // поднята точка доступа
    TH_LED_MODE_STA    = 2,   // есть подключение к сети
    TH_LED_MODE_LOCKED = 3,   // регулирования нет: блокировка или SAFE
};
static uint8_t  g_ledMode = TH_LED_MODE_OFF;
static bool     g_ledOn   = false;
static uint32_t g_ledMs   = 0;

// --- Резервная точка доступа ---
static bool      g_apActive  = false;
static char      g_apSsid[36] = {0};
// [BUG-004] Пароль AP больше не константа из репозитория, а производная
// от chip ID. Заполняется в startApFallback().
static char      g_apPassword[16] = {0};
static uint32_t  g_staFirstFailMs = 0;   // когда начались неудачные попытки
static uint32_t  g_staFailCount   = 0;   // счётчик неудачных попыток
static uint32_t  g_staLastConnectedMs = 0; // время последнего успешного подключения
static uint32_t  g_staLastDisconnectMs = 0; // время последней потери связи
static uint32_t  g_wifiCurrentBackoffMs = TH_WIFI_RETRY_MS; // адаптивный интервал повтора

// Гистерезис точки доступа. Без него при слабом сигнале роутера устройство
static uint32_t  g_apStartedMs    = 0;   // когда точка доступа поднялась (для диагностики)
static uint32_t  g_apStoppedMs    = 0;   // когда точка доступа погашена (для диагностики)
// дёргалось бы между режимами, а каждое переключение пересоздаёт серверы.
static uint32_t  g_apOnSinceMs    = 0;   // когда точка доступа поднялась
static uint32_t  g_connectedSinceMs = 0; // когда подключились к роутеру

// Пользователь нажал «Изменить сеть»: точку доступа нужно держать, даже
// если STA жив. Иначе скрытие карточки «Сеть Wi-Fi» оставило бы его без
// способа перенастроить сеть — точку доступа уже погасили, а добраться
// до настроек можно только через неё.
static bool      g_apForced       = false;
// [A-L8] Момент, когда точка была поднята по просьбе пользователя.
static uint32_t  g_apForcedSinceMs = 0;

// Канал выбранной сети. Нужен для важной особенности ESP8266:
// в режиме AP_STA точка доступа держит СВОЙ канал, а STA переключается
// на канал роутера. Если каналы разные, чип вынужден прыгать между
// каналами, и подключение к роутеру часто срывается по таймауту.
// Поэтому после выбора сети точка доступа переводится на её же канал.
static uint8_t      g_staChannel = 1;
static uint8_t      g_apChannel  = 1;
static wl_status_t  g_lastStatus = WL_IDLE_STATUS;

/** Человекочитаемое имя состояния Wi-Fi — чтобы по логу и в UI было
 *  видно причину неудачи (неверный пароль / сеть не найдена / …). */
static const char* wlStatusName(wl_status_t s) {
    switch (s) {
        case WL_IDLE_STATUS:      return "IDLE";
        case WL_NO_SSID_AVAIL:    return "сеть не найдена";
        case WL_SCAN_COMPLETED:   return "скан завершён";
        case WL_CONNECTED:        return "подключено";
        case WL_CONNECT_FAILED:   return "ошибка входа (неверный пароль?)";
        case WL_CONNECTION_LOST:  return "соединение потеряно";
        case WL_DISCONNECTED:     return "отключено";
        default:                  return "?";
    }
}
#if TH_MDNS_USE
static bool      g_mdnsStarted = false;
#endif

// --- Servers HTTP i WebSocket: pri smene rezhima Wi-Fi setevoy stek
// pere sozdaetsya, i slushayushchie sokety starogo vida perestayut
// prinimat' soedineniya. Nuzhno pere sozdat' ih zanovo.
static uint8_t g_serverMode = 0xFF;

// ---------------------------------------------------------------------------
//  [A-M7] Потоковая запись одной порции chunked-ответа с контролем РЕАЛЬНОГО
//  прогресса.
//
//  Возвращает false, если сокет не принял порцию целиком за таймаут записи
//  клиента (WiFiClient, 5 с по умолчанию — см. ClientContext._timeout_ms):
//  это значит, что клиент за всё это время не забрал НИЧЕГО, соединение
//  мертво, и ответ надо обрывать, чтобы петля не встала надолго.
//
//  Чем это лучше первой редакции A-M7 («availableForWrite() == 0 дольше
//  TH_HTTP_STALL_MS»): окно отправки (778..1072 байта против порции 1400)
//  пустеет СРАЗУ ПОСЛЕ каждой успешной блокирующей записи — это норма для
//  медленного, но живого клиента (телефон на 2.4 ГГц в power-save), и такой
//  клиент получал обрезанный ответ посреди потока: UI загружался «раза с
//  двадцатого». Медленный клиент порцию дописывает (write возвращает len),
//  мёртвый — нет, поэтому теперь различаем их по факту записи, а не по
//  косвенному признаку «окно пустое в момент проверки».
//
//  Формирование кадра повторяет ESP8266WebServer::sendContent() для
//  chunked-режима («%zx\r\n» + данные + «\r\n») — сделано вручную только
//  ради кода возврата write(), который sendContent() отбрасывает.
//  Финальный пустой кадр по-прежнему отправляется через sendContent_P("",0):
//  именно он сбрасывает внутренний флаг _chunked сервера.
// ---------------------------------------------------------------------------
static bool writeChunked(const char* data, size_t len) {
    WiFiClient& cl = g_server.rawClient();
    if (!cl.connected()) return false;
    if (cl.printf("%zx\r\n", len) <= 0) return false;
    // WiFiClient::write() сам крутится до полной записи или таймаута;
    // неполный результат = клиент перестал забирать данные.
#if TH_HTTP_STREAM_DIAG
    // ВРЕМЕННАЯ ДИАГНОСТИКА (снять по TH_HTTP_STREAM_DIAG=0, см. config.h).
    // Считается только запись ПОЛЕЗНОЙ НАГРУЗКИ: префикс «%zx\r\n» и хвост
    // «\r\n» идут через cl.printf/cl.write напрямую намеренно — их отказ
    // означает другое (заголовок не ушёл), и смешивать их с нехваткой памяти
    // в lwIP нельзя, иначе счётчик покажет неверную причину.
    //
    // ПОВЕДЕНИЕ НЕ МЕНЯЕТСЯ: короткая запись по-прежнему рвёт поток, как и на
    // HEAD. Здесь только измерение. Про «короткая запись — это не отказ, а
    // противодавление» сказано в mem:esp8266_slow_client_crash как следующий
    // шаг, но менять это поведение, не разобравшись с падением, нельзя.
    const size_t writableBefore = cl.availableForWrite();
    if (port::streamWriteRaw(data, len, writableBefore) != len) return false;
#else
    if (cl.write(reinterpret_cast<const uint8_t*>(data), len) != len) return false;
#endif
    return cl.write("\r\n", 2) == 2;
}

// ---------------------------------------------------------------------------
//  Потоковая отправка больших JSON-массивов  [BUG-015]
// ---------------------------------------------------------------------------
//
// /api/graph и /api/graph/history возвращают массивы, которые НЕ помещаются
// в общий буфер g_jsonBuf: 288 точек графика — это около 7.9 КБ, 144 часовых
// агрегатов — около 5.2 КБ. Раньше оба обработчика собирали документ целиком
// в этом буфере, а переполнение молча проглатывалось: клиент получал
// обрезанный и потому нечитаемый JSON. Иными словами, график ломался ровно
// тогда, когда данных становилось достаточно много.
//
// Решение то же, что уже применено в handleExport(): chunked-transfer,
// при котором размер ответа не ограничен размером буфера. Формируем
// небольшими порциями и отдаём через sendContent_P().
//
// Формат данных прежний, компактный:
//   точки  [uptime, raw*100, filt*100, setp*100, relay, mode]
//   часы   [hourIdx, avg*100, min*100, max*100, relaySec, hasData]
// Целочисленные сотые градуса экономят около 40% трафика по сравнению с
// числами с плавающей точкой.
// ---------------------------------------------------------------------------
//  Потоковая отдача с бюджетом на проход петли  [AUD-03]
// ---------------------------------------------------------------------------
//
// Разбор того, что здесь происходит, — в include/config.h рядом с
// TH_HTTP_STREAM_BUDGET_MS. Коротко: поток больше не отдаётся целиком
// внутри обработчика. Обработчик только НАЧИНАЕТ поток и возвращает
// управление петле, а сама отдача идёт порциями из web::loop() с бюджетом
// на проход. Медленный клиент из сети больше не может удерживать отопление
// выключенным.
//
// Почему это не «просто вызвать safety::feed() в обработчике»: так watchdog
// перестал бы замечать реальное зависание петли. Аварийная защита не должна
// обманываться тем, что её вызывает.
//
// Один активный поток: ESP8266WebServer обслуживает одно соединение.

// Опережающее объявление: потоковая выдача /api/export печатает адреса
// датчиков тем же форматтером, что и остальные обработчики. Само тело
// fmtRom() живёт ниже, вместе с прочими мелкими помощниками JSON.
static void fmtRom(char* out, size_t outLen, const uint8_t* rom);

// Что за поток идёт.
enum StreamKind : uint8_t {
    STREAM_NONE = 0,
    STREAM_GRAPH,          // кольцо 24 ч из ОЗУ
    STREAM_GRAPH_HISTORY,  // часовые агрегаты из Flash
    STREAM_EXPORT,         // /api/export
    STREAM_STATUS,         // /api/status [P0-1] — снимок тоже пошагово
    STREAM_SCAN,           // /api/wifi/scan [P2-2] — по одной сети за шаг
    STREAM_HISTORY,        // /api/history — циклы и оценки пошагово
    STREAM_FILE,           // файл LittleFS (app.js, стили, иконки)
};

// Шаги /api/status [P0-1]. Полный разбор — у streamStatusStep(); enum здесь,
// потому что границу ST_END читает sourceExhausted() ниже по файлу.
//
// Границы кластеров — консервативные статические максимумы (modeName <= 18,
// rom <= 17, fmtDuration <= 21, «%.2f» <= 43 байта, %u <= 10; экранированные
// строки пользователя — отдельные порции по TX_ESC_BOUND через txEsc()).
enum StatusStep : uint8_t {
    ST_HEAD = 0,   // {"mode":...,"modeCode":...,"lastReason":...
    ST_TEMPS_A,    // temperature, temperatureValid, filteredTemperature
    ST_TEMPS_B,    // setpoint, hysteresis, k
    ST_RELAY,      // relay..sensor1
    ST_CYCLE_NUM,  // счётчики циклов до outlierChannel
    ST_CYCLE_STR,  // currentCycle..powerOnResets (текстовые длительности)
    ST_STUCK,      // stuckTrips..powerOnResets
    ST_SENS_A,     // sensors{ rom0..failures0
    ST_SENS_B,     //           rom1..failures1
    ST_SENS_C,     //           slot0..lossEvents }
    ST_BACKUP_A,   // backup{ available..suspended
    ST_BACKUP_B,   //         coldStart..lastTempAgeSeconds }
    ST_SYS_A,      // system{ firmware..mdns
    ST_SYS_B,      //         uptimeSeconds..nvsEraseMsMax (+chipTemp на ESP32/C3)
    ST_SYS_C,      //         settingsDirty..cycleSaves
    ST_SYS_FLASH,  //         flash
    ST_DIAG,       // diagnostics{ outOfRangeErrors..stuckFalseAlarms
#if TH_HTTP_STREAM_DIAG
    // [AUD-07 14.10] Член enum ЗДЕСЬ обязан быть под тем же #if, что и case
    // в streamStatusStep(): при TH_HTTP_STREAM_DIAG=0 case скомпилирован
    // в ноль, но этот член оставался — и шаг ST_DIAG_TX не писал НИ БАЙТА.
    // На ESP8266 пустой шаг безобиден (сервис просто продолжит), а провайдер
    // streamContentProvider() трактует n==0 как КОНЕЦ ДОКУМЕНТА, и /api/status
    // обрывался ровно после diagnostics без wifi/clock/schedule — валидный
    // терминатор на неполном JSON. Поймано на стенде 14.10 (COM7) сразу после
    // включения DIAG=0: раньше этот конфиг на железе не гонялся.
    // Контракт: КАЖДЫЙ шаг обязан дописать ≥1 байт; пустой шаг на ESP32 —
    // это завершение потока, а не «переход к следующему».
    ST_DIAG_TX,    //              ,"tx":{...} — только при TH_HTTP_STREAM_DIAG
#endif
    ST_SYS_END,    // }} — закрывает diagnostics и system
    ST_WIFI_A,     // wifi{ connected, rssi, ip, mac
    ST_WIFI_B,     //       ssid, mdns
    ST_WIFI_C,     //       apActive..fails }
    ST_CLK_A,      // clock{ valid..local
    ST_CLK_B,      //        rtcPresent..rtcWrites
    ST_CLK_C,      //        sntpAttempts..graphBaseEpochHour }
    ST_SCHED,      // schedule{...}
#if TH_BLE_USE
    ST_SOURCE,     // source{...} — активный/предпочтительный источник
#endif
    ST_END,        // } — закрывает корень; дальше поток закрывается
};

// Шаги /api/wifi/scan [P2-2]: результат скана держат в себе РЕЗУЛЬТАТЫ
// драйвера (WiFi.SSID(i)), а не приложение, поэтому документ строится
// по одной сети за проход — сетей бывает до 20, по ~150 Б каждая, и именно
// этот документ прежним 3584-байтным буфером.
enum ScanStep : uint8_t {
    SH_HEAD = 0,   // {"scanning":false,"count":N,"networks":[
    SH_NET,        // по одной сети за проход; счётчик — g_stream.index
    SH_END,        // ]} — закрывает корень; дальше поток закрывается
};

// Шаги /api/history. Тот же приём, что у /api/status и /api/export: документ
// истории циклов был ПОСЛЕДНЕЙ фиксированной записью, ради которой общий
// буфер JSON держался 2048 Б (до 10 циклов с датами — ~1.7 КБ worst case).
// После перевода в поток буфер ужат до 1024 Б.
//
// Формат строки цикла и порядок полей НЕ меняются ни на байт: ответ читает
// data32/history.js (GET /api/history). Каждый кластер ≤ STREAM_ITEM_MAX
// (самая длинная запись цикла — ~150 Б), поэтому резерва места на шаг хватает.
enum HistoryStep : uint8_t {
    HS_HEAD = 0,   // {"heating":[
    HS_HEATING,    // один цикл нагрева за проход, затем ],"cooling":[
    HS_COOLING,    // один цикл остывания за проход, затем ],"counts":...
    HS_TAIL_A,     // lastHeating..estimatedCoolingSeconds
    HS_TAIL_B,     // backupAvailable..utcOffsetMin и закрывающая }
};

static struct {
    StreamKind kind    = STREAM_NONE;
    uint16_t   index   = 0;    // позиция в массиве (график) / элемент (экспорт)
    uint8_t    step    = 0;    // шаг документа (экспорт)
    uint16_t   total   = 0;    // сколько всего элементов (история)
    uint32_t   remain  = 0;    // сколько байт файла осталось отдать
    bool       first   = true; // первый элемент массива ещё не выведен
    bool       stalled = false;
    bool       ovf     = false;
    // Молчание клиента, отсчитываемое с последнего отправленного байта.
    uint32_t   lastProgressMs = 0;

    // [L-01] Момент РОЖДЕНИЯ потока — когда он занял слот обслуживания. В
    // отличие от startMs (который обнуляется каждым проходом и потому меряет
    // только бюджет прохода), bornMs живёт от начала до конца потока и меряет
    // ровно то, что нужно уступке: сколько слот уже занят.
    uint32_t   bornMs = 0;

    // [BUG-067] Номер потока. Порт возвращает его в обработчик разрыва
    // клиента (только там, где ответом владеет сетевой стек), чтобы закрытие
    // СТАРОГО соединения не сбросило состояние УЖЕ НАЧАВШЕГОСЯ потока.
    uint32_t   token = 0;

    // Бюджет текущего прохода.
    uint32_t   startMs = 0;
    uint32_t   sent    = 0;

    // /api/history: счётчики циклов и оценки, ЗАМОРОЖЕННЫЕ на старте потока.
    //
    // Зачем. Шаги отдают массивы по одному элементу за проход, а "counts" и
    // оценки пишутся в хвосте документа. При живом чтении цикл, завершившийся
    // между проходами, сделал бы "counts" несовпадающим с длиной уже отданных
    // массивов, — документ, который прежний единовременный сборщик произвести
    // не мог по построению. Ставятся в handleHistory() ДО streamRespondHead():
    // на ESP32 провайдер дёргается из задачи AsyncTCP и первый шаг может
    // выполниться сразу после begin.
    uint8_t  histHeat     = 0;   // heatingCount() на старте
    uint8_t  histCool     = 0;   // coolingCount() на старте
    uint32_t histLastHeat = 0;   // lastHeatingSeconds() на старте
    uint32_t histLastCool = 0;   // lastCoolingSeconds() на старте
    uint32_t histEstHeat  = 0;   // estimatedHeating() на старте
    uint32_t histEstCool  = 0;   // estimatedCooling() на старте

    // Источник исчерпан, осталось дослать накопленное и закрыть поток.
    bool       closing   = false;

    // [BUG-048] Терминатор документа уже дописан.
    //
    // Шаг потока вызывается на каждом проходе петли, а закрытие растянуто на
    // несколько проходов: после exhausting источника остаётся дослать
    // накопитель, и streamFinish() зовётся только когда он пуст. Значит шаг
    // входит и после exhausting, и любой дописываемый им хвост должен
    // дописываться РОВНО ОДИН РАЗ.
    //
    // Раньше шаги графиков писали "]}" при каждом вызове, и хвост успевал
    // уйти не весь (окно сокета меньше остатка накопителя — обычное
    // противодавление), после чего следующий проход дописывал "]}" ещё раз.
    // Клиент получал «валидный JSON, а потом мусор» и ронял график с
    // «Unexpected non-whitespace character after JSON». Это НЕ тот же механизм,
    // что [BUG-046] (неотправленный завершающий кадр), хотя симптом совпадал
    // в точности, из-за чего дефект и приняли за уже закрытый.
    bool       tailWritten = false;

    // Экспорт: снимок берётся ОДИН раз и переживает несколько проходов.
    // Иначе поля менялись бы посреди выгрузки и документ вышел бы
    // внутренне противоречивым (нагрев есть, а uptime уже другой).
    StatusSnapshot snap;
    Settings       set;

    // Файл LittleFS остаётся открытым между проходами: позиция
    // запоминается сама, а переоткрытие на каждом проходе означало бы
    // читать заголовок заново.
    File           file;
    char           path[32] = {0};   // только для журнала; 32 = как realPath в serveFile
} g_stream;

// Порции копятся здесь и уходят в сокет целиком. 512 байт помещаются в
// окно отправки ESP8266 (778..1072 байта), поэтому на порцию приходится
// ровно одна запись. Меньший буфер означал бы отдельную запись на каждый
// элемент JSON.
//
// [A-M9] Буфер статический, а не на стеке: бюджет стека ~1.5 КБ, и 512
// байт в самом глубоком месте вызова — треть этого бюджета. Прецедент
// g_serveBuf[1400] уже обоснован в serveFile().
static char   g_txBuf[TH_HTTP_STREAM_CHUNK];
static size_t g_txLen = 0;

static void txReset() { g_txLen = 0; }

// ---------------------------------------------------------------------------
//  Запись в сокет: только то, что сокет готов принять СЕЙЧАС
// ---------------------------------------------------------------------------
//
// [AUD-03] Здесь и в txFlushSome() сосредоточено главное правило потока: мы
// НЕ БЛОКИРУЕМСЯ на сокете. Никакого «ждать, пока клиент заберёт», никакого
// обрыва по таймауту записи.
//
// Первая реализация делала наоборот: write() с таймаутом 500 мс, и обрыв по
// неполной записи. На LAN-стенде это прошло, а на телефоне по 2.4 ГГц вернуло
// ровно тот симптом, который чинил 6d94f6c («интерфейс грузится с двадцатого
// рефреша»): у телефона в power-save окно приёмника мало, буфер отправки ESP
// заполняется, write() честно блокируется дольше 500 мс, и живой клиент
// объявлялся мёртвым. Обрезанный app.js = сломанный интерфейс.
//
// Разбор границы — в include/config.h, раздел «ГЛАВНОЕ ПРАВИЛО».
// Воспроизведение — tools/test_backpressure.ps1.

/**
 * Сколько байт полезной нагрузки одного кадра можно записать прямо сейчас.
 * 0 = писать нечего: сокет переполнен или клиент отвалился.
 */
// [AUD-029] Состояние предохранителя пола кучи. Не внутри streamChunkRoom(),
// чтобы паузу было видно и в момент, когда поток ещё не начат: сброс
// состояния делается восстановлением кучи, а не началом передачи.
static bool    s_streamHeapPaused   = false;
static uint32_t s_streamHeapPauseMs = 0;
static uint32_t s_streamHeapLogMs   = 0;

static size_t streamChunkRoom() {
    WiFiClient& cl = g_server.rawClient();
    if (!cl.connected()) return 0;

    // [AUD-029] ПОЛ КУЧИ (TH_HTTP_STREAM_HEAP_FLOOR, см. config.h).
    //
    // Медленный клиент держит очередь TCP TX полной минутами, и свободная
    // куча проваливается (замерено водяным знаком: до 384–824 Б в падающих
    // конфигурациях). При таком провале закрытый WiFi-драйвер в тракте
    // обработки beacon получает NULL от своей аллокации и копирует
    // константную таблицу по NULL — Exception 29 по ROM memcpy, ребут.
    // Это единственное доказанное место, где наш код может предотвратить
    // падение: не наливать очередь отправки, пока blob'у не из чего
    // аллоцировать. Медленный клиент этого не заметит — он и так читает
    // медленнее, чем очередь освобождается.
    //
    // Гистерезис (FLOOR/RESUME) не даёт паузе мигать на каждом кадре, а
    // сообщение о выходе печатается только если пауза была заметной (>=1 с):
    // кратковременные провалы — рабочий шум, а не события.
    const uint32_t heapNow = ESP.getFreeHeap();
    if (s_streamHeapPaused) {
        if (heapNow >= TH_HTTP_STREAM_HEAP_RESUME &&
            port::sysMaxFreeBlock() >= TH_HEAP_MIN_BLOCK) {
            s_streamHeapPaused = false;
            if (millis() - s_streamHeapPauseMs >= 1000u) {
                LOG_I("HTTP", "heap recovered to %u B, stream resumed",
                      (unsigned)heapNow);
            }
        } else {
            return 0;   // ждём: очередь ACK'ается, pbuf'ы освобождаются
        }
    } else if (port::heapLow()) {
        // [AUD-030] Условие паузы — общая политика port::heapLow(): свободная
        // куча ниже пола ИЛИ наибольший сплошной блок меньше TH_HEAP_MIN_BLOCK.
        // Вторая проверка самостоятельна: при фрагментации freeHeap может быть
        // выше пола, а блока на аллокацию blob'а (~212 Б) нет. Возобновление —
        // по гистерезисной паре FLOOR/RESUME И по восстановленному maxBlock:
        // иначе пауза, поставленная из-за фрагментации, снималась бы сразу же
        // (freeHeap при ней может быть выше RESUME) и осциллировала.
        s_streamHeapPaused   = true;
        s_streamHeapPauseMs  = millis();
        // Ограничение частоты, а не «один раз на паузу»: при придавленной
        // куче пол и восстановление осциллируют с периодом меньше секунды
        // (пауза снимается тихо, кадр пишет провал обратно), и протокол входа
        // печатался бы КАЖДЫЙ цикл. Максимум раз в 5 с — журнал остаётся
        // читаемым, а частый UART-вывод не искажает тайминг передачи.
        if (millis() - s_streamHeapLogMs >= 5000u) {
            s_streamHeapLogMs = millis();
            LOG_W("HTTP",
                  "heap floor %u B hit (free=%u B, maxBlock=%u B), stream paused - TCP TX queue is draining",
                  (unsigned)TH_HTTP_STREAM_HEAP_FLOOR, (unsigned)heapNow,
                  (unsigned)port::sysMaxFreeBlock());
        }
        return 0;
    }

    const int avail = cl.availableForWrite();
    // Запас 8 байт — на «%x\r\n» и «\r\n». Ниже 128 байт кадр не пишем:
    // служебные байты съели бы треть полезной нагрузки, и на длинном файле
    // получилась бы лавина крошечных кадров.
    if (avail < 128) return 0;
    size_t room = (size_t)avail - 8;
    if (room > TH_HTTP_STREAM_CHUNK) room = TH_HTTP_STREAM_CHUNK;
    return room;
}

/**
 * Записать одну порцию из накопителя, не блокируясь.
 * @return сколько байт ушло (0 = сокет не готов или клиент отвалился)
 */
static size_t txFlushSome() {
    if (g_txLen == 0) return 0;
    const size_t room = streamChunkRoom();
    if (room == 0) return 0;
    const size_t n = (room < g_txLen) ? room : g_txLen;
    if (g_stream.kind == STREAM_FILE) {
        // Файл идёт с Content-Length, то есть без обрамления кадра: тело
        // пишется в сокет как есть. Запись идёт через тот же порт, что и
        // chunked-ветка ниже, иначе счётчики TH_HTTP_STREAM_DIAG перестали бы
        // видеть отдачу файла вовсе.
        //
        // Короткая запись — НЕ ошибка и НЕ смерть клиента.
        //
        // ClientContext::_write_from_source() на ESP8266 крутится внутри себя,
        // пока не запишет всё или не выйдет таймаут записи. Поэтому write()
        // возвращает меньше, чем просили, даже при живом клиенте и даже когда
        // availableForWrite() только что отчитался о свободном месте.
        // Прежний код считал это «write failed despite free socket space» и
        // ОБРЫВАЛ поток — то есть обрезание зависело от скорости клиента, а
        // это ровно тот дефект, который здесь и чинится.
        //
        // Правильно: недописанный хвост остаётся в накопителе и уходит
        // следующим проходом. Медленный клиент этим замедляется, а обрыв
        // остаётся только тем, чем он и должен быть, — end-to-end проверкой
        // молчания TH_HTTP_STREAM_STALL_MS.
        const size_t writableBefore = g_server.rawClient().availableForWrite();
#if TH_HTTP_STREAM_DIAG
        const size_t got = port::streamWriteRaw(g_txBuf, n, writableBefore);
#else
        // ОТКАТ ДИАГНОСТИКИ (config.h, TH_HTTP_STREAM_DIAG = 0).
        //
        // Пункт (3) инструкции отката в config.h требовал вернуть этот вызов к
        // прямому g_server.rawClient().write(), но предыдущая редакция оставила
        // его БЕЗ #if, и сборка с TH_HTTP_STREAM_DIAG=0 не компилировалась вовсе
        // ('streamWriteRaw' is not a member of 'port'). То есть заявленный в
        // mem:esp8266_slow_client_crash «контрольный вариант без диагностики»
        // на текущем коде получить было нельзя — а без него никакая клетка
        // матрицы DIAG=0 не измерима.
        //
        // Поведение обеих ветвей одинаково: пишут те же n байт тем же сокетом и
        // возвращают фактически записанное. Различие только в измерениях.
        const size_t got =
            g_server.rawClient().write(reinterpret_cast<const uint8_t*>(g_txBuf), n);
        (void)writableBefore;
#endif
        if (got == 0) return 0;
        memmove(g_txBuf, g_txBuf + got, g_txLen - got);
        g_txLen -= got;
        g_stream.sent += (uint32_t)got;
        return got;
    }
    if (!writeChunked(g_txBuf, n)) {
        g_stream.stalled = true;
        return 0;
    }
    memmove(g_txBuf, g_txBuf + n, g_txLen - n);
    g_txLen -= n;
    g_stream.sent += (uint32_t)n;
    return n;
}

/**
 * Освободить в накопителе место под n байт.
 * @return false, если сокет не готов и места не хватит даже сейчас.
 *         Шаг потока на этом просто выходит и повторит работу в следующем
 *         проходе петли, не сдвигая свой индекс.
 */
static bool streamRoomFor(size_t n) {
    if (sizeof(g_txBuf) - 1 - g_txLen >= n) return true;
    txFlushSome();
    return sizeof(g_txBuf) - 1 - g_txLen >= n;
}

// ИНВАРИАНТ ЗАЩИТЫ ОТ ЗАДВОЕНИЯ (нашёл разбор P1/P2 06.10.2026).
//
// txFlushSome() выкладывает min(окно, накопитель), поэтому частичная выкладка
// ЗАКОННА: накопитель может остаться непустым между проходами. Отсюда правило
// для КАЖДОГО шага потока: кластер порций обязан НАЧИНАТЬСЯ проверкой
// streamRoomFor(STREAM_ITEM_MAX) (или txEsc, которая проверяет 240).
//
// Почему это спасает от дублей. Провал любой середины кластера оставляет в
// накопителе L > 127 Б (провал проверки 384 означает L > 127, провал txEsc с
// её порогом 240 — L > 271), а повторный вход кластера блокируется его же
// первой проверкой, пока выкладка не пройдёт целиком. Кластер без начальной
// проверки при повторном входе дописал бы свой заголовок («,»ssid»:»)
// ВТОРОЙ раз — это испорченный JSON.
//
// Прецедент того же класса: EXP_HEATING в streamExportStep() держит условие
// «if (index == 0) txAdd(заголовок массива)», а порции у него по 2-11 байт —
// они помещаются в остаток гарантированно, и повторный вход шага безопасен.
//
// [AUD-03 14.10] Этот «прецедент» оказался ложным: порция по 2-11 байт
// добавлялась на КАЖДОМ проходе без проверки, и при узком окне отправки
// накопитель набирал байт за байтом до переполнения → streamStop("response
// buffer overflow"). «Помещается в остаток» верно только для одного прохода.
// Теперь EXP_HEATING/EXP_COOLING/EXP_WEIGHTS резервируют место перед
// каждым проходом, как и все остальные шаги.

/**
 * Добавить одну порцию в накопитель.
 *
 * Переполнение не обрезает данные молча: выставляется ovf, и вызывающий
 * решает, что делать. Обрезанный JSON распарсится частично, и интерфейс
 * показал бы пустой график без единого признака ошибки — ровно тот дефект,
 * из-за которого /api/graph когда-то и ломался (см. класс ниже по истории).
 *
 * [AUD-03] Сначала ВЫЧИСЛЯЕТСЯ нужная длина, и только потом решается судьба
 * накопленного. Первая версия проверяла `g_txLen >= sizeof(g_txBuf) - 1`,
 * то есть выносила накопленное только когда буфер был почти полон, и
 * порция, не поместившаяся в остаток, объявлялась переполнением. На стенде
 * это выглядело так: /api/export обрывался на 6-м запросе из 12
 * («response buffer overflow»), а /api/graph и файлы проходили — у них
 * порции либо крошечные, либо пишутся прямо в буфер с проверкой остатка.
 * Теперь длина известна заранее, и накопленное выносится ровно тогда, когда
 * новая порция в остаток не влезает.
 */
static void txAdd(const char* fmt, ...) {
    if (g_stream.ovf || g_stream.stalled) return;

    // [AUD-03] Место заранее обеспечено вызывающим (streamRoomFor), поэтому
    // порция не может не влезть. Проверка остаётся: она ловит ошибку
    // форматирования, а не молча обрезает данные.
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(g_txBuf + g_txLen, sizeof(g_txBuf) - g_txLen, fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof(g_txBuf) - g_txLen) {
        LOG_E("HTTP", "%s: item does not fit stream buffer", g_stream.path);
        g_stream.ovf = true;
        return;
    }
    g_txLen += (size_t)n;
}

/**
 * Добавить число с плавающей точкой [P0-1].
 *
 * Повторяет Json::addF: нечисловое значение (nan/inf) — это null, а не подмена
 * нулём, см. [D-13] у Json. Пользователь значения этого помощника — температуры
 * и уставки; худший строковый вид «%.2f» принят за 43 байта (теоретический
 * максимум формата), все границы кластеров ниже посчитаны с этим запасом.
 */
static void txAddF(float v, int prec) {
    if (!Json::isFiniteFloat(v)) { txAdd("null"); return; }
    txAdd("%.*f", prec, (double)v);
}

/**
 * Добавить строку с JSON-экранированием [P0-1]. Повторяет Json::str([D-08]):
 * кавычка/слэш экранируются, управляющие байты — «\u00XX»; переполнение не
 * глотается молча, а помечает ovf — вызывающий оборвёт поток с журналом.
 *
 * Экран вычисляется во временный буфер на стеке. Наибольший экранруемый
 * аргумент — SSID из char[37]: худший случай (все 36 байтов управляющие,
 * по 6 символов на каждый) занимает 218 байт плюс кавычки, поэтому буфер
 * 240, а место в накопителе обеспечивает txEsc() ниже. Байт с кодом >= 0x80
 * (UTF-8) проходит как есть — то же поведение, что у Json::str.
 */
static void txAddEsc(const char* v) {
    char esc[240];
    size_t o = 0;
    esc[0] = '\0';
    if (v) {
        for (const char* p = v; *p; ++p) {
            const unsigned char c = (unsigned char)*p;
            if (o + 7 >= sizeof(esc)) { g_stream.ovf = true; return; }
            if (c == '"' || c == '\\') {
                esc[o++] = '\\';
                esc[o++] = (char)c;
            } else if (c < 0x20) {
                o += (size_t)snprintf(esc + o, sizeof(esc) - o, "\\u%04x", (unsigned)c);
            } else {
                esc[o++] = (char)c;
            }
        }
    }
    esc[o] = '\0';
    txAdd("\"%s\"", esc);
}

/** Худший экран строки-аргумента: SSID/apSsid (36 байтов) → 218 + кавычки. */
#define TX_ESC_BOUND 240

/**
 * Экранированная строка с обеспечением места [P0-1].
 *
 * Строки, вводимые пользователем (SSID, имя хоста), в худшем случае занимают
 * до 218 байт накопителя — больше кластера STREAM_ITEM_MAX. Поэтому каждая
 * экранированная порция обеспечивает место ОТДЕЛЬНО; false = места нет,
 * шаг потока выйдет и повторит порцию в следующем проходе петли.
 */
static bool txEsc(const char* v) {
    if (!streamRoomFor(TX_ESC_BOUND)) return false;
    txAddEsc(v);
    return true;
}

// ---------------------------------------------------------------------------
//  Жизненный цикл потока
// ---------------------------------------------------------------------------
//
// ---------------------------------------------------------------------------
//  ПОЧЕМУ ОТВЕТ ПИШЕТСЯ МИМО ЯДРА СЕРВЕРА
// ---------------------------------------------------------------------------
// Первая версия потоковой отдачи использовала ядро:
// setContentLength(CONTENT_LENGTH_UNKNOWN) + send(200, ...). На стенде это
// дало обрыв: клиент получал заголовки и ПУСТОЕ тело.
//
// Причина найдена в ESP8266WebServer-impl.h:
//
//     void _handleRequest() {
//       handled = _currentHandler->handle(*this, _currentMethod, _currentUri);
//       ...
//       if (handled) _finalizeResponse();     // <-- сразу после обработчика
//     }
//     void _finalizeResponse() {
//       if (_chunked) sendContent(emptyString);   // завершающий пустой чанк
//     }
//
// Ядро завершает chunked-поток В ТОТ ЖЕ МОМЕНТ, когда обработчик вернул
// управление. Наш обработчик к этому моменту отдал только заголовок, тело
// ещё лежало в накопителе — и клиент честно получил документ без тела, то
// есть /api/graph с обрезанным JSON. Дописывать тело после этого бессмысленно:
// завершающий чанк уже ушёл, а наши кадры клиент читал как начало нового
// ответа (это и давало «сервер нарушил протокол» на следующем запросе).
//
// Значит ответ НЕЛЬЗЯ переживать границу обработчика средствами ядра: поток
// либо живёт целиком внутри обработчика (и блокирует петлю, что и было
// исходным дефектом), либо не использует режим ядра вовсе.
//
// Поэтому поток пишет ответ сам: статусная строка, заголовки, кадры
// chunked-кодирования и завершающий пустой кадр. Ядро при этом остаётся
// только парсером запроса и продолжает работать как раньше: sendHeader(),
// setContentLength(CONTENT_LENGTH_UNKNOWN) и send() в потоковом пути НЕ
// вызываются, поэтому _chunked остаётся false и _finalizeResponse() не
// добавляет ничего. Заодно исчезает и утечка заголовков: sendHeader() пишет
// в общий буфер _responseHeaders ядра, который достался бы СЛЕДУЮЩЕМУ
// ответу, — в потоковом пути таких вызовов больше нет.
// ---------------------------------------------------------------------------

/** Начать поток: уменьшить таймаут записи сокета, обнулить счётчики. */
static void streamBegin(StreamKind kind);

// Шаг /api/status: определён ниже, вместе с fmtDuration/fmtRom, которые он
// использует; нужен здесь — streamService() и streamContentProvider() его дёргают.
static void streamStatusStep();

// Шаг результата Wi-Fi-скана: определён рядом с handleWifiScan() вместе с
// данными скана, которые он читает; нужен здесь по той же причине.
static void streamScanStep();

// Шаг /api/history: определён рядом с handleHistory() вместе с форматом
// строки цикла; нужен здесь по той же причине.
static void streamHistoryStep();

/** Провайдер для платформ, где потоком управляет сетевой стек.
 *  Определён ниже, вместе с телом, и объявлен здесь, потому что
 *  streamRespondHead() — раньше по файлу — передаёт его в порт. */
static size_t streamContentProvider(uint8_t* data, size_t len);

/** Провайдер ответа на HEAD: всегда сразу закрывает документ пустым телом.
 *  Нужен отдельно от streamContentProvider, чтобы у тела не было ни одного
 *  байта и ни одного шага автомата (на HEAD тело не читается, RFC 9110). */
static size_t streamHeadOnlyProvider(uint8_t* data, size_t len);

/** Общая часть закрытия потока: сброс автомата и проверка терминатора.
 *  Определена ниже вместе с streamFinish(). */
static void streamFinishState();

/** Оборвать поток: закрыть файл, сокет и сбросить состояние. */
static void streamAbort() {
    g_stream.kind    = STREAM_NONE;
    g_stream.stalled = false;
    g_stream.file.close();
    txReset();
    g_server.rawClient().setTimeout(TH_HTTP_STREAM_DEFAULT_WRITE_MS);
    g_server.rawClient().stop();
}

// [BUG-067] Клиент разорвал chunked-ответ, не дочитав документ.
//
// Провайдер — единственный, кто сообщает о конце потока (возврат 0), и стек
// перестаёт его звать сразу после разрыва. Без этого уведомления состояние
// потока остаётся занятым: следующий GET получает 503 «stream in progress,
// retry» и так до перезагрузки. На стенде .168 (ESP32-C3) это воспроизводится
// RST посреди /api/graph/history, на котле .105 выглядело как «страницы
// График и История открываются, но данных нет».
//
// Токен обязателен: разрыв старого соединения может прийти уже после старта
// следующего потока (клиент закрывает сокет асинхронно). Сбрасывать чужой
// поток по этому событию нельзя.
static void streamClientGone(uint32_t token) {
    if (g_stream.kind == STREAM_NONE || token == 0 || g_stream.token != token) return;
    LOG_W("HTTP", "%s: client gone before document end - stream released",
          g_stream.path);
    streamAbort();
}

// Номер следующего потока. 0 зарезервирован за ответами без состояния (HEAD).
static uint32_t s_streamSeq = 0;

static void streamBegin(StreamKind kind) {
    // [BUG-067] Токен публикуется ДО kind. Обратный порядок оставлял окно, в
    // котором kind уже новый, а token ещё старый: запоздавший onDisconnect
    // прошлого потока совпадал по токену и сбрасывал только что начатый.
    if (++s_streamSeq == 0) ++s_streamSeq;
    g_stream.token   = s_streamSeq;
    g_stream.kind    = kind;
    g_stream.index   = 0;
    g_stream.step    = 0;
    g_stream.total   = 0;
    g_stream.remain  = 0;
    g_stream.first   = true;
    g_stream.stalled = false;
    g_stream.ovf     = false;
    g_stream.closing = false;
    // [L-01] Отсчёт занятия слота начинается ЗДЕСЬ, а не в streamRespondHead():
    // между вызовами есть окно, в котором поток уже создан, но заголовки ещё
    // не ушли, и клиент в этот момент ещё не считается занявшим слот.
    g_stream.bornMs  = millis();
    // [BUG-048] Новый поток начинается без терминатора, иначе первый же
    // повторный вызов шага после exhausting посчитал бы хвост уже написанным.
    g_stream.tailWritten = false;
    txReset();
    // [AUD-03] Страховка на случай, когда сокет отчитался о свободном месте,
    // а запись всё-таки встала. Решения об обрыве по нему НЕ принимается —
    // обрыв по таймауту записи и есть тот дефект, который ломал отдачу на
    // телефоне по 2.4 ГГц. Client::setTimeout() на ESP8266 принимает
    // МИЛЛИСЕКУНДЫ (Stream.h), в отличие от Print::setTimeout().
    g_server.rawClient().setTimeout(TH_HTTP_STREAM_WRITE_MS);
    g_stream.lastProgressMs = millis();
    //
    // Бюджет обнуляется НЕ здесь: это разрез на один проход петли, и его
    // надо сбрасывать в streamService() перед каждым проходом. Обнуление
    // здесь означало бы, что через 50 мс отдача встала бы навсегда.
}

// Дополнительные заголовки ответа. Не может быть указателем на строку из
// flash: ответ собирается целиком в одном буфере.
struct StreamHeaders {
    const char* cacheControl;      // nullptr = no-store по умолчанию
    const char* contentEncoding;   // nullptr = без сжатия
    const char* contentDisposition;// nullptr = без вложения
    bool        legacyNoCache;     // Pragma/Expires для клиентов HTTP/1.0
    // Размер тела, если он известен ЗАРАНЕЕ. Тогда вместо
    // Transfer-Encoding: chunked пишется Content-Length, и тело уходит в
    // сокет без обрамления кадра. 0 = размер неизвестен, отдаём chunked.
    size_t      contentLength;
};

/**
 * Начать поток и отправить заголовки ответа 200.
 *
 * @param kind        что за поток
 * @param contentType MIME-тип тела
 * @param extra       дополнительные заголовки
 * @param head        уже собранное начало документа, может быть пустым
 */
static bool streamRespondHead(StreamKind kind, const char* contentType,
                               const StreamHeaders& extra, const char* head) {
    // [L-04] ОТКАЗ ОТ ПОТОКА ПРИ АВАРИЙНОМ ПРОВАЛЕ КУЧИ.
    //
    // Замер на стенде 11.10.2026: один запрос /api/status за раз отдавался
    // 10 раз из 10 целиком (куча 6.0–7.5 КБ), а шесть одновременных запросов
    // — как открывает браузер при обновлении страницы — обрывали его на
    // 50–2999 байтах из 3153. Пары одновременных соединений хватает, чтобы
    // удержать lwIP-буферы, и куча уходит за пол TH_HTTP_STREAM_HEAP_FLOOR:
    // в журнале «heap critical - aborting stream status» до четырёх раз за
    // 0.2 с.
    //
    // Почему отвечать отказом, а не бросаться отдавать. Поток, начатый при
    // heapCritical(), обречён: [AUD-030] оборвёт его через несколько
    // проходов, послав клиенту ЗАГОЛОВКИ 200 и не дописав тело. Браузер
    // считает такой ответ успешным, получает оборванный JSON — и интерфейс
    // молча теряет данные: getJSON().catch() в app.js глотает ошибку, поэтому
    // на экране нет ни кода, ни сообщения, просто «грузится не полностью».
    //
    // Поэтому здесь поток НЕ начинается вовсе, а клиент сразу получает
    // маленький ответ 503 с телом в стиле остальных ошибок API. Он однозначно
    // ошибка: обладатель видит причину, а повторная попытка (следующий такт
    // опроса или обновление страницы) проходит уже на восстановленной куче.
    //
    // [BUG-064] ФАЙЛЫ ТОЖЕ ОТКАЗЫВАЮТСЯ. Прежняя оговорка «для файлов отказ
    // хуже обрыва» измерена и ОПРОВЕРГНУТА стендом 14.10 (COM10): после
    // ребута OTA загрузка страницы трижды за 3 секунды запрашивала
    // /pages.js, каждый раз поток срывался на «heap critical» (free=1496 Б)
    // посреди тела — <script> получал недописанный файл, onerror, и
    // loadModule() повторял запрос. Шторм повторов сам держал кучу в
    // провале: за 10 с устройства три потока по 17 КБ и три ответа 503.
    // Отказ 503 на старте НЕ начинает поток вообще (17 КБ не льются в
    // очередь), onerror у <script> срабатывает так же, и повтор уходит
    // уже на восстановленной куче. Обрыв посреди тела для браузера
    // неотличим от отсутствия файла, а 503 — это ответ: он лечится
    // повтором, а не рвёт раздел навсегда.
    //
    // [AUD-04 14.10] ОТКАЗЫВАЕМ ТАКЖЕ ПРИ heapLow(). Пауза потока живёт по
    // heapLow() (free < TH_HTTP_STREAM_HEAP_FLOOR=3072 ИЛИ maxBlock < 512),
    // а отказ в старте проверял только heapCritical() (лопнувший ниже 1536).
    // В окне 1536 ≤ free < 3072 поток СТАРТОВАЛ — шлёт 200 и заголовки, —
    // тут же вставал на паузу и через TH_HTTP_STREAM_STALL_MS рвался
    // mid-body: ровно тот «обречённый поток», что описан выше, только с
    // узкой кучой вместо аварийной. Отказ ДО заголовков лечится повтором
    // (onerror/следующий такт опроса), обрыв после них — нет. Гистерезис
    // самой паузы (FLOOR 3072 / RESUME 3584) не тронут. На ESP32 условие
    // не действует: chunkedStreamAvailable() == true, а heapLow() там —
    // заглушка false.
    if (!port::chunkedStreamAvailable() &&
        (port::heapLow() || port::heapCritical())) {
        LOG_W("HTTP", "%s: heap low, not starting a doomed stream", g_stream.path);
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"device busy, retry\"}");
        return false;
    }

    // HEAD: заголовки уходят как у GET, тело — пустое (RFC 9110: ответ на
    // HEAD — те же заголовки, что и на GET, но без тела). Проверяется ДО
    // streamBegin(): состояние потока для HEAD не заводится вовсе — тело не
    // производит ни один шаг, а закрытие документа делают те же механизмы,
    // что и у обычного ответа. Нужно health-check'ам и прокси, которые
    // опрашивают существование ресурса без загрузки тела.
    const bool headOnly = g_server.req().method() == port::Method::kHead;

    // [AUD-011] На ESP32 запросы обслуживаются НЕСКОЛЬКИМИ задачами AsyncTCP
    // (это отмечено в port/http.cpp:325-333), а буфер потока и его состояние
    // — общие, одни на все запросы. Второй запрос, начавший поток, обнулял
    // g_stream/g_txBuf НА СЕРЕДИНЕ первого, и клиент получал смесь двух
    // документов (не ошибку памяти, а именно подмену содержимого).
    //
    // [AUD-004, ревью] Основная проверка стоит В ОБРАБОТЧИКАХ (refuseIfStreamBusy)
    // — до того, как они трогают g_stream.path/g_stream.snap. Здесь остаётся
    // запасной вариант на случай, если какой-то путь запуска потока забудет про
    // раннюю проверку. Текст отказа отличается от отказа по нехватке памяти
    // («device busy»), чтобы по коду ответа было видно, что произошло.
    //
    // [BUG-067] HEAD по-прежнему не занимает слот: он не заводит состояние
    // g_stream и с 2.2.5 несёт СВОЙ провайдер в замыкании порта, поэтому
    // больше не может подменить провайдер идущего GET. Проверка занятости
    // относится только к настоящим потокам.
    if (!headOnly && g_stream.kind != STREAM_NONE) {
        LOG_W("HTTP", "%s: another stream is in progress - busy", g_stream.path);
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"stream in progress, retry\"}");
        return false;
    }

    if (!headOnly) streamBegin(kind);

    // Начало документа — обычный текст. На ESP32 оно уходит в тот же
    // накопитель, что и остальные порции, и забирает его провайдер. На ESP8266
    // оно пишется в сокет сразу, отдельным вызовом ниже, — иначе было бы
    // записано дважды.
    if (port::chunkedStreamAvailable()) {
        if (head && *head && !headOnly) txAdd("%s", head);
        const char* cache = extra.cacheControl ? extra.cacheControl
                                               : "no-store, no-cache, must-revalidate";
        if (!port::beginChunkedStream(200, contentType, cache,
                                      extra.contentEncoding,
                                      headOnly ? streamHeadOnlyProvider
                                               : streamContentProvider,
                                      headOnly ? 0 : g_stream.token)) {
            LOG_W("HTTP", "%s: cannot open chunked response",
                  g_stream.path);
            streamAbort();
            return false;
        }
        // false для HEAD: ответ уже открыт (пустым документом), а состояние
        // потока вызывающему настраивать нечего.
        return !headOnly;
    }

    char hdr[400];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: %s\r\n"
                     "Cache-Control: %s\r\n",
                     contentType,
                     extra.cacheControl ? extra.cacheControl
                                        : "no-store, no-cache, must-revalidate");
    if (n > 0 && n < (int)sizeof(hdr) && extra.legacyNoCache) {
        n += snprintf(hdr + n, sizeof(hdr) - (size_t)n,
                      "Pragma: no-cache\r\nExpires: 0\r\n");
    }
    if (n > 0 && n < (int)sizeof(hdr) && extra.contentEncoding) {
        n += snprintf(hdr + n, sizeof(hdr) - (size_t)n,
                      "Content-Encoding: %s\r\nVary: Accept-Encoding\r\n",
                      extra.contentEncoding);
    }
    if (n > 0 && n < (int)sizeof(hdr) && extra.contentDisposition) {
        n += snprintf(hdr + n, sizeof(hdr) - (size_t)n,
                      "Content-Disposition: %s\r\n", extra.contentDisposition);
    }
    // Файл уходит с Content-Length, а не chunked, потому что размер известен
    // заранее: beginFileStream() его получает. Практические следствия, все
    // проверенные на стенде 05.10.2026:
    //   * ОДИН вызов cl.write() на порцию вместо трёх (writeChunked() пишет
    //     "%zx\r\n", данные и "\r\n" тремя отдельными вызовами);
    //   * клиент, получивший меньше байт, чем объявлено, ВИДИТ обрыв по
    //     длине — раньше обрезанный chunked-документ выглядел как корректный;
    //   * платформы сравнялись: ESP32 уже отдаёт файл с Content-Length, и
    //     tools\test_backpressure.ps1 проверяет именно эту форму.
    //
    // ЧЕГО ЭТА ПРАВКА НЕ ДЕЛАЕТ. Она НЕ является причиной обрыва под
    // медленным клиентом и причиной его не устраняет: с ней крэш
    // воспроизводился 3 раза из 3. Настоящая причина падения ESP8266 — не
    // разобранный до конца дефект пути передачи WiFi при нехватке запаса
    // памяти; см. mem:esp8266_slow_client_crash. Этот пункт взят как
    // самостоятельное улучшение, а не как лечение.
    if (extra.contentLength > 0) {
        n += snprintf(hdr + n, sizeof(hdr) - (size_t)n,
                      "Content-Length: %u\r\n",
                      (unsigned)extra.contentLength);
    } else {
        n += snprintf(hdr + n, sizeof(hdr) - (size_t)n,
                      "Transfer-Encoding: chunked\r\n");
    }
    if (n <= 0 || n >= (int)sizeof(hdr)) {
        LOG_E("HTTP", "stream response header overflow");
        streamAbort();
        return false;
    }
    n += snprintf(hdr + n, sizeof(hdr) - (size_t)n,
                  // Соединение закрывается после передачи: пока идёт поток,
                  // ядро сервера ответ не дочитывает и может оборвать клиента
                  // по своему таймауту удержания (HTTP_MAX_CLOSE_WAIT).
                  // Обещать keep-alive было бы враньём.
                  "Connection: close\r\n"
                  "\r\n");

    WiFiClient& cl = g_server.rawClient();
    // [BUG-040] Тот же молчаливый обрыв, что и в pumpStream(): клиент уже
    // отвалился к моменту ответа. Логируем, иначе в логе не остаётся следов.
    if (!cl.connected()) {
        LOG_W("HTTP", "client gone before response headers (%s)", g_stream.path);
        streamAbort(); return false;
    }
    if (cl.write(reinterpret_cast<const uint8_t*>(hdr), (size_t)n) != (size_t)n) {
        LOG_W("HTTP", "%s: cannot send response headers", g_stream.path);
        streamAbort();
        return false;
    }
    if (headOnly) {
        // HEAD: тела нет. Chunked-документ закрываем пустым кадром («0\r\n\r\n»)
        // — это и есть пустое тело; ответ с Content-Length завершён заголовками,
        // писать больше нечего. Вид обрамления — тот же, по которому выше
        // собран заголовок: contentLength == 0 означает chunked.
        if (extra.contentLength == 0 && !writeChunked("", 0)) {
            LOG_W("HTTP", "%s: final chunk not sent, aborting connection",
                  g_stream.path);
            streamAbort();
            return false;
        }
        return false;
    }
    if (head && *head && !writeChunked(head, strlen(head))) {
        g_stream.stalled = true;
        streamAbort();
        return false;
    }
    return true;
}

static void streamAbort();

/** Часть закрытия, общая для обеих платформ: сброс состояния автомата и
 *  проверка терминатора документа. Сокетные действия — только ESP8266, на
 *  ESP32 потоком управляет сетевой стек. */
static void streamFinishState() {
    // [BUG-048] Страховка на тот же класс дефекта с другой стороны. Терминатор
    // документа дописывает шаг, а закрытие растянуто на несколько проходов, и
    // если бы он по какой-то причине не был дописан ни разу, клиент получил бы
    // ОБРЕЗАННЫЙ, а не испорченный JSON — а тот симптом выглядит совсем иначе
    // («неожиданный конец ввода»), поэтому заметить его трудно. Проверка
    // ловит это на устройстве, а не в интерфейсе.
    //
    // Проверка ДО обнуления kind: дальше он уже STREAM_NONE и условие не
    // сработает никогда.
    const bool isGraph = (g_stream.kind == STREAM_GRAPH ||
                          g_stream.kind == STREAM_GRAPH_HISTORY ||
                          g_stream.kind == STREAM_STATUS ||
                          g_stream.kind == STREAM_SCAN);
    const bool tailOk = g_stream.tailWritten;

    g_stream.kind = STREAM_NONE;
    g_stream.file.close();

    if (isGraph && !tailOk) {
        LOG_E("HTTP",
              "%s: document terminator was never written - response is truncated",
              g_stream.path);
    }
}

/**
 * Закрыть поток штатно.
 *
 * Вызывается ТОЛЬКО когда накопитель пуст: закрытие может растянуться на
 * несколько проходов, пока клиент заберёт остаток. Завершающий кадр
 * отправляется последним и тоже может потребовать отдельного прохода.
 */
static void streamFinish() {
    // Вид обрамления нужно запомнить ДО streamFinishState(): тот обнуляет
    // kind, и после этого вид уже не определить.
    //
    // Файл отдаётся с Content-Length (размер известен заранее), и добивать
    // его терминатором chunked НЕЛЬЗЯ: это 5 байт («0\r\n\r\n») ПОСЛЕ
    // объявленной длины. Нарушение протокола, найдено на стенде
    // 05.10.2026: устройство отдавало `Content-Length: 30036`, а тело
    // приходило длиной 30041 байт, и tools\test_streams.ps1 падал на
    // «content differs! got 30041 bytes». Раньше это не было видно, потому
    // что файл шёл chunked'ом и дечанкер лишние 5 байт съедал.
    //
    // На keep-alive эти байты считались бы началом СЛЕДУЮЩЕГО ответа, то
    // есть тот же класс повреждения, что чинил [BUG-046].
    const bool chunkedFramed = (g_stream.kind != STREAM_FILE);

    streamFinishState();
    g_server.rawClient().setTimeout(TH_HTTP_STREAM_DEFAULT_WRITE_MS);
    // Завершающий пустой кадр пишем сами (см. разбор выше): sendContent_P()
    // ядра при _chunked == false не делает ничего, а полагаться на
    // _finalizeResponse() нельзя — он отработал ещё в обработчике.
    //
    // [BUG-046] Результат writeChunked() РАНЬШЕ НЕ ПРОВЕРЯЛСЯ, и это портило
    // ответ клиенту. Пока завершающий кадр не ушёл, браузер не видел конца
    // потока и продолжал читать по тому же соединению — а устройство, считая
    // поток закрытым, обслуживало на этом сокете следующий запрос. Следующий
    // ответ приклеивался к телу первого.
    //
    // Симптом ровно такой и выглядел загадочно: интерфейс показывал
    // «Unexpected non-whitespace character after JSON at position N», где N —
    // конец ПЕРВОГО, корректного документа. Наблюдалось 01.10.2026 на
    // 24-часовом графике после ~2 ч работы, при живом устройстве и нормальных
    // данных, поэтому график просто переставал обновляться.
    //
    // Обрыв здесь лучше склейки: клиент получит сетевую ошибку вместо чужого
    // ответа и повторит запрос сам (fetch это умеет). Молчаливый возврат при
    // неудаче означал ровно то, ради чего класс вынесен отдельным пунктом.
    if (chunkedFramed && !writeChunked("", 0)) {
        LOG_W("HTTP", "%s: final chunk not sent, aborting connection", g_stream.path);
        streamAbort();
        return;
    }
    // Ответ с Content-Length завершён целиком уже самим телом: длина
    // объявлена и выдана, и клиенту не нужно ни терминатора, ни закрытия по
    // chunked-правилам. Сокет закрывается дальше как обычно — заголовок
    // обещал Connection: close.
    // Сокет ЗДЕСЬ НЕ ЗАКРЫВАЕМ, хотя заголовок обещал Connection: close.
    //
    // На стенде это выглядело так: сразу после завершающего кадра клиент
    // получал обрыв — curl завершался кодом 18 («передана только часть
    // файла»), а Invoke-RestMethod падал с «соединение разорвано». Причина
    // не в протоколе: последние сегменты ещё лежали в буфере отправки, и
    // stop() закрывал сокет, не дав им уйти.
    //
    // Соединение отпускает сам сервер на следующем же проходе петли: клиент
    // закрывает свою сторону, увидев Connection: close, а если не закрывает —
    // ядро снимает клиента по своему таймауту удержания (HTTP_MAX_CLOSE_WAIT).
}

/** Исчерпан ли бюджет текущего прохода петли.
 *
 *  ГЛАВНОЕ, ЧТО ЗДЕСЬ ВАЖНО: на платформе, где потоком управляет сетевой сток,
 *  бюджет НЕ применяется, и это не оптимизация, а условие корректности.
 *
 *  Бюджет отсчитывается по `g_stream.startMs` и `g_stream.sent`, а обнуляет их
 *  streamService() — функция, которая на такой платформе выходит сразу, потому
 *  что дёргать шаги из петли значило бы мешать двум исполнителям одного
 *  автомата. Значит на ESP32 счётчики навсегда остаются нулевыми, и
 *  `millis() - startMs < 50` истинно только первые 50 мс после загрузки.
 *
 *  На стенде это выглядело как «графики не работают на ESP32»: /api/graph и
 *  /api/graph/history отдавали начало документа без единой точки и без
 *  закрывающего "]}" — то есть невалидный JSON, который браузер роняет на
 *  parse. /api/export при этом оставался целым: его шаг бюджет не спрашивает,
 *  и именно поэтому дефект не попал в проверки. Данных, чтобы увидеть это на
 *  стенде, не было (датчиков к ESP32 не подключено), и вывод сделан по коду.
 *
 *  Ограничивать там нечего: провайдер вызывается из задачи AsyncTCP, а не из
 *  петли, и за один вызов формирует не больше накопителя (512 Б) — цикл шага
 *  упирается в streamRoomFor(). То есть бюджет там был не защитой, а поломкой. */
static bool streamBudgetLeft() {
    if (port::chunkedStreamAvailable()) return true;
    if (g_stream.sent >= TH_HTTP_STREAM_BUDGET_BYTES) return false;
    return (uint32_t)(millis() - g_stream.startMs) < TH_HTTP_STREAM_BUDGET_MS;
}

static void streamStop(const __FlashStringHelper* why) {
    LOG_W("HTTP", "%s (%s)", why, g_stream.path);
    streamAbort();
}

// ---------------------------------------------------------------------------
//  Пошаговая выдача
// ---------------------------------------------------------------------------
//
// Каждый шаг производит столько данных, сколько влезает в накопитель, и
// возвращает управление петле. Сокет не ждёт НИКОГДА: если места в нём
// сейчас нет, шаг просто выходит и повторит ту же работу в следующем
// проходе, не сдвинув свой индекс. Отсюда важное свойство: чем медленнее
// клиент, тем больше проходов — но ни один проход не длиннее обычного.
//
// Место под порцию запрашивается ДО её формирования (streamRoomFor).
// Это заменило прежнюю схему «накопить, потом разом выложить»: при полном
// буфере и медленном клиенте та выкладывала пустое место как переполнение.

// Максимальный размер порции, формируемой шагами ниже. Должен быть не меньше
// любой одиночной txAdd() и меньше буфера.
static_assert(STREAM_ITEM_MAX < TH_HTTP_STREAM_CHUNK,
              "порция потока должна помещаться в накопитель целиком");
static_assert(STREAM_ITEM_MAX + 8 < TH_HTTP_STREAM_CHUNK,
              "в накопителе должен оставаться запас под служебные байты кадра");

/** /api/graph: кольцо в ОЗУ, до 288 точек по 5 минут. */
//
// Формат точки прежний и компактный: [uptime, raw*100, filt*100,
// setp*100, relay, mode]. Целочисленные сотые градуса экономят около 40%
// трафика по сравнению с плавающей точкой, а менять формат нельзя — его
// разбирает data/app.js.
static void streamGraphStep() {
    // ВАЖНО: счётчик uint16_t, а не uint8_t. Ёмкость кольца 288 больше
    // 255, и при uint8_t индекс переполнялся бы на 256-м шаге и цикл отдачи
    // не закончился бы никогда.
    // "[19660500,-32768,-32768,32767,1,1]" = 34 байта: время — 8 цифр
    // (слот uint16 * TH_GRAPH_SLOT_SEC, предел 19660500 с = 227 суток).
    // Прежние 32 были МЕНЬШЕ реального максимума (36 при 10-значных секундах)
    // и оставляли узкое окно, где streamRoomFor(32) проходил, а порция в
    // остаток не влезала → ovf → обрыв потока. Резерв с запасом.
    const size_t item = 40;
    // [BUG-048] Число элементов ФИКСИРУЕТСЯ при старте потока, а не
    // перечитывается из живого кольца на каждом проходе. Иначе новая
    // 5-минутная точка, доехавшая посреди отдачи, продлевала бы массив уже
    // ПОСЛЕ написанного "]}" — и клиент получал точку после конца документа.
    // Для STREAM_GRAPH_HISTORY так уже сделано, здесь это было второй половиной
    // того же дефекта.
    const uint16_t total = g_stream.total;
    while (g_stream.index < total && streamBudgetLeft()) {
        if (!streamRoomFor(item)) return;   // повторим в следующем проходе
        GraphPoint p;
        if (!graphHistory().get(g_stream.index, p)) {
            // Кольцо в ОЗУ расходится с ответом только если перезаполнилось
            // прямо во время отдачи. Останавливаться здесь нельзя: массив
            // остался бы без закрывающих "]}" и клиент получил бы невалидный
            // JSON. Пропускаем индекс и идём дальше.
            g_stream.index++;
            continue;
        }
        txAdd(g_stream.first ? "[%u,%d,%d,%d,%u,%u]" : ",[%u,%d,%d,%d,%u,%u]",
              (unsigned)graphHistory().uptimeSec(p),
              (int)p.raw, (int)p.filt, (int)p.setp,
              (unsigned)p.relay, (unsigned)p.mode);
        g_stream.first = false;
        g_stream.index++;
    }
    // [BUG-048] Терминатор дописывается ОДИН раз за поток. Шаг входит и после
    // exhausting источника (закрытие растянуто на несколько проходов), и раньше
    // он дописывал "]}" на каждом таком проходе, то есть столько раз, сколько
    // хвост не уходил целиком за один flush.
    if (!g_stream.tailWritten && g_stream.index >= total && streamRoomFor(2)) {
        txAdd("]}");
        g_stream.tailWritten = true;
    }
}

/** /api/graph/history: часовые агрегаты, до TH_GRAPH_PERSIST_HOURS (144) из Flash. */
//
// Формат прежний: [hourIdx, avg*100, min*100, max*100, relaySec, hasData].
// Порядок полей менять нельзя — его разбирает data/app.js. Час без единого
// достоверного замера отдаётся нулями с hasData = 0: маркер gagg::NO_DATA
// (-327.67) уехал бы далеко за пределы шкалы и растянул её на 327 градусов.
static void streamGraphHistoryStep() {
    const size_t item = 48;   // "[4294967295,-32768,-32768,-32768,4294967295,1]"
    while (g_stream.index < g_stream.total && streamBudgetLeft()) {
        if (!streamRoomFor(item)) return;
        GraphHour h;
        if (!graphHistory().persistedGet(g_stream.index, h)) {
            // Одно непрочитанное агрегат пропускаем, а не прерываем поток:
            // иначе массив остался бы без закрывающих "]}" и документ вышел
            // бы невалидным — то есть клиент потерял бы ВСЮ историю из-за
            // одного сбойного чтения. Пропуск отмечаем один раз на поток,
            // чтобы журнал не засорялся на каждом элементе.
            static bool reportedSkip = false;
            if (!reportedSkip) {
                LOG_W("HTTP", "graph history hour %u unreadable, skipped",
                      (unsigned)g_stream.index);
                reportedSkip = true;
            }
            g_stream.index++;
            continue;
        }
        const bool noData = (h.avgCenti == gagg::NO_DATA);
        txAdd(g_stream.first ? "[%u,%d,%d,%d,%u,%u]" : ",[%u,%d,%d,%d,%u,%u]",
              (unsigned)h.hourIdx,
              (int)(noData ? 0 : h.avgCenti),
              (int)(noData ? 0 : h.minCenti),
              (int)(noData ? 0 : h.maxCenti),
              (unsigned)h.relaySec,
              noData ? 0u : 1u);
        g_stream.first = false;
        g_stream.index++;
    }
    // [BUG-048] Как и в streamGraphStep(): терминатор документа дописывается
    // один раз за поток, а не на каждом проходе после exhausting источника.
    if (!g_stream.tailWritten && g_stream.index >= g_stream.total && streamRoomFor(2)) {
        txAdd("]}");
        g_stream.tailWritten = true;
    }
}


// /api/export.
//
// Документ разбит на шаги, потому что раньше он писался одним заходом из
// пятнадцати отдельных вызовов writeChunked() по 60-600 байт. На медленном
// клиенте это до 15 * 5 с = 75 с блокировки петли, то есть ЛЮБАЯ выгрузка
// отчёта по медленной сети гасила отопление.
//
// Формат блоков, порядок ключей и названия полей сохранены один в один:
// ими пользуются уже сохранённые выгрузки и внешние скрипты разбора.
enum ExportStep : uint8_t {
    EXP_HEADER = 0,     // firmware, device, uptimeSeconds
    EXP_SETTINGS,       // settings + limits
    EXP_SENSORS,        // оба канала
    EXP_HEATING,        // циклы нагрева
    EXP_COOLING,        // циклы остывания
    EXP_WEIGHTS,        // веса оценки
    EXP_ESTIMATES,      // оценки + system
    EXP_FLASH,          // system.flash и закрытие system
    EXP_DIVERGED,       // sensorsDiverged, otaLocked, mode, relay, хвост
};

static void txAddFlash(const StatusSnapshot& s) {
    const auto& wear = s.nvsWear;
    txAdd(",\"flash\":{\"writeError\":%u,\"writeErrors\":%u,\"deferred\":%u,"
          "\"duplicates\":%u,\"retryMs\":%u,\"wearError\":%s,\"wearIncomplete\":%s,\"wear\":",
          (unsigned)s.nvsWriteError, (unsigned)s.nvsWriteErrors, (unsigned)s.nvsDeferred,
          (unsigned)s.nvsDuplicates, (unsigned)s.nvsRetryMs,
          wear.error ? "true" : "false", wear.incomplete ? "true" : "false");
    if (!wear.available) {
        txAdd("null}");
        return;
    }
    uint64_t sum = 0;
    uint32_t max = 0;
    for (const uint32_t count : wear.sectors) {
        sum += count;
        if (count > max) max = count;
    }
    txAdd("{\"total\":%llu,\"max\":%u,\"statsErases\":%u,\"sectors\":[",
          (unsigned long long)sum, (unsigned)max, (unsigned)wear.statsErases);
    for (uint8_t i = 0; i < TH_NVS_SLOT_COUNT; ++i) {
        txAdd("%s%u", i ? "," : "", (unsigned)wear.sectors[i]);
    }
    txAdd("]}}");
}

static void streamExportStep() {
    const StatusSnapshot& s = g_stream.snap;
    const Settings&       st = g_stream.set;
    const CycleHistory&   h = cycleHistory();
    char rom0[20], rom1[20];

    switch (g_stream.step) {
        case EXP_HEADER:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("{\"firmware\":\"%s\",\"device\":\"%s\",\"uptimeSeconds\":%u,",
                  TH_FIRMWARE_VERSION, TH_DEVICE_MODEL, (unsigned)s.uptimeSeconds);
            break;

        case EXP_SETTINGS:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("\"settings\":{\"setpoint\":%.2f,\"hysteresis\":%.2f,\"k\":%.2f,"
                  "\"autoMode\":%s,",
                  (double)st.setpoint, (double)st.hysteresis, (double)st.k,
                  st.autoMode ? "true" : "false");
            txAdd("\"limits\":{\"setpoint\":[%.2f,%.2f],\"hysteresis\":[%.2f,%.2f],"
                  "\"k\":[%.2f,%.2f]}},",
                  (double)TH_SETPOINT_MIN, (double)TH_SETPOINT_MAX,
                  (double)TH_HYSTERESIS_MIN, (double)TH_HYSTERESIS_MAX,
                  (double)TH_K_MIN, (double)TH_K_MAX);
            break;

        case EXP_SENSORS:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            fmtRom(rom0, sizeof(rom0), s.rom0);
            fmtRom(rom1, sizeof(rom1), s.rom1);
            txAdd("\"sensors\":[{\"index\":0,\"rom\":\"%s\",\"online\":%s,\"valid\":%s,"
                  "\"raw\":%.2f,\"failures\":%u},"
                  "{\"index\":1,\"rom\":\"%s\",\"online\":%s,\"valid\":%s,\"raw\":%.2f,"
                  "\"failures\":%u}],",
                  s.sensor0HasAddr ? rom0 : "", s.sensor0Online ? "true" : "false",
                  s.sensor0Valid ? "true" : "false", (double)s.sensor0Temperature,
                  (unsigned)s.sensor0Failures,
                  s.sensor1HasAddr ? rom1 : "", s.sensor1Online ? "true" : "false",
                  s.sensor1Valid ? "true" : "false", (double)s.sensor1Temperature,
                  (unsigned)s.sensor1Failures);
            break;

        // Массивы циклов разбиты по элементам: пять записей нагрева и пять
        // остывания, каждая — отдельный шаг. На обычном клиенте это один
        // проход петли, на медленном — по одному элементу за проход.
        //
        // [AUD-03 14.10] Все три кластера начинаются с резерва места
        // (инвариант выше): до правки они писали без проверки, и при узком
        // окне отправки накопитель переполнялся → streamStop("response
        // buffer overflow"). Резерв на проход: заголовок плюс одна порция
        // (≤ ~25 байт) либо весь EXP_WEIGHTS (≤ ~120 байт) — укладываются
        // в STREAM_ITEM_MAX с запасом.
        case EXP_HEATING:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            if (g_stream.index == 0) txAdd("\"cycles\":{\"heating\":[");
            if (g_stream.index < h.heatingCount()) {
                txAdd("%s%u", g_stream.index ? "," : "",
                      (unsigned)h.heating()[g_stream.index]);
                g_stream.index++;
                return;
            }
            txAdd("],\"cooling\":[");
            break;

        case EXP_COOLING:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            if (g_stream.index < h.coolingCount()) {
                txAdd("%s%u", g_stream.index ? "," : "",
                      (unsigned)h.cooling()[g_stream.index]);
                g_stream.index++;
                return;
            }
            txAdd("],\"weights\":[");
            break;

        case EXP_WEIGHTS:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE; i++) {
                txAdd("%s%u", i ? "," : "", (unsigned)TH_BACKUP_WEIGHTS[i]);
            }
            txAdd("],\"estimatedHeating\":%u,\"estimatedCooling\":%u},",
                  (unsigned)s.estimatedHeatingSeconds,
                  (unsigned)s.estimatedCoolingSeconds);
            break;

        case EXP_ESTIMATES:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("\"system\":{\"nvsWrites\":%u,\"nvsErases\":%u,\"nvsRotations\":%u,"
                  "\"nvsEraseMsLast\":%u,\"nvsEraseMsMax\":%u,"
                  "\"settingsSaves\":%u,\"cycleSaves\":%u,\"graphSaves\":%u,"
                  "\"outOfRangeErrors\":%u,\"lossEvents\":%u,\"readGlitches\":%u,\"freeHeap\":%u,"
                  "\"nvsHealthy\":%s,\"nvsDropped\":%u,",
                  (unsigned)s.nvsWrites, (unsigned)s.nvsErases, (unsigned)s.nvsRotations,
                  (unsigned)s.nvsEraseMsLast, (unsigned)s.nvsEraseMsMax,
                  (unsigned)s.settingsSaveCount, (unsigned)s.cycleSaveCount,
                  (unsigned)graphHistory().persistCount(), (unsigned)s.outOfRangeErrors,
                  (unsigned)s.lossEvents, (unsigned)s.readGlitches, (unsigned)s.freeHeap,
                  s.nvsHealthy ? "true" : "false", (unsigned)s.nvsDropped);
            txAdd("\"uptimeSeconds\":%u", (unsigned)s.uptimeSeconds);
            break;

        case EXP_FLASH:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAddFlash(s);
            txAdd("},");
            break;

        // [5.3] Расхождение датчиков ([A-H1]) и признак OTA-блокировки
        // ([A-H2]): обе вещи объясняют, почему реле выключено, а выгрузка —
        // ровно то, что смотрят при разборе. Запятая в конце обязательна.
        case EXP_DIVERGED:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("\"sensorsDiverged\":{\"seconds\":%u,\"outlierChannel\":%d},"
                  "\"otaLocked\":%s,",
                  (unsigned)s.divergenceSeconds, (int)((int8_t)s.outlierChannel),
                  safety::otaLocked() ? "true" : "false");
            txAdd("\"mode\":\"%s\",\"relay\":%s}\n",
                  s.modeName, s.relay ? "true" : "false");
            break;

        default:
            break;
    }
    g_stream.step++;
    g_stream.index = 0;
}

// Файл LittleFS. Позиция переживает между проходами, файл остаётся открытым.
static void streamFileStep() {
    // Файл набирается в накопитель только настолько, насколько сокет
    // готов принять прямо сейчас. Иначе при медленном клиенте накопитель
    // переполнился бы данными, которые некуда отдать, и пришлось бы либо
    // обрывать поток, либо растить буфер.
    const size_t free = streamChunkRoom();
    if (free == 0) return;   // клиент не забирает — ждём следующего прохода

    while (streamBudgetLeft() && g_txLen < free) {
        size_t want = free - g_txLen;
        if ((uint32_t)want > g_stream.remain) want = g_stream.remain;
        if (want == 0) break;
        const int n = g_stream.file.readBytes(g_txBuf + g_txLen, want);
        if (n <= 0) {
            // Файл кончился раньше объявленного размера. Дописывать хвост
            // дальше бессмысленно, а «молча» оборвать ответ нельзя: браузер
            // увидит битый CSS или JS без единого признака ошибки.
            streamStop(F("short read from LittleFS"));
            return;
        }
        g_txLen   += (size_t)n;
        g_stream.remain -= (uint32_t)n;
    }
}

/** Исчерпан ли источник данных потока (не накопитель — он может быть полон). */
static bool sourceExhausted() {
    switch (g_stream.kind) {
        // [BUG-048] График сверяется с ЗАФИКСИРОВАННЫМ числом элементов, как и
        // отдаёт их. Живое count() здесь означало бы, что точка, доехавшая
        // посреди отдачи, снова продлит поток — уже после терминатора.
        case STREAM_GRAPH:         return g_stream.index >= g_stream.total;
        case STREAM_GRAPH_HISTORY: return g_stream.index >= g_stream.total;
        case STREAM_EXPORT:        return g_stream.step > (uint8_t)EXP_DIVERGED;
        case STREAM_STATUS:        return g_stream.step > (uint8_t)ST_END;
        case STREAM_SCAN:          return g_stream.step > (uint8_t)SH_END;
        case STREAM_HISTORY:       return g_stream.step > (uint8_t)HS_TAIL_B;
        case STREAM_FILE:          return g_stream.remain == 0;
        default:                   return true;
    }
}

/**
 * Продолжить активный поток. Вызывается из web::loop() после handleClient().
 *
 * Проход: шаг источника → отправка того, что сокет готов принять → решение о
 * закрытии. Сокет нигде не ждёт, поэтому проход не может занять больше
 * обычного времени работы петли плюс одна запись.
 */
// ---------------------------------------------------------------------------
//  Поток на ESP32: тот же пошаговый механизм, но под управлением порта
// ---------------------------------------------------------------------------
//
// Шаги потока выше не меняются ни на байт: они уже умеют накапливать данные
// в g_txBuf, не блокируясь, и честно сообщать о переполнении и остановке.
// Различается только ТО, КТО ДЕРГАЕТ ШАГ и КУДА УХОДИТ БАЙТ:
//
//   ESP8266  петля вызывает streamService() -> шаг -> txFlushSome() -> сокет
//   ESP32    сетевой стек вызывает провайдер -> шаг -> копирование в буфер
//           стека -> сокет
//
// Поэтому провайдер ниже это тот же конечный автомат, перевёрнутый источником:
// сначала отдаём накопленное, и только когда оно кончилось — делаем шаг. Так
// документ собирается теми же строками кода, что и на ESP8266, а не второй
// копией, которая через месяц разойдётся с первой.
//
// Никакой блокировки здесь по-прежнему нет: провайдер возвращает столько,
// сколько уже есть, и 0 означает «документ окончен» — порт закроет поток сам.
// ---------------------------------------------------------------------------
// Провайдер ответа на HEAD: возвращает 0 сразу — это «документ окончен»,
// порт закрывает chunked-ответ пустым телом. Ни тела, ни шагов автомата.
static size_t streamHeadOnlyProvider(uint8_t* data, size_t len) {
    (void)data;
    (void)len;
    return 0;
}

// [BUG-067] Провайдер исполняется в задаче AsyncTCP, а сторож — в петле.
// Флаг не даёт сторожу снять поток, пока провайдер внутри: иначе сброс
// накопителя из петли мог бы разойтись с копированием в провайдере.
// На ESP8266 провайдер не вызывается (поток ведёт петля) — флаг всегда false.
static volatile bool s_providerBusy = false;

struct ProviderBusyGuard {
    ProviderBusyGuard()  { s_providerBusy = true; }
    ~ProviderBusyGuard() { s_providerBusy = false; }
};

static size_t streamContentProvider(uint8_t* data, size_t len) {
    const ProviderBusyGuard busyGuard;
    if (g_stream.kind == STREAM_NONE) return 0;

    if (g_stream.ovf || g_stream.stalled) {
        // Причину уже залогировал тот, кто её установил: здесь только
        // закрываем поток, иначе сетевой стек будет звать провайдер вечно.
        streamFinishState();
        return 0;
    }

    if (g_txLen == 0) {
        switch (g_stream.kind) {
            case STREAM_GRAPH:         streamGraphStep();        break;
            case STREAM_GRAPH_HISTORY: streamGraphHistoryStep(); break;
            case STREAM_EXPORT:        streamExportStep();       break;
            case STREAM_STATUS:        streamStatusStep();       break;
            case STREAM_SCAN:          streamScanStep();         break;
            case STREAM_HISTORY:       streamHistoryStep();      break;
            case STREAM_FILE:          streamFileStep();         break;
            default: return 0;
        }
        if (g_stream.ovf || g_stream.stalled) {
            streamFinishState();
            return 0;
        }
    }

    const size_t n = (g_txLen < len) ? g_txLen : len;
    if (n == 0) {
        // Источник исчерпан и накопитель пуст: документ окончен. Замыкающий
        // кадр и закрытие соединения делает порт по факту возврата нуля.
        //
        // [AUD-07 14.10] n==0 — это ЕДИНСТВЕННЫЙ сигнал завершения у
        // провайдера, поэтому пустой шаг посреди документа обрывает его на
        // середине: терминатор уходит на неполном JSON, и клиент не отличит
        // это от валидного ответа. Так ловился ST_DIAG_TX при выключенной
        // диагностике (член enum остался, а case — нет). Если в этот момент
        // источник НЕ исчерпан — это дефект шага, и молчать о нём нельзя.
        if (!sourceExhausted()) {
            LOG_E("HTTP", "%s: step %u produced nothing but source not done - document truncated",
                  g_stream.path, (unsigned)g_stream.step);
        }
        streamFinishState();
        return 0;
    }
    memcpy(data, g_txBuf, n);
    memmove(g_txBuf, g_txBuf + n, g_txLen - n);
    g_txLen -= n;
    g_stream.sent += (uint32_t)n;
    // [BUG-067] Прогресс для сторожа в web::loop(). На ESP32 streamService()
    // выходит раньше собственных проверок простоя, и без этой отметки у
    // брошенного потока не было бы никакого срока снятия.
    g_stream.lastProgressMs = millis();
    return n;
}

static void streamService() {
    if (g_stream.kind == STREAM_NONE) return;
    // На ESP32 потоком управляет порт: он и открывает ответ, и дёргает
    // streamContentProvider() из своей задачи. Дёргать шаги отсюда значило бы
    // мешать двум исполнителям одного и того же автомата.
    if (port::chunkedStreamAvailable()) return;

    // [L-01] УСТУПКА СЛОТА ОЖИДАЮЩЕМУ КЛИЕНТУ.
    //
    // Выше этого места функция всё равно вышла бы на ESP32, поэтому проверка
    // стоит ЗДЕСЬ, а не в web::loop(): там её пришлось бы окружать платформенным
    // условием, а здесь платформу определяет уже сделанный выход.
    //
    // Почему это вообще возможно. Устройство принимает одно соединение за раз,
    // и пока идёт поток, handleClient() не вызывается — значит запрос,
    // пришедший следом, стоит в очереди lwIP. API-ответы приходят раз в 5–30 с
    // сами собой, а соединение статики (файлы UI, /api/export) — из действий
    // пользователя, и если его оборвать, раздел интерфейса не загрузится
    // совсем. Поэтому приоритет у статики: опрос занимает единственный слот
    // обслуживания только первые TH_HTTP_STREAM_YIELD_MS.
    //
    // Порог в 1500 мс подобран по наблюдению: быстрый клиент забирал
    // 512-байтную порцию за ~100 мс, за 1.5 с поток успевал отдать ~8 КБ —
    // ровно типичный ответ /api/status целиком. Промежуточные потоки
    // (STREAM_EXPORT, STREAM_SCAN) НЕ уступают: их тоже не повторит сам клиент.
    // STREAM_HISTORY уступает наравне с графиками: вкладка «История»
    // переспросит данные, а ждущий её же модуль интерфейса — нет.
    if ((uint32_t)(millis() - g_stream.bornMs) >= TH_HTTP_STREAM_YIELD_MS &&
        (g_stream.kind == STREAM_STATUS ||
         g_stream.kind == STREAM_GRAPH ||
         g_stream.kind == STREAM_GRAPH_HISTORY ||
         g_stream.kind == STREAM_HISTORY) &&
        g_server.pendingClient()) {
        streamStop(F("yielding to a waiting client"));
        return;
    }

    // ГРАНИЦА ПРОХОДА. Бюджет отсчитывается от начала КАЖДОГО прохода, а не
    // от начала потока: иначе через 50 мс отдача встала бы навсегда (см.
    // комментарий в streamBegin()). Именно здесь, а не в пошаговых
    // функциях, потому что счётчик один на все виды потока.
    g_stream.startMs = millis();
    g_stream.sent    = 0;

    // ВРЕМЕННО (розыск Exception 29): водяной знак кучи на время потока.
    port::crashDiagHeapWatchdog(g_stream.startMs);

    switch (g_stream.kind) {
        case STREAM_GRAPH:         streamGraphStep();        break;
        case STREAM_GRAPH_HISTORY: streamGraphHistoryStep(); break;
        case STREAM_EXPORT:        streamExportStep();       break;
        case STREAM_STATUS:        streamStatusStep();       break;
        case STREAM_SCAN:          streamScanStep();         break;
        case STREAM_HISTORY:       streamHistoryStep();      break;
        case STREAM_FILE:          streamFileStep();         break;
        default:                   streamAbort();            return;
    }

    if (g_stream.stalled) {
        // Сюда попадает не «клиент медленный», а «сокет отчитался о свободном
        // месте, а запись всё-таки не прошла». Это настоящая ошибка записи,
        // а не признак слабого канала: медленный клиент сюда не приходит
        // вовсе, он просто замедляет поток (см. streamChunkRoom).
        LOG_W("HTTP", "write failed despite free socket space (%s), response aborted",
             g_stream.path);
        streamAbort();
        return;
    }
    if (g_stream.ovf) {
        streamStop(F("response buffer overflow"));
        return;
    }

    // [AUD-03] Клиент отвалился — обрываем немедленно, не дожидаясь
    // предохранителя молчания.
    //
    // Это дыра, которую внесла неблокирующая запись: streamChunkRoom()
    // возвращает 0 у разорванного сокета, поэтому writeChunked() больше не
    // вызывается и его «запись не удалась» не наступает. Без этой проверки
    // закрытая вкладка держала бы поток (а с ним и обслуживание HTTP) все
    // TH_HTTP_STREAM_STALL_MS.
    //
    // [BUG-040] Раньше этот путь был единственным МОЛЧАЛИВЫМ обрывом потока.
    // Остальные четыре логируются (streamStop, «write failed despite free
    // socket space», «cannot send response headers»), а этот — нет, и в логе
    // оставалась одна строка «HTTP /api/graph от <ip>», то есть факт ПРИХОДА
    // запроса. Оборванный ответ и полный выглядели в логе одинаково, а для
    // клиента это разные вещи: тело chunked обрывается, getJSON бросает
    // исключение, и график пропадает. Именно из-за этой немоты симптом
    // пришлось ловить по косвенным признакам. Теперь обрыв виден всегда.
    if (!g_server.rawClient().connected()) {
        LOG_W("HTTP",
              "client gone mid-stream (%s), delivered %u of %u items - response truncated",
              g_stream.path, (unsigned)g_stream.index, (unsigned)g_stream.total);
        streamAbort();
        return;
    }

    // Источник исчерпан? Дальше остаётся только дослать накопитель и закрыть
    // поток. Пока накопитель не пуст, закрытие откладывается на следующие
    // проходы — медленный клиент не должен получать обрезанный документ.
    if (!g_stream.closing && sourceExhausted()) g_stream.closing = true;

    const size_t wrote = txFlushSome();

    if (g_stream.closing) {
        if (g_txLen == 0) streamFinish();   // накопитель пуст — можно закрывать
        return;
    }

    // [AUD-03] Единственный предохранитель: клиент подключён, но не отдал ни
    // байта дольше TH_HTTP_STREAM_STALL_MS. Это проверка end-to-end прогресса,
    // а не пустого окна отправки, — та граница, которую 6d94f6c провёл
    // правильно, отменив порог TH_HTTP_STALL_MS.
    //
    // Прежний вариант (три прохода без байта прогресса) здесь не годился бы:
    // при неблокирующей записи нормальный медленный клиент тоже может
    // промолчать несколько проходов подряд, и его обрыв был бы ложным —
    // ровно тот дефект, который чинил 6d94f6c.
    if (wrote > 0) {
        g_stream.lastProgressMs = millis();
    } else if ((uint32_t)(millis() - g_stream.lastProgressMs) > TH_HTTP_STREAM_STALL_MS) {
        streamStop(F("client is not reading, response aborted"));
    }
}



// Вспомогательное: ЧЧ:ММ:СС из секунд.
// Буфер должен вмещать 6-значные часы (при аномально большом uptime),
// поэтому минимальная длина — 20 байт.
static void fmtDuration(char* out, size_t outLen, uint32_t sec) {
    if (!out || outLen < 20) return;
    const uint32_t h = sec / 3600UL;
    const uint32_t m = (sec % 3600UL) / 60UL;
    const uint32_t s = sec % 60UL;
    snprintf(out, outLen, "%02u:%02u:%02u", (unsigned)h, (unsigned)m, (unsigned)s);
}

static void fmtRom(char* out, size_t outLen, const uint8_t* rom) {
    if (!out || outLen == 0) return;
    // Формат DallasTemperature: "28-FF0000000001" = 15 символов + '\0'.
    char tmp[20];
    snprintf(tmp, sizeof(tmp), "%02X-%02X%02X%02X%02X%02X%02X",
             rom[0], rom[1], rom[2], rom[3], rom[4], rom[5], rom[6]);
    strncpy(out, tmp, outLen - 1);
    out[outLen - 1] = '\0';
}

// ===========================================================================
//  [P0-1] GET /api/status как пошаговый поток
// ===========================================================================
//
// Снимок состояния — самый большой JSON-ответ фиксированного размера (около
// 2.4 КБ в худшем случае), и именно он задал размер g_jsonBuf (3584 Б).
// Пока он собирался в общем буфере, эти 3.5 КБ DRAM были заняты ВСЕГДА — в том
// числе в момент, когда медленный клиент держит очередь TCP полной и закрытый
// WiFi-blob не может аллоцировать (см. mem:tasmota_differential_audit: у
// Tasmota эквивалентный резерв — чанк не больше 500 Б, и на том же железе с тем
// же телефоном она не падает).
//
// Теперь снимок отдаётся тем же пошаговым механизмом, что /api/export: снимок
// берётся В обработчике ОДИН раз (g_stream.snap переживает проходы петли), а
// шаги дописывают документ порциями <= STREAM_ITEM_MAX в накопитель g_txBuf,
// который выносится в сокет тем же неблокирующим txFlushSome(). Петля остаётся
// живой между проходами: реле и аварийная защита работают, как и при отдаче
// app.js медленному клиенту.
//
// оборвётся с записью в журнал, а не молча. Перечень шагов — у enum StatusStep
// выше по файлу.
static void streamStatusStep() {
    const StatusSnapshot& s = g_stream.snap;
    char t0[20], t1[20];
    char cs[20], lh[20], lc[20], dur[20], pd[20], pe[20], pr[20], eh[20], ec[20];

    switch (g_stream.step) {
        case ST_HEAD:
            // место: 8 + строка режима (txEsc сам обеспечит) + 2 числа ~ 64
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("{\"mode\":");
            if (!txEsc(s.modeName)) return;
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"modeCode\":%u,\"lastReason\":%u",
                  (unsigned)s.mode, (unsigned)s.lastReason);
            break;

        case ST_TEMPS_A:
            // ~150 байт худшего случая
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"temperature\":");       txAddF(s.temperature, 2);
            txAdd(s.temperatureValid ? ",\"temperatureValid\":true"
                                     : ",\"temperatureValid\":false");
            txAdd(",\"filteredTemperature\":"); txAddF(s.filteredTemperature, 2);
            break;

        case ST_TEMPS_B:
            // ~160 байт
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"setpoint\":");   txAddF(s.setpoint, 2);
            txAdd(",\"hysteresis\":"); txAddF(s.hysteresis, 2);
            txAdd(",\"k\":");          txAddF(s.k, 2);
            break;

        case ST_RELAY:
            // ~135 байт
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(s.relay ? ",\"relay\":true" : ",\"relay\":false");
            // [BUG-016] и [AUD-02]: смысл полей — см. прежний /api/status.
            txAdd(s.forcedOff  ? ",\"relayForcedOff\":true" : ",\"relayForcedOff\":false");
            txAdd(s.latchNoData ? ",\"relayLatchedNoData\":true" : ",\"relayLatchedNoData\":false");
            txAdd(safety::otaLocked() ? ",\"otaLocked\":true" : ",\"otaLocked\":false");
            txAdd(s.autoMode ? ",\"autoMode\":true" : ",\"autoMode\":false");
            txAdd(s.sensor0Valid ? ",\"sensor0\":true" : ",\"sensor0\":false");
            txAdd(s.sensor1Valid ? ",\"sensor1\":true" : ",\"sensor1\":false");
            break;

        case ST_CYCLE_NUM:
            // ~180 байт
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"currentCycleSeconds\":%u,\"lastHeatingSeconds\":%u,\"lastCoolingSeconds\":%u",
                  (unsigned)s.currentCycleSeconds, (unsigned)s.lastHeatingSeconds,
                  (unsigned)s.lastCoolingSeconds);
            txAdd(",\"recoverySamples\":%u", (unsigned)s.recoverySamples);
            txAdd(s.recovering ? ",\"recovering\":true" : ",\"recovering\":false");
            txAdd(",\"divergenceSeconds\":%u,\"outlierChannel\":%d",
                  (unsigned)s.divergenceSeconds, (int)((int8_t)s.outlierChannel));
            break;

        case ST_CYCLE_STR:
            // ~220 байт: четыре строки длительностей и счётчики
            fmtDuration(cs,  sizeof(cs),  s.currentCycleSeconds);
            fmtDuration(lh,  sizeof(lh),  s.lastHeatingSeconds);
            fmtDuration(lc,  sizeof(lc),  s.lastCoolingSeconds);
            fmtDuration(dur, sizeof(dur), s.interruptedCycleSeconds);
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"currentCycle\":");     txAddEsc(cs);
            txAdd(",\"lastHeating\":");      txAddEsc(lh);
            txAdd(",\"lastCooling\":");      txAddEsc(lc);
            txAdd(",\"interruptedCycleSeconds\":%u,\"interruptedCycle\":",
                  (unsigned)s.interruptedCycleSeconds);
            txAddEsc(dur);
            txAdd(",\"lostCycleSeconds\":%u", (unsigned)s.lostCycleSeconds);
            break;

        case ST_STUCK:
            // ~130 байт
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"stuckTrips\":%u,\"stuckFalseAlarms\":%u",
                  (unsigned)s.stuckTrips, (unsigned)s.stuckFalseAlarms);
            txAdd(s.stuckVerifying ? ",\"stuckVerifying\":true" : ",\"stuckVerifying\":false");
            txAdd(",\"noReadingTicks\":%u,\"powerOnResets\":%u",
                  (unsigned)s.noReadingTicks, (unsigned)s.powerOnResets);
            break;

        case ST_SENS_A:
            // ~185 байт
            fmtRom(t0, sizeof(t0), s.rom0);
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"sensors\":{\"rom0\":");
            txAddEsc(s.sensor0HasAddr ? t0 : "");
            txAdd(s.sensor0Online ? ",\"online0\":true" : ",\"online0\":false");
            txAdd(s.sensor0Valid  ? ",\"valid0\":true"  : ",\"valid0\":false");
            txAdd(",\"raw0\":");      txAddF(s.sensor0Temperature, 2);
            txAdd(",\"filtered0\":"); txAddF(s.sensor0Filtered, 2);
            txAdd(",\"failures0\":%u", (unsigned)s.sensor0Failures);
            break;

        case ST_SENS_B:
            // ~170 байт
            fmtRom(t1, sizeof(t1), s.rom1);
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"rom1\":");
            txAddEsc(s.sensor1HasAddr ? t1 : "");
            txAdd(s.sensor1Online ? ",\"online1\":true" : ",\"online1\":false");
            txAdd(s.sensor1Valid  ? ",\"valid1\":true"  : ",\"valid1\":false");
            txAdd(",\"raw1\":");      txAddF(s.sensor1Temperature, 2);
            txAdd(",\"filtered1\":"); txAddF(s.sensor1Filtered, 2);
            txAdd(",\"failures1\":%u", (unsigned)s.sensor1Failures);
            break;

        case ST_SENS_C:
            // ~195 байт: реестр [PLAN_SENSOR_HOTSWAP] и закрывающая скобка
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"slot0\":%d,\"slot1\":%d,\"absentScans0\":%u,\"absentScans1\":%u",
                  (int)s.sensor0Slot, (int)s.sensor1Slot,
                  (unsigned)s.sensor0AbsentScans, (unsigned)s.sensor1AbsentScans);
            txAdd(",\"knownSlots\":%d,\"sensorRebinds\":%u,\"onlineCount\":%u",
                  (int)s.knownSlots, (unsigned)s.sensorRebinds, (unsigned)s.onlineCount);
            txAdd(",\"recoverySamples\":%u", (unsigned)s.recoverySamples);
            txAdd(s.recovering ? ",\"recovering\":true" : ",\"recovering\":false");
            txAdd(s.skipFilters ? ",\"skipFilters\":true" : ",\"skipFilters\":false");
            txAdd(",\"outOfRangeErrors\":%u,\"lossEvents\":%u,\"oor0\":%u,\"loss0\":%u,\"oor1\":%u,\"loss1\":%u}",
                  (unsigned)s.outOfRangeErrors, (unsigned)s.lossEvents,
                  (unsigned)s.sensor0OutOfRangeErrors, (unsigned)s.sensor0LossEvents,
                  (unsigned)s.sensor1OutOfRangeErrors, (unsigned)s.sensor1LossEvents);
            break;

        case ST_BACKUP_A:
            // ~150 байт
            fmtDuration(pd, sizeof(pd), s.phaseDurationSeconds);
            fmtDuration(pe, sizeof(pe), s.phaseElapsedSeconds);
            fmtDuration(pr, sizeof(pr), s.phaseRemainingSeconds);
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"backup\":{");
            txAdd(s.backupAvailable ? "\"available\":true" : "\"available\":false");
            txAdd(",\"phase\":"); txAddEsc(s.backupHeatingPhase ? "HEATING" : "COOLING");
            txAdd(",\"phaseDuration\":");  txAddEsc(pd);
            txAdd(",\"phaseElapsed\":");   txAddEsc(pe);
            txAdd(",\"phaseRemaining\":"); txAddEsc(pr);
            txAdd(s.backupSuspended ? ",\"suspended\":true" : ",\"suspended\":false");
            break;

        case ST_BACKUP_B:
            // ~300 байт худшего случая — самая большая порция документа.
            // schedule* — то, чем реально идёт автомат (оценка с потолком
            // [BUG-008]); при срабатывании потолка они отличаются от estimated*.
            fmtDuration(eh, sizeof(eh), s.estimatedHeatingSeconds);
            fmtDuration(ec, sizeof(ec), s.estimatedCoolingSeconds);
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(s.backupColdStart ? ",\"coldStart\":true" : ",\"coldStart\":false");
            txAdd(",\"estimatedHeating\":");  txAddEsc(eh);
            txAdd(",\"estimatedCooling\":");  txAddEsc(ec);
            txAdd(",\"estimatedHeatingSeconds\":%u,\"estimatedCoolingSeconds\":%u",
                  (unsigned)s.estimatedHeatingSeconds, (unsigned)s.estimatedCoolingSeconds);
            txAdd(",\"scheduleHeatingSeconds\":%u,\"scheduleCoolingSeconds\":%u",
                  (unsigned)s.scheduleHeatingSeconds, (unsigned)s.scheduleCoolingSeconds);
            txAdd(s.lastTempValid ? ",\"lastTempValid\":true" : ",\"lastTempValid\":false");
            txAdd(",\"lastTemperature\":"); txAddF(s.lastTemperature, 2);
            txAdd(",\"lastTempAgeSeconds\":%u}", (unsigned)s.lastTempAgeSeconds);
            break;

        case ST_SYS_A:
            // четыре экранированные строки, каждая с собственной гарантией места
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"system\":{\"firmware\":");
            if (!txEsc(TH_FIRMWARE_VERSION)) return;
            txAdd(",\"buildTime\":");
            if (!txEsc(TH_BUILD_TIME)) return;
            txAdd(",\"device\":");
            if (!txEsc(TH_DEVICE_MODEL)) return;
            txAdd(",\"mdns\":");
            if (!txEsc(g_host)) return;
            break;

        case ST_SYS_B:
            // ~250 байт; худший случай с 10-значными %u, двумя nvsEraseMs*
            // и chipTemp — ~330 байт, см. STREAM_ITEM_MAX в config.h.
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"uptimeSeconds\":%u,\"freeHeap\":%u",
                  (unsigned)s.uptimeSeconds, (unsigned)s.freeHeap);
            // [CHIPTEMP] Температура кристалла — только на ESP32/C3 (на
            // ESP8266 сенсора нет, snapshot отдал chipTempValid=false, и
            // поле не пишется вовсе: интерфейс не должен показывать мнимое
            // значение). Рядом с freeHeap: оба — «здоровье устройства».
            if (s.chipTempValid) {
                txAdd(",\"chipTemp\":");
                txAddF(s.chipTempC, 2);
            }
            txAdd(",\"wsClients\":%u,\"wsSlots\":%u",
                  (unsigned)g_ws.clientCount(), (unsigned)port::WsServer::MAX_CLIENTS);
            txAdd(",\"relayChanges\":%u", (unsigned)s.relayChanges);
            txAdd(s.nvsHealthy ? ",\"nvsHealthy\":true" : ",\"nvsHealthy\":false");
            txAdd(",\"nvsDropped\":%u,\"nvsWrites\":%u,\"nvsErases\":%u,\"nvsRotations\":%u",
                  (unsigned)s.nvsDropped, (unsigned)s.nvsWrites,
                  (unsigned)s.nvsErases, (unsigned)s.nvsRotations);
            // [AUD-016] Номер раскладки хранилища: по нему видно, что журнал
            // на устройстве соответствует текущей прошивке. Раньше константа
            // TH_FLASH_LAYOUT_ID не использовалась нигде, хотя config.h
            // требовал показывать её и в журнале, и в API.
            txAdd(",\"nvsLayout\":%u", (unsigned)TH_FLASH_LAYOUT_ID);
            txAdd(",\"nvsEraseMsLast\":%u,\"nvsEraseMsMax\":%u",
                  (unsigned)s.nvsEraseMsLast, (unsigned)s.nvsEraseMsMax);
            break;

        case ST_SYS_C:
            // ~75 байт; хвост ST_SYS_B вынесен отдельным шагом, чтобы
            // chipTemp не загнал худший случай за STREAM_ITEM_MAX (384).
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(s.settingsDirty ? ",\"settingsDirty\":true" : ",\"settingsDirty\":false");
            txAdd(",\"settingsSaves\":%u,\"cycleSaves\":%u",
                  (unsigned)s.settingsSaveCount, (unsigned)s.cycleSaveCount);
            break;

        case ST_SYS_FLASH:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAddFlash(s);
            break;

        case ST_DIAG:
            // ~135 байт; блок закроет ST_SYS_END
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"diagnostics\":{\"outOfRangeErrors\":%u,\"lossEvents\":%u,\"readGlitches\":%u,\"powerOnResets\":%u,"
                  "\"stuckTrips\":%u,\"stuckFalseAlarms\":%u",
                  (unsigned)s.outOfRangeErrors, (unsigned)s.lossEvents, (unsigned)s.readGlitches,
                  (unsigned)s.powerOnResets,
                  (unsigned)s.stuckTrips, (unsigned)s.stuckFalseAlarms);
            break;

#if TH_HTTP_STREAM_DIAG
        case ST_DIAG_TX:
            // ВРЕМЕННАЯ ДИАГНОСТИКА: снимается вместе с TH_HTTP_STREAM_DIAG=0
            // (config.h). ~250 байт.
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            {
                const port::StreamDiag& d = port::streamDiag();
                txAdd(",\"tx\":{\"writes\":%u,\"bytes\":%u,\"shortWrites\":%u,"
                      "\"blockedWrites\":%u,\"errMemSuspect\":%u,\"zeroWrites\":%u,"
                      "\"minFreeHeap\":%u,\"minMaxBlock\":%u,\"lastWritable\":%u,"
                      "\"delayUs\":%u,\"setDelayUs\":%u}",
                      (unsigned)d.writes, (unsigned)d.bytes, (unsigned)d.shortWrites,
                      (unsigned)d.blockedWrites, (unsigned)d.errMemSuspect,
                      (unsigned)d.zeroWrites, (unsigned)d.minFreeHeap,
                      (unsigned)d.minMaxBlock, (unsigned)d.lastWritable,
                      (unsigned)port::effectiveStreamWriteDelayUs(),
                      (unsigned)port::getStreamWriteDelayUs());
            }
            break;
#endif

        case ST_SYS_END:
            // закрывает diagnostics и system — 2 байта
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("}}");
            break;

        case ST_WIFI_A:
            // ~90 байт
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"wifi\":{");
            txAdd(api().networkConnected() ? "\"connected\":true" : "\"connected\":false");
            txAdd(",\"rssi\":%d", (int)api().networkRssi());
            txAdd(",\"ip\":");
            if (!txEsc(api().networkIp())) return;
            txAdd(",\"mac\":");
            if (!txEsc(api().networkMac())) return;
            break;

        case ST_WIFI_B:
            // две строки пользователя — каждая с собственной гарантией места
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"ssid\":");
            if (!txEsc(g_ssid)) return;
            txAdd(",\"mdns\":");
            if (!txEsc(g_host)) return;
            break;

        case ST_WIFI_C:
            // ~280 байт худшего случая (apSsid до 36 байтов)
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(g_apActive ? ",\"apActive\":true" : ",\"apActive\":false");
            txAdd(",\"apSsid\":");
            if (!txEsc(g_apSsid)) return;
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"apIp\":\"192.168.4.1\"");
            txAdd(",\"wlStatus\":");
            if (!txEsc(wlStatusName(g_lastStatus))) return;
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"fails\":%u}", (unsigned)g_staFailCount);
            break;

        case ST_CLK_A:
            // ~120 байт
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"clock\":{");
            txAdd(s.clockValid ? "\"valid\":true" : "\"valid\":false");
            txAdd(",\"source\":");
            if (!txEsc(s.clockSource)) return;
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"epochUtc\":%u,\"utcOffsetMin\":%d",
                  (unsigned)s.clockEpochUtc, (int)s.clockUtcOffsetMin);
            {
                // Дата-время текстом: см. прежний /api/status; при неизвестном
                // времени здесь пусто, а не 1970 год.
                char stamp[20];
                if (s.clockValid) {
                    ds3231::formatLocal((int64_t)s.clockEpochUtc, s.clockUtcOffsetMin,
                                        stamp, sizeof(stamp));
                } else {
                    stamp[0] = '\0';
                }
                txAdd(",\"local\":");
                if (!txEsc(stamp)) return;
            }
            break;

        case ST_CLK_B:
            // ~175 байт
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(s.clockRtcPresent ? ",\"rtcPresent\":true" : ",\"rtcPresent\":false");
            txAdd(s.clockRtcBadData ? ",\"rtcBadData\":true" : ",\"rtcBadData\":false");
            txAdd(s.clockRtcOscStopped ? ",\"rtcOscStopped\":true" : ",\"rtcOscStopped\":false");
            txAdd(s.clockDriftValid ? ",\"driftValid\":true" : ",\"driftValid\":false");
            txAdd(",\"rtcDriftSeconds\":%d,\"rtcReads\":%u,\"rtcErrors\":%u,\"rtcWrites\":%u",
                  (int)s.clockRtcDriftSeconds, (unsigned)s.clockRtcReads,
                  (unsigned)s.clockRtcErrors, (unsigned)s.clockRtcWrites);
            break;

        case ST_CLK_C:
            // ~215 байт и закрывающая скобка
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"sntpAttempts\":%u,\"sntpSets\":%u,\"lastNtpSyncUtc\":%u,"
                  "\"lastRtcCheckUtc\":%u,\"lastRtcWriteUtc\":%u,\"lastCorrectionSeconds\":%d",
                  (unsigned)s.clockSntpAttempts, (unsigned)s.clockSntpSets,
                  (unsigned)s.clockLastNtpSync, (unsigned)s.clockLastRtcCheck,
                  (unsigned)s.clockLastRtcWrite, (int)s.clockLastCorrection);
            txAdd(s.graphTimeKnown ? ",\"graphTimeKnown\":true" : ",\"graphTimeKnown\":false");
            txAdd(",\"graphBaseEpochHour\":%u}", (unsigned)s.graphBaseEpochHour);
            break;

        case ST_SCHED:
            // ~170 байт
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"schedule\":{\"enabled\":");
            txAdd(s.scheduleEnabled ? "true" : "false");
            txAdd(",\"count\":%u,\"state\":", (unsigned)s.scheduleCount);
            if (!txEsc(scheduleStateName((ScheduleState)s.scheduleState))) return;
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"activeSetpoint\":"); txAddF(s.activeSetpoint, 2);
            txAdd(",\"manualSetpoint\":"); txAddF(s.setpoint, 2);
            txAdd(",\"nextChange\":%u", (unsigned)s.scheduleNextChange);
            txAdd(s.scheduleDirty ? ",\"dirty\":true}" : ",\"dirty\":false}");
            break;

#if TH_BLE_USE
        case ST_SOURCE: {
            // ~150 байт: строки источника и MAC.
            char mac[18] = {0};
            uint8_t pm[6];
            ble::service().preferredMacCopy(pm);
            if (s.sourcePreferredBle) ble::formatMac(mac, sizeof(mac), pm);
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"source\":{\"active\":");
            if (!txEsc(src::kindName((src::Kind)s.sourceActive))) return;
            txAdd(",\"reason\":");
            if (!txEsc(src::reasonName((src::Reason)s.sourceReason))) return;
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd(",\"preferred\":");
            if (!txEsc(s.sourcePreferredBle ? "ble" : "ds18b20")) return;
            txAdd(",\"mac\":");
            if (!txEsc(mac)) return;
            txAdd(s.sourcePreferredLive ? ",\"preferredLive\":true" : ",\"preferredLive\":false");
            txAdd(",\"devices\":%u}", (unsigned)ble::service().deviceCount());
            break;
        }
#endif

        case ST_END:
            // закрывает корень; ровно один раз — [BUG-048]
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("}");
            g_stream.tailWritten = true;
            break;
        default:
            break;
    }
    g_stream.step++;
    g_stream.index = 0;
}

// ===========================================================================
//  Wi-Fi: неблокирующий автомат
// ===========================================================================
// Светодиод статуса. Приоритет состояний сверху вниз:
//   регулирования нет      -> горит постоянно
//   поднята точка доступа  -> вспышка раз в 2 с (0.5 Гц)
//   есть подключение к сети-> вспышка раз в 5 с
//   ничего из перечисленного -> не горит
//
// «Регулирования нет» — это блокировка безопасности (watchdog, OTA) ИЛИ
// режим SAFE, где регулятор не получает температур и реле держится
// выключенным. Второе важно отдельно: safety::locked() про SAFE ничего не
// знает, поэтому при отвалившихся DS18B20 прибор выглядел бы исправным —
// спокойно мигал раз в 5 секунд, хотя отопление не идёт. Для отопления
// это самая частая поломка, и заметить её по светодиоду важнее, чем
// отличить одну блокировку от другой.
static void ledTick(uint32_t nowMs) {
#if TH_STATUS_LED_USE
    uint8_t mode = TH_LED_MODE_OFF;
    if (safety::locked() || thermostat().mode() == THERMOSTAT_MODE_SAFE) {
        mode = TH_LED_MODE_LOCKED;
    } else if (g_apActive) {
        mode = TH_LED_MODE_AP;
    } else if (g_wifiState == WST_CONNECTED) {
        mode = TH_LED_MODE_STA;
    }

    // Смена режима гасит светодиод и обнуляет отсчёт: иначе вспышка
    // «переезжает» из одного состояния в другое и выглядит случайной.
    if (mode != g_ledMode) {
        g_ledMode = mode;
        g_ledOn   = (mode == TH_LED_MODE_LOCKED);
        g_ledMs   = nowMs;
        // Логика говорит «горит/не горит», уровень выбирает port::boardSetLed
        // по TH_STATUS_LED_ACTIVE_LOW. Раньше здесь стояло
        // digitalWrite(pin, g_ledOn ? LOW : HIGH), то есть активный уровень
        // был зашит и под плату с активным высоким светодиодом не подошёл бы.
        port::boardSetLed(g_ledOn);
    }

    if (mode == TH_LED_MODE_OFF || mode == TH_LED_MODE_LOCKED) return;

    const uint32_t period = (mode == TH_LED_MODE_AP) ? TH_LED_AP_PERIOD_MS
                                                     : TH_LED_STA_PERIOD_MS;
    const uint32_t since  = (uint32_t)(nowMs - g_ledMs);

    if (g_ledOn) {
        // Длительность вспышки: горим TH_LED_FLASH_MS, потом гасим.
        if (since >= TH_LED_FLASH_MS) {
            g_ledOn = false;
            g_ledMs = nowMs;
            port::boardSetLed(false);
        }
    } else {
        // Пауза до следующей вспышки.
        if (since >= period) {
            g_ledOn = true;
            g_ledMs = nowMs;
            port::boardSetLed(true);
        }
    }
#else
    (void)nowMs;
#endif
}

static void onWifiDisconnected();
// Определение — рядом с ensureServers(), где сервер поднимается заново.
// Пересоздание серверов — тоже ниже по файлу, вместе с проверкой адреса.
static void restartServers();
// Снятие прослушивания и подъём серверов по отдельности: между ними меняется
// сеть, и порядок здесь обязателен (см. stopServers()).
static void stopServers();
static void startServers(bool scheduleVerify);
// Точка доступа определяется ниже, а нужна здесь: при смене канала роутера
// удерживаемую пользователем точку приходится пересоздать.
static void startApFallback(const __FlashStringHelper* reason);

static void onWifiConnected() {
    g_wifiState = WST_CONNECTED;
    g_staLastConnectedMs = millis();
    g_wifiCurrentBackoffMs = TH_WIFI_RETRY_MS;
    WiFi.localIP().toString().c_str();
    strncpy(g_ip, WiFi.localIP().toString().c_str(), sizeof(g_ip) - 1);

    api().setNetworkInfo(true, WiFi.RSSI(), g_ip, WiFi.macAddress().c_str());

    // mDNS [SPEC §20]
    //
    // [BUG-024] Раньше здесь стоял просто MDNS.begin(g_host) на каждом
    // подключении, а объявленная g_mdnsStarted не читалась НИГДЕ и
    // компилятор справедливо ругался на неё (-Wunused-variable).
    //
    // Проблема была не в лишней переменной, а в отсутствии остановки:
    // после обрыва и повторного подключения MDNS.begin() вызывался снова
    // поверх уже запущенного сервера mDNS. В зависимости от версии ядра это
    // либо молча не перерегистрировало имя (тогда thermostat.local переставал
    // резолвиться до перезагрузки), либо оставляло дублирующую запись.
    //
    // Теперь состояние отслеживается явно: перед повторным запуском
    // сервер mDNS останавливается, затем регистрируется заново.
    //
    // [P1-audit] Флаг TH_MDNS_USE (config.h) выключает mDNS целиком:
    // постоянные ~0.8 КБ ОЗУ против .local, который используется только
    // при наборе имени руками. Измерение — в комментарии к флагу.
#if TH_MDNS_USE
    if (g_mdnsStarted) {
        MDNS.end();
        g_mdnsStarted = false;
    }
    if (MDNS.begin(g_host)) {
        MDNS.addService("http", "tcp", TH_MDNS_DEFAULT_PORT);
        g_mdnsStarted = true;
        LOG_I("MDNS", "http://%s.local", g_host);
    } else {
        LOG_W("MDNS", "begin failed");
    }
#else
    LOG_I("MDNS", "disabled by TH_MDNS_USE=0");
#endif
    LOG_I("WIFI", "connected, IP: %s", g_ip);

    // [v2] Сеть поднялась — часам пора запрашивать SNTP. Ставится именно
    // здесь, а не по таймеру в clock: подъём сети это единственный момент,
    // когда запрос заведомо имеет смысл, а ждать остаток шестичасового
    // срока после перезагрузки означало бы остаться без времени там, где
    // RTC может и отсутствовать.
    clock().onNetworkUp();

    // Теперь известен РЕАЛЬНЫЙ канал роутера.
    g_staChannel = (uint8_t)WiFi.channel();

    // Точка доступа гасится через TH_WIFI_AP_OFF_AFTER_MS, поэтому
    // пересоздавать её ради смены канала незачем — впустую рвём серверы.
    // Достаточно запомнить канал, чтобы при подъёме точка сразу создалась
    // на нужном.
    //
    // Исключение — случай, когда точку удерживает пользователь («Изменить
    // сеть»): тогда она живёт долго, и в AP_STA ESP8266 обязан держать оба
    // интерфейса на одном канале, иначе чип прыгает между ними и рвёт STA.
    if (g_apActive && g_apForced && g_apChannel != g_staChannel) {
        LOG_I("WIFI", "AP channel %u -> %u (match router)",
              (unsigned)g_apChannel, (unsigned)g_staChannel);
        g_apChannel = g_staChannel;
        g_apActive  = false;   // разрешаем startApFallback() создать AP заново
        startApFallback(F("channel synced with router"));
    } else {
        g_apChannel = g_staChannel;
    }
}

static void onWifiDisconnected() {
    g_wifiState = WST_IDLE;
    g_staLastDisconnectMs = millis();
    // [BUG-024] Останавливаем mDNS при обрыве, чтобы состояние флага
    // g_mdnsStarted соответствовало реальности и следующий onWifiConnected()
    // корректно перерегистрировал имя (thermostat.local) заново.
#if TH_MDNS_USE
    if (g_mdnsStarted) {
        MDNS.end();
        g_mdnsStarted = false;
    }
#endif
    api().setNetworkInfo(false, 0, "", "");
    // [v2] Сети нет — синхронизироваться не с чем. Время продолжает идти
    // (RTC на батарейке либо уже выставленное системное), но новых запросов
    // не будет, пока сеть не вернётся.
    clock().onNetworkDown();
    LOG_W("WIFI", "disconnected, thermostat keeps working");
}

// ---------------------------------------------------------------------------
//  Самотест TCP-сервера
//
//  Проверка сделана ПОСЕДСТВИЕМ: устройство соединяется со своим же портом.
//  Такой приём не везде возможен, и там, где невозможен, он даёт ЛОЖНЫЙ
//  ОТКАЗ — то есть платформа объявляет исправный сервер неисправным.
//  На ESP8266 так и есть: соединение с собственным адресом не устанавливается
//  ни при 100 мс, ни при 2000 мс (стенд 04.10.2026, 192.0.2.109, HTTP с ПК
//  при этом отвечал). Поэтому спрашиваем у порта, можно ли себя проверять, и
//  если нельзя — не проверяем вовсе, а говорим об этом один раз и прямо.
//  Иначе каждая загрузка ESP8266 начиналась с WARN о неисправности сервера,
//  которого нет.
// ---------------------------------------------------------------------------
static WiFiClient g_selfClient;
static bool      g_selfTestDone  = false;
static bool      g_selfTestAsked = false;
static bool      g_selfTestSkipped = false;
static uint32_t  g_selfTestStartMs = 0;

static void startSelfTest() {
    g_selfTestDone  = false;
    g_selfTestStartMs = millis();
    // [A-L16] Таймаут задаётся явно. Раньше здесь стоял комментарий
    // «connect() без таймаута возвращает сразу, результат проверяем в tick»,
    // но это неверно для ядра 3.1.2: WiFiClient::connect() вызывает
    // esp_delay(_timeout_ms, ...) и БЛОКИРУЕТСЯ до таймаута, а значение по
    // умолчанию — 5000 мс (WiFiClient.cpp, конструктор). То есть самотест
    // мог намертво встать на 5 секунд: это и TH_LOOP_GAP_REPORT_MS (3 с),
    // и вчетверо больше бюджета на проход петли.
    g_selfClient.setTimeout(100);
    g_selfClient.connect(WiFi.localIP(), 80);
}

static void selfTestTick(uint32_t nowMs) {
    // Самотест осмыслен только там, где соединение с самим собой вообще
    // возможно. Иначе он всегда «провалится» (см. комментарий выше) и только
    // вводит в заблуждение.
    if (!port::serverSelfCheckPossible()) {
        if (!g_selfTestSkipped) {
            g_selfTestSkipped = true;
            LOG_I("WIFI", "self-test skipped: this platform cannot connect to itself");
        }
        g_selfTestAsked = false;
        g_selfTestDone  = true;
        return;
    }

    const bool staUp = (WiFi.getMode() == WIFI_STA || WiFi.getMode() == WIFI_AP_STA)
                       && WiFi.status() == WL_CONNECTED;

    if (staUp && !g_selfTestAsked) {
        g_selfTestAsked = true;
        startSelfTest();
        return;
    }
    if (!staUp) {
        g_selfTestAsked = false;
        if (!g_selfTestDone) g_selfTestDone = true;   // не запускаем вовсе
        return;
    }
    if (g_selfTestDone) return;

    if (g_selfClient.connected()) {
        LOG_I("WIFI", "self-test: TCP to self OK (mode=0x%02X)",
              (unsigned)WiFi.getMode());
        g_selfClient.stop();
        g_selfTestDone = true;
        return;
    }
    if ((uint32_t)(nowMs - g_selfTestStartMs) > 4000) {
        LOG_W("WIFI", "self-test: TCP to self FAILED (mode=0x%02X, ip=%s)",
              (unsigned)WiFi.getMode(), WiFi.localIP().toString().c_str());
        g_selfClient.stop();
        g_selfTestDone = true;
    }
}

// ---------------------------------------------------------------------------
//  Резервная точка доступа
//
//  Поднимается ВСЕГДА, пока устройство не подключено к сети.
//  Это и есть смысл аварийного входа: если SSID не задан или роутер
//  недоступен, устройство обязано оставаться настраиваемым.
//  Работает ОДНОВРЕМЕННО с STA: если роутер вернётся, термостат
//  подключится к нему, а AP останется доступен как аварийный вход.
// ---------------------------------------------------------------------------
// Определение — рядом с ensureServers(), где сервер поднимается заново.
// ---------------------------------------------------------------------------
/** Вычислить SSID и пароль точки доступа. Никаких побочных эффектов.
 *
 *  ВЫДЕЛЕНО ИЗ startApFallback() ОТДЕЛЬНО ПО ОДНОЙ ПРИЧИНЕ: обработчик
 *  POST /api/ap/enable обязан показать клиенту SSID и пароль, иначе к точке
 *  доступа не подключиться. Но поднимать точку доступа из сетевого обработчика
 *  на ESP32 нельзя (чужой поток), а вместе с подъёмом уходит и пересоздание
 *  серверов. Значит вычисление обязано быть отдельным шагом: чистым и
 *  безопасным из обработчика, тогда как подъём - только из loop().
 */
static void computeApCredentials() {
    // SSID строим из трёх последних октетов MAC-адреса без разделителей:
    // "02:00:00:01:02:03" -> "Thermostat-010203".
    // Двоеточия в SSID допустимы, но мешают вводить имя вручную с телефона.
    // [AUD-030] MAC читается в байтовый массив, а не в String: transient-аллокация
    // на ESP8266 фрагментирует кучу. Hex собирается в стек — функция и так
    // вызывается только при пересоздании точки доступа.
    uint8_t macBytes[6] = {0};
    WiFi.macAddress(macBytes);

    // Последние три октета (6 hex-цифр) без разделителей: "02:00:00:01:02:03"
    // -> "010203". Регистр совпадает с WiFi.macAddress() (верхний).
    static const char kHex[] = "0123456789ABCDEF";
    char digits[8] = {0};
    size_t o = 0;
    for (int oct = 3; oct < 6 && o + 1 < sizeof(digits); oct++) {
        digits[o++] = kHex[(macBytes[oct] >> 4) & 0x0F];
        if (o + 1 < sizeof(digits)) digits[o++] = kHex[macBytes[oct] & 0x0F];
    }
    digits[o] = '\0';
    snprintf(g_apSsid, sizeof(g_apSsid), "%s%s", TH_WIFI_AP_SSID_PREFIX,
             o ? digits : "SETUP");

    // [BUG-004] Пароль точки доступа — производная от ESP8266
    // chip ID.
    //
    // Раньше здесь стояла константа TH_WIFI_AP_PASSWORD = "thermostat"
    // из репозитория. В сочетании с тем, что SSID выводился
    // из MAC-адреса, который публикуется в открытом GET
    // /api/status, получалось так: точку доступа мог подключить
    // кубо в радиусе, зная данные из общедоступного
    // репозитория, и сразу получал неаутентифицированный
    // доступ к управлению отоплением.
    //
    // Теперь пароль уникален для каждой микросхемы,
    // не извлекается из прошивки и печатается в Serial.
    auth::apPassword(g_apPassword, sizeof(g_apPassword));
}

static void startApFallback(const __FlashStringHelper* reason) {
    if (g_apActive) return;

    // СНАЧАЛА снимаем прослушивание, и только потом пересоздаём сеть — см.
    // подробный разбор в stopServers(): обратный порядок навсегда оставляет
    // порт 80 занятым, и поднять сервер после этого уже нечем.
    stopServers();

    computeApCredentials();

    // [AUD-012, ревью] Точка доступа с ПУСТЫМ паролем — это открытая сеть.
    // Так может выйти, только если секрет не готов (auth::apPassword() вернул
    // пусто): в этом случае точку не поднимаем вовсе. Обход через Wi-Fi
    // тогда невозможен, но и чужие к нам не попадут.
    if (!g_apPassword[0]) {
        LOG_E("WIFI", "AP fallback: no password (secret not ready) - not starting");
        return;
    }

    // ВАЖЕН ПОРЯДОК: softAPConfig() ДО softAP(). При обратном порядке
    // точка доступа поднимается со старым IP, а адрес меняется уже после,
    // из-за чего часть соединений (в т.ч. TCP) может не доходить.
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAPConfig(IPAddress(TH_WIFI_AP_IP), IPAddress(TH_WIFI_AP_IP),
                      IPAddress(TH_WIFI_AP_MASK));
    const bool ok = WiFi.softAP(g_apSsid, g_apPassword, g_apChannel);
    if (!ok) {
        LOG_E("WIFI", "AP fallback: softAP failed");
        WiFi.mode(WIFI_STA);        // возвращаемся в исходный режим
        return;
    }

    g_apActive = true;
    g_apOnSinceMs = millis();
    g_apStartedMs = g_apOnSinceMs;
    LOG_W("WIFI", "AP fallback ON: ssid=\"%s\" ip=192.168.4.1 (%s)",
          g_apSsid, reason ? reason : F(""));
    // [BUG-004] Пароль печатается в Serial: он уникален для
    // микросхемы, иначе пользователь не смог
    // подключиться к своему AP.
    LOG_W("WIFI", "AP password: %s", g_apPassword);
    LOG_W("AUTH", "API token REQUIRED for write ops (PUT/POST)");

    // Серверы поднимаются ПОСЛЕ подъёма точки доступа, но прослушивание снято
    // ДО: у ESP8266 listening-сокет, созданный до полной инициализации AP, не
    // привязывается к сетевому интерфейсу точки (устройство пингуется, но ни
    // один TCP-порт не отвечает), а на ESP32 обратный порядок навсегда
    // оставляет порт занятым — обе причины описаны в stopServers().
    startServers(true);

    // mDNS в AP-режиме не рассчитываем: он работает в пределах одного
    // L2-сегмента, а AP — отдельный. В UI показываем IP явно.
}

// ---------------------------------------------------------------------------
//  Пересоздание серверов при смене режима Wi-Fi
// ---------------------------------------------------------------------------
//
// Серверы приходится пересоздавать: смена режима рвёт сетевой стек, и
// поднятые ранее сокеты перестают принимать соединения.
//
// ГЛАВНОЕ ПРАВИЛО — СНИМАТЬ ПРОСЛУШИВАНИЕ ДО СМЕНЫ СЕТИ. Обратный порядок
// навсегда оставляет порт занятым: см. подробный разбор в stopServers().
//
// ВТОРОЕ ПРАВИЛО — НЕ ПОДНИМАТЬ СЕРВЕР, ПОКА У ИНТЕРФЕЙСА НЕТ АДРЕСА.
// Точка доступа адрес имеет сразу после softAP(), а у STA он появляется
// после DHCP, и в одном проходе петли это уже, в другом ещё нет. Поэтому
// подъём отложенный: пока адреса нет, взводится флаг, и web::loop()
// повторяет попытку на каждом проходе.
// ---------------------------------------------------------------------------
static bool g_serverRestartPending = false;

/** Остановить серверы ДО смены сети и поднять после. Определены ниже. */
static void stopServers();
static void startServers(bool scheduleVerify);

/** Отложенная проверка того, что сервер слушает порт. Определена ниже. */
static void scheduleServerVerify();
/** Повтор проверки и перезапуск при отказе. Определена ниже. */
static void serviceServerVerify();

/** Пересоздать серверы, дождавшись адреса у интерфейса. Определена ниже. */
static void restartServers();

/** @param scheduleVerify взвести ли проверку прослушивания после подъёма.
 *
 *  Отдельный параметр, а не «взводить всегда», потому что проверку зовёт в
 *  том числе её собственный повтор при отказе. Если бы он перевзводил и её,
 *  счётчик попыток обнулялся бы ровно тем действием, которое его исчерпало, и
 *  перезапуск не заканчивался бы никогда (см. serviceServerVerify). */
static void restartServersNow(bool scheduleVerify) {
    stopServers();
    startServers(scheduleVerify);
}

/** Остановить прослушивание, НЕ трогая сеть.
 *
 *  Вызывается ДО смены режима Wi-Fi, и порядок здесь — не вкус, а условие
 *  работоспособности. Если сносить интерфейс, пока pcb ещё слушает порт, то
 *  закрытие pcb происходит на разобранном интерфейсе: tcp_close()/tcp_abort()
 *  не освобождают порт, а AsyncServer::end() обнуляет _pcb в любом случае —
 *  то есть порт 80 остаётся занятым НАВСЕГДА, и pcb больше никому не известен.
 *  На стенде это выглядело как «устройство подключилось к сети, а страница не
 *  открывается», и не лечилось ничем: повторный begin() давал
 *  «bind error: -8» (в lwIP это ERR_USE, «порт занят») сколько угодно раз,
 *  потому что освобождать порт было уже некому.
 *
 *  Именно поэтому проверка результата (serviceServerVerify) НЕ смогла помочь:
 *  она честно обнаружила отказ и пять раз повторила begin(), но повтор без
 *  stop() по существу бесполезен — удерживающий pcb уже потерян. */
static void stopServers() {
    if (!port::serverRestartOnModeChange()) {
        // Платформа, где сокет переживает смену режима: останавливать его
        // нельзя (см. port::serverRestartOnModeChange — на ESP32 попытка
        // остановки навечно оставляет порт занятым).
        g_serverMode = (uint8_t)WiFi.getMode();
        return;
    }
    g_server.stop();
    g_ws.stop();
    g_serverMode = (uint8_t)WiFi.getMode();
}

static void startServers(bool scheduleVerify) {
    if (!port::serverRestartOnModeChange()) {
        // Сервер продолжает слушать с прежнего begin(): менять надо только
        // отметку о режиме, иначе ensureServers() решит, что режим не тот.
        g_serverMode = (uint8_t)WiFi.getMode();
        return;
    }
    g_server.begin(TH_MDNS_DEFAULT_PORT);
    g_server.prepareRequestHeaders();
    g_ws.begin(port::WsServer::WS_PORT);
    g_serverMode = (uint8_t)WiFi.getMode();
    if (scheduleVerify) scheduleServerVerify();
}

/** Есть ли у текущего интерфейса адрес, на который можно слушать порт. */
static bool serverBindReady() {
    // Тип берётся из самого getMode(): имя типа режима у ESP8266 и ESP32
    // различается (WiFiMode_t против wifi_mode_t), а перечисление значений
    // общее.
    const auto mode = WiFi.getMode();
    if (mode == WIFI_AP || mode == WIFI_AP_STA) {
        return WiFi.softAPIP() != IPAddress(0, 0, 0, 0);
    }
    if (mode == WIFI_STA) {
        // connected означает «есть assoc», а не «есть адрес»: адрес появляется
        // после DHCP, и в одном проходе петли это уже, в другом ещё нет.
        return WiFi.localIP() != IPAddress(0, 0, 0, 0);
    }
    return true;
}

static void restartServers() {
    if (!serverBindReady()) {
        g_serverRestartPending = true;
        return;
    }
    g_serverRestartPending = false;
    // Проверку взводим именно здесь, а не внутри restartServersNow(): это
    // подъём по смене сети, и проверка нужна, чтобы убедиться, что новый
    // сокет действительно слушает.
    restartServersNow(false);
    scheduleServerVerify();
}

// ---------------------------------------------------------------------------
//  Проверка того, что сервер ДЕЙСТВИТЕЛЬНО слушает порт
// ---------------------------------------------------------------------------
//
// begin() возвращает void. Узнать про ошибку bind по нему нельзя, а отказ
// выглядит как «устройство подключилось, а страница не открывается». Поэтому
// результат проверяется ПОСЛЕДСТВИЕМ: устройство делает TCP-соединение с
// собственным портом.
//
// ГРАНИЦА ПРИМЕНИМОСТИ, и она не техническая, а принципиальная: там, где
// платформа не умеет соединяться сама с собой, проверка даёт ЛОЖНЫЙ ОТКАЗ.
// На ESP8266 — не умеет (измерено 04.10.2026: ни 100 мс, ни 2000 мс, при
// живом сервере), поэтому там проверка не выполняется вовсе, а источник
// истины — журнал входящих запросов (logRequest). Раньше платформа считалась
// пригодной «при подключённой STA-сети», и это было неверно.
//
// ПОЧЕМУ ЛОЖНЫЙ ОТКАЗ ОПАСНЕЕ ОТСУТСТВИЯ ПРОВЕРКИ. Реакция на него —
// перезапуск серверов, а перезапуск на ESP8266 сносит работающие сокеты.
// При ложном отказе, длящемся вечно, это превращается в ежесекундный
// пересоздание обоих listening-сокетов: рвётся всё, что держит соединение
// (WebSocket, стриминг /api/graph, загрузка прошивки), а снаружи это видно
// только как «панель не обновляется» и «свои 5 попыток». Именно так ESP8266
// и вел себя 04.10.2026: wsClients всегда 0, а в журнале каждые 2 секунды
// «Server is not listening, restart attempt 1/5».
//
// Повтор ограничен пятью попытками. Бесконечный повтор здесь хуже отказа:
// устройство с включённым Wi-Fi, но без веба, выглядит как «подвисло», и
// следующий перезапуск уже не сможет ничего исправить. Именно поэтому
// перезапуск по итогам проверки НЕ перезапускает саму проверку заново: иначе
// счётчик попыток обнулялся бы ровно тем действием, которое его и вызвало, и
// «пять попыток» не означали бы ничего (см. scheduleServerVerify).
// ---------------------------------------------------------------------------
static uint8_t  g_serverVerifyAttempts = 0;
static bool     g_serverVerifyPending  = false;
static uint32_t g_serverVerifyMs       = 0;
static WiFiClient g_verifyClient;

#ifndef TH_SERVER_VERIFY_ATTEMPTS
#define TH_SERVER_VERIFY_ATTEMPTS 5
#endif
#ifndef TH_SERVER_VERIFY_INTERVAL_MS
#define TH_SERVER_VERIFY_INTERVAL_MS 1000UL
#endif

static void scheduleServerVerify() {
    g_serverVerifyPending  = true;
    g_serverVerifyAttempts = 0;
    g_serverVerifyMs       = millis();
}

static void serviceServerVerify() {
    if (!g_serverVerifyPending) return;
    if ((uint32_t)(millis() - g_serverVerifyMs) < TH_SERVER_VERIFY_INTERVAL_MS) {
        return;
    }
    // Перезапуск умеет помочь только там, где перезапуск вообще возможен.
    if (!port::serverRestartOnModeChange()) {
        g_serverVerifyPending = false;
        return;
    }
    // И только там, где проверка вообще способна дать верный ответ.
    if (!port::serverSelfCheckPossible()) {
        g_serverVerifyPending = false;
        LOG_D("HTTP",
              "server verify skipped: this platform cannot connect to itself;"
              " incoming requests in the log are the source of truth");
        return;
    }

    g_verifyClient.setTimeout(100);
    if (g_verifyClient.connect(WiFi.localIP(), TH_MDNS_DEFAULT_PORT)) {
        g_verifyClient.stop();
        g_serverVerifyPending = false;
        g_serverVerifyAttempts = 0;
        LOG_I("HTTP", "server is listening on %s:%u (verified)",
              WiFi.localIP().toString().c_str(),
              (unsigned)TH_MDNS_DEFAULT_PORT);
        return;
    }
    g_verifyClient.stop();

    if (++g_serverVerifyAttempts >= TH_SERVER_VERIFY_ATTEMPTS) {
        g_serverVerifyPending = false;
        LOG_E("HTTP",
              "server is NOT listening on %s:%u after %u attempts - "
              "web interface is unavailable",
              WiFi.localIP().toString().c_str(),
              (unsigned)TH_MDNS_DEFAULT_PORT,
              (unsigned)TH_SERVER_VERIFY_ATTEMPTS);
        return;
    }
    LOG_W("HTTP", "server is not listening, restart attempt %u/%u",
          (unsigned)g_serverVerifyAttempts,
          (unsigned)TH_SERVER_VERIFY_ATTEMPTS);
    // Повтор идёт через stopServers() -> startServers(), а не через один
    // begin(). Порт мог быть занят предыдущим pcb: освободить его может только
    // close, а не повторный bind.
    //
    // scheduleServerVerify() здесь НЕ вызывается: перезапуск не должен
    // обнулять счётчик попыток, который сам же вызвал. Иначе «пять попыток»
    // не означали бы ничего, а ложный отказ превратился бы в бесконечный
    // пересоздание сокетов.
    restartServersNow(false);
    g_serverVerifyMs = millis();
}

/** Повторять отложенный перезапуск, пока у интерфейса не появится адрес. */
static void serviceServerRestart() {
    if (!g_serverRestartPending || !serverBindReady()) return;
    g_serverRestartPending = false;
    LOG_W("HTTP", "servers restarted: interface address is ready");
    restartServersNow(true);
}

// ---------------------------------------------------------------------------
//  Выключение точки доступа
//
//  Обратная операция к startApFallback(). Вызывается, когда термостат
//  устойчиво подключен к роутеру: держать точку доступа без надобности
//  незачем — она только маячит в списке сетей телефона.
//
// softAPdisconnect(false) гасит точку, НЕ трогая STA.
//
// Ложь в предыдущей версии этого комментария стоила нерабочего веба после
// подключения к сети: стоял вызов softAPdisconnect(true), а параметр у этой
// функции означает «погасить радио целиком», а не «отключить точку». Радио
// выключался и включался заново, STA терял адрес и заново проходил DHCP —
// то есть сервер начинал слушать порт, когда адреса ещё не было:
//     [AsyncTCP.cpp:1542] begin(): bind error: -8
// Дальше ping до устройства работал (адрес появился), а порт 80 не
// поднимался: bind был один раз, и повтора не было.
//
// Явный WiFi.mode(WIFI_STA) остаётся: без него WiFi.getMode() не отразит
// смену режима и ensureServers() её не заметит.
static void stopApFallback() {
    if (!g_apActive) return;
    g_apActive = false;
    g_apStoppedMs = millis();

    // Сначала снимаем прослушивание, потом сносим точку доступа — порядок
    // обязателен, см. подробный разбор в stopServers().
    stopServers();

    WiFi.softAPdisconnect(false);
    WiFi.mode(WIFI_STA);
    LOG_W("WIFI", "AP fallback OFF (connected to STA network)");

    startServers(true);
}

// ---------------------------------------------------------------------------
static constexpr uint32_t WIFI_TRIAL_TIMEOUT_MS = 45000UL;
static bool g_wifiTrial = false;
static uint32_t g_wifiTrialMs = 0;
static uint32_t g_wifiAttemptId = 0;
static const char* g_wifiFailure = "";

static void restartWifi() {
    g_wifiState = WST_IDLE;
    g_wifiCurrentBackoffMs = TH_WIFI_RETRY_MS;
    g_wifiAttemptMs = millis() - TH_WIFI_RETRY_MS;
    g_staFirstFailMs = 0;
    g_staFailCount = 0;
    g_lastStatus = WL_IDLE_STATUS;
    api().setNetworkInfo(false, 0, "", "");
    g_ip[0] = 0;
    WiFi.disconnect();
}

static void restoreWifi(const char* reason) {
    g_wifiTrial = false;
    g_wifiFailure = reason;
    settings().getNetwork(g_ssid, sizeof(g_ssid), g_pass, sizeof(g_pass), g_host, sizeof(g_host));
    g_staChannel = settings().networkChannel();
    restartWifi();
}

static void wifiTick(uint32_t nowMs) {
    if (g_apActive && WiFi.getMode() != WIFI_AP && WiFi.getMode() != WIFI_AP_STA) {
        g_apActive = false;
        LOG_W("WIFI", "AP mode lost - starting fallback again");
    }
    const wl_status_t st = WiFi.status();

    if (g_wifiTrial) {
        // disconnect() is asynchronous. Never commit on the old association.
        if ((uint32_t)(nowMs - g_wifiTrialMs) >= WIFI_TRIAL_TIMEOUT_MS) {
            restoreWifi("timeout");
            return;
        }
        if (st == WL_CONNECTED) {
            if (g_wifiState != WST_CONNECTING || WiFi.SSID() != g_ssid ||
                !uint32_t(WiFi.localIP())) return;
            if (!api().setWifi(g_ssid, g_pass, g_host, (uint8_t)WiFi.channel())) {
                restoreWifi("storage");
                return;
            }
            g_wifiTrial = false;
        }
    }

    if (st == WL_CONNECTED) {
        if (g_wifiState != WST_CONNECTED) {
            onWifiConnected();
            g_connectedSinceMs = nowMs;
        }
        // Успешное подключение сбрасывает счётчик неудач.
        g_staFirstFailMs = 0;
        g_staFailCount   = 0;
        g_lastStatus    = WL_CONNECTED;
        ledTick(nowMs);

        // [A-L8] Удержание точки доступа по кнопке «Изменить сеть» снимается
        // само. Раньше g_apForced не сбрасывался НИКОГДА: нажали кнопку один
        // раз — точка горела до перезагрузки питания, то есть была лишней
        // точкой доступа в радиусе дома зимой.
        //
        // Срок (TH_WIFI_AP_FORCED_MAX_MS) даёт пользователю добраться до
        // устройства через точку и сменить сеть, а помеха не остаётся
        // навсегда. Проверка стоит ДО гашения точки, иначе гореть она
        // перестала бы на следующем же проходе.
        if (g_apForced &&
            (uint32_t)(nowMs - g_apForcedSinceMs) >= TH_WIFI_AP_FORCED_MAX_MS) {
            g_apForced = false;
            LOG_W("WIFI", "AP: user-held access point released");
        }

        // Точку доступа гасим только если её не удерживает пользователь и
        // соединение успело устояться. Задержка обязательна: при слабом
        // сигнале роутера без неё устройство переключало бы режим туда-сюда,
        // а каждое переключение пересоздаёт HTTP- и WebSocket-серверы.
        if (!g_apForced && g_apActive &&
            (uint32_t)(nowMs - g_connectedSinceMs) >= TH_WIFI_AP_OFF_AFTER_MS) {
            stopApFallback();
        }
        return;
    }

    if (g_wifiState == WST_CONNECTED) onWifiDisconnected();

    // Точка доступа поднимается, пока устройство не подключено к сети и
    // пользователь явно не попросил её для настройки. Это и есть смысл
    // аварийного входа: если SSID не задан или роутер недоступен, устройство
    // обязано оставаться настраиваемым.
    //
    // Если AP еще не запущена (или запрошена пользователем), запускаем её немедленно.
    // Если AP уже активна, повторный запуск НЕ выполняется, чтобы не срывать
    // радиомодуль и не разрывать существующие соединения с клиентами AP.
    if (g_apForced || !g_apActive) {
        startApFallback(F("not connected to STA network"));
    }

    // Пустой SSID -> устройство намеренно работает без сети.
    if (g_ssid[0] == '\0') {
        g_wifiState = WST_IDLE;
        ledTick(nowMs);
        return;
    }

    if (g_wifiState == WST_CONNECTING) {
        if ((uint32_t)(nowMs - g_wifiConnectStartMs) > TH_WIFI_CONNECT_TIMEOUT) {
            // Сообщаем ПРИЧИНУ: без неё пользователь видит только молчание.
            g_lastStatus = WiFi.status();
            g_staFailCount++;
            LOG_W("WIFI", "connect timeout #%u to \"%s\": %s (code %d), next retry in %u s",
                  (unsigned)g_staFailCount, g_ssid,
                  wlStatusName(g_lastStatus), (int)g_lastStatus,
                  (unsigned)(g_wifiCurrentBackoffMs / 1000UL));
            WiFi.disconnect();
            g_wifiState = WST_IDLE;

            // Экспоненциальный откат (backoff): удваиваем интервал до TH_WIFI_RETRY_MAX_MS (300 с),
            // чтобы при длительном отсутствии роутера радиомодуль не зависал в бесконечных
            // сканированиях эфира и не глушил собственную точку доступа AP.
            if (g_wifiCurrentBackoffMs < TH_WIFI_RETRY_MAX_MS) {
                uint32_t nextMs = g_wifiCurrentBackoffMs * 2UL;
                if (nextMs > TH_WIFI_RETRY_MAX_MS || nextMs < g_wifiCurrentBackoffMs) {
                    nextMs = TH_WIFI_RETRY_MAX_MS;
                }
                g_wifiCurrentBackoffMs = nextMs;
            }
        }
        ledTick(nowMs);
        return;
    }

    if ((uint32_t)(nowMs - g_wifiAttemptMs) < g_wifiCurrentBackoffMs) { ledTick(nowMs); return; }

    g_wifiAttemptMs     = nowMs;
    g_wifiConnectStartMs = nowMs;   // ОБЯЗАТЕЛЬНО: отсчёт таймаута идёт отсюда
    g_wifiState         = WST_CONNECTING;
    if (g_staFirstFailMs == 0) g_staFirstFailMs = nowMs;
    LOG_I("WIFI", "connecting to \"%s\" (known channel %u, not forced)...",
          g_ssid, (unsigned)g_staChannel);

    // Канал намеренно НЕ передаётся. Обращение WiFi.begin(..., channel)
    // жёстко фиксирует канал: если роутер сменит канал (или сохранённое
    // значение окажется неверным), подключение падает с WL_CONNECT_FAILED
    // (code 7) навсегда — ровно это и произошло на стенде при смене
    // канала роутера 1 -> 8. Без канала чип сканирует эфир и находит сеть
    // на любом канале; AP_STA это не мешает, что подтверждено успешным
    // подключением и параллельной работой точки доступа.
    WiFi.begin(g_ssid, g_pass);   // НЕ БЛОКИРУЕТ

    ledTick(nowMs);
}

// ===========================================================================
//  WebSocket: live-обновление
// ===========================================================================
static uint32_t g_wsLastPushMs = 0;
// [8.3 п.5] Буфер вырос с 320 до 384 байт: в живой кадр добавлены lr (причина
// перехода) и sv (проверка охлаждением), и 320 байт оставляли ~20 байт запаса —
// на рост любого счётчика до 10 знаков этого хватило бы впритык. Окно
// отправки сокета на ESP8266 измерено как 778..1072 байт, поэтому 384 байта
// проходят с запасом. Переполнение по-прежнему обнаруживается (см. [A-L17]
// ниже) и приводит к пропуску кадра с записью в журнал, а не к порче JSON.
//
// [C-02] Буфер расширен с 384 до 448 байт: в живой кадр добавлены bc (холодный
// старт), bv (было ли измерение в этой сессии) и bl (возраст измерения в
// минутах), и ~20 байт запаса перестали хватать. Расширение безопасно по той же
// причине, по которой было безопасно предыдущее: измеренное окно отправки
// сокета — 778..1072 байта, то есть запас до него не уменьшился ни на байт.
// Само сужение запаса при добавлении полей — не гипотетический риск, а уже
// свершившийся факт, поэтому устраняется здесь, а не остаётся на следующую
// правку. Окончательно закрывает это место [L-01] аудита (проверка, что кадр
// не больше окна отправки).
//
// [v3] Расширен с 448 до 512: в кадр добавлены as/sc/nc (действующая уставка,
// состояние расписания и момент следующей смены). Расчёт по форматам даёт
// ~426 байт в обычном состоянии и до ~434, когда режим SENSOR BACKUP
// (самое длинное имя) — то есть против 448 запас был бы 14 байт, а любое
// следующее поле его бы съело. Расширение безопасно по той же причине, по
// которой были безопасны предыдущие: измеренное окно отправки сокета —
// 778..1072 байта.
//
// [D-09] Расширен с 512 до 1024. Замер на стенде 02.10.2026 дал 421 байт
// фактической длины кадра — запас 91 байт. Это узкое место того же класса,
// что и буфер снимка: переполнение кадра приводит к его ПРОПУСКУ (кадр
// не отправляется вовсе, пишется «WS: message overflow, frame skipped»),
// то есть живая карточка интерфейса замирает, пока не придёт снимок.
// Диагностические поля, добавленные вместе с часами и расписанием, стоили
// ровно столько, сколько съели этот запас. Дальше расширять придётся уже
// на 1536, поэтому запас удвоен.
// Безопасность расширения та же: кадр ограничен самой разумной длиной, а не
// размером буфера, и пока он меньше измеренного окна отправки сокета
// (778..1072 байта) — доставка не меняется. При 1024 байтах худший
// расчётный кадр (все счётчики по 10 знаков, длинные имена режимов)
// укладывается примерно в 620 байт, то есть в окно.
static char g_wsBuf[1088];
// [5.2] Счётчик отправленных кадров. Позволяет в DevTools отличить «устройство
// не прислало кадр» от «браузер потерял кадр в сети»: без номера кадра по
// времени последнего сообщения это неразличимо.
static uint32_t g_wsSeq = 0;
// [5.1] Кадр-указание «обнови снимок», который устройство шлёт сразу после
// рукопожатия. 24 байта помещаются в окно отправки любого размера.
//
// Без F() и без PROGMEM сознательно: broadcastText() читает строку через
// strlen(), а __FlashStringHelper* нельзя читать обычной инструкцией
// загрузки — это Exception 3 (LoadStoreError). Константа в .rodata
// доступна как обычные байты и стоит 24 байта ОЗУ.
static const char kWsRefreshHint[] = "{\"snap\":1,\"refetch\":1}";

// Возвращает false, если сообщение не поместилось в буфер: клиент получил бы
// молча обрезанный JSON (или вовсе ничего) и не смог бы разобрать кадр.
static bool buildWsMessage(char* buf, size_t cap) {
    StatusSnapshot s;
    api().snapshot(s);

    Json j;
    j.begin(buf, cap);
    j.add("{\"seq\":%u", (unsigned)(++g_wsSeq));   // [5.2] номер кадра
    j.add(",\"t\":");    j.addF(s.temperature, 2);
    j.add(",\"tv\":");   j.raw(s.temperatureValid ? "true" : "false");
    j.add(",\"tf\":");   j.addF(s.filteredTemperature, 2);
    j.add(",\"sp\":");   j.addF(s.setpoint, 2);
    j.add(",\"hy\":");   j.addF(s.hysteresis, 2);
    j.add(",\"k\":");    j.addF(s.k, 2);
    j.add(",\"r\":");    j.raw(s.relay ? "true" : "false");
    j.add(",\"m\":");    j.str(s.modeName);
    j.add(",\"cs\":%u",  (unsigned)s.currentCycleSeconds);
    j.add(",\"am\":");   j.raw(s.autoMode ? "true" : "false");
    j.add(",\"s0\":");   j.raw(s.sensor0Valid ? "true" : "false");
    j.add(",\"s1\":");   j.raw(s.sensor1Valid ? "true" : "false");
    j.add(",\"rs\":%u",  (unsigned)s.recoverySamples);
    j.add(",\"rc\":%u",  (unsigned)s.recovering ? 1u : 0u);
    j.add(",\"bt\":%u",  (unsigned)s.uptimeSeconds);
    // Фаза резервного режима [SPEC §5]
    // Прогноз в NORMAL и зафиксированное расписание в резерве.
    const bool inBackup = s.mode == THERMOSTAT_MODE_SENSOR_BACKUP;
    j.add(",\"bA\":%u,\"bH\":%u,\"bC\":%u", (unsigned)s.backupAvailable,
          (unsigned)(inBackup ? s.scheduleHeatingSeconds : s.estimatedHeatingSeconds),
          (unsigned)(inBackup ? s.scheduleCoolingSeconds : s.estimatedCoolingSeconds));
    j.add(",\"ph\":");   j.raw(s.backupHeatingPhase ? "\"H\"" : "\"C\"");
    j.add(",\"pd\":%u",  (unsigned)s.phaseDurationSeconds);
    j.add(",\"pe\":%u",  (unsigned)s.phaseElapsedSeconds);
    j.add(",\"pr\":%u",  (unsigned)s.phaseRemainingSeconds);
    // [BUG-044] Заморожена ли фаза ручным режимом. Один байт, а без него блок
    // резерва показывает неподвижный таймер без причины.
    j.add(",\"bs\":");  j.raw(s.backupSuspended ? "true" : "false");
    // [BUG-036] Длительности последнего нагрева и охлаждения. Раньше их в
    // живом сообщении не было, и карточка «Циклы» показывала значения из
    // кэшированного снимка /api/status. При живом WebSocket refreshAll()
    // не вызывается, то есть снимок не обновлялся: блок перерисовывался
    // каждую секунду ОДНИМ И ТЕМ ЖЕ устаревшим числом. Наблюдалось так:
    // «последний нагрев» показывал 0, а после перезагрузки страницы — 50.
    j.add(",\"lhv\":%u", (unsigned)s.lastHeatingSeconds);
    j.add(",\"lcv\":%u", (unsigned)s.lastCoolingSeconds);
    // [BUG-037] Температуры каждого датчика по отдельности. Раньше в живом
    // сообщении были только признаки достоверности s0/s1, а сами значения
    // брались из кэшированного снимка /api/status, который при живом
    // WebSocket не обновляется. Блоки «Датчик 1/2» поэтому показывали
    // значение на момент загрузки страницы: не обновлялись и, что хуже,
    // показывали неверное число (замерено: интерфейс 25.94/25.62 против
    // 25.75/25.56 на устройстве).
    j.add(",\"s0t\":");  j.addF(s.sensor0Temperature, 2);
    j.add(",\"s1t\":");  j.addF(s.sensor1Temperature, 2);
    // [A-L3] Различаем «канал в сети» (s0o/s1o) и «на этом тике есть
    // достоверное значение» (s0/s1). Раньше JS выводил online из valid, то
    // есть состояние «нет данных» было недостижимо, а счётчик отказов
    // застывал до 30-секундного снимка.
    j.add(",\"s0o\":");  j.raw(s.sensor0Online ? "true" : "false");
    j.add(",\"s1o\":");  j.raw(s.sensor1Online ? "true" : "false");
    j.add(",\"s0f\":%u", (unsigned)s.sensor0Failures);
    j.add(",\"s1f\":%u", (unsigned)s.sensor1Failures);
    // [AUD-017] Счётчики по каналу в ЖИВОМ кадре. Интерфейс ждёт их именно
    // живыми (mergeLive разбирает oor0/loss0/oor1/loss1), но
    // прошивка присылала их только в 30-секундном снимке: карточка датчика
    // обновлялась раз в полминуты, хотя остальные её поля — каждый кадр.
    // Четыре числа занимают ~40 байт из 1024 (худший расчётный кадр ~620).
    j.add(",\"oor0\":%u", (unsigned)s.sensor0OutOfRangeErrors);
    j.add(",\"loss0\":%u", (unsigned)s.sensor0LossEvents);
    j.add(",\"oor1\":%u", (unsigned)s.sensor1OutOfRangeErrors);
    j.add(",\"loss1\":%u", (unsigned)s.sensor1LossEvents);
    // [BUG-043] Занятость канала в живом кадре. Раньше слот приходил только из
    // 30-секундного снимка /api/status, а температуры и «достоверность» — из
    // живого кадра. В итоге карточка датчика смешивала данные разной давности и
    // могла показывать ТЕМПЕРАТУРУ рядом с «вставьте датчик»: снимок ещё не
    // успел увидеть перепривязку, а кадр уже слал живые показания. Наблюдалось
    // 01.10.2026 на живом устройстве.
    //
    // Ром-адрес сюда НЕ влезает: восемь символов на канал, и кадр перестанет
    // помещаться в буфер. Поэтому вердикт карточки строится на слоте, а адрес
    // остаётся из снимка и может отстать на 30 секунд — но вердикт «вставьте
    // датчик» больше не может быть ложным.
    j.add(",\"sl0\":%d", (int)s.sensor0Slot);
    j.add(",\"sl1\":%d", (int)s.sensor1Slot);
    // [A-L5] Причины принудительного выключения реле приходят в живом кадре.
    // Раньше forcedOff/otaLocked жили только в 30-секундном снимке, и при живом
    // WebSocket интерфейс до 30 секунд показывал «реле выключено» без причины
    // — а это ровно то состояние, в котором пользователь ищет ответ.
    j.add(",\"fo\":");    j.raw(s.forcedOff ? "true" : "false");
    j.add(",\"ol\":");    j.raw(safety::otaLocked() ? "true" : "false");
    // [AUD-02] Защёлка стоит, а достоверных измерений нет — снять её некому.
    // Раньше это состояние было неотличимо от штатной фазы охлаждения: и то
    // и другое выглядит как «реле выключено», а отопление при этом не
    // возвращалось до перезагрузки питания.
    //
    // Отдельная двухбуквенная кодировка в живом кадре потребовала бы ещё
    // ~7 байт в буфере, у которого запас после расширения до 384 байт мал
    // (переполнение молча пропускает кадр). Признак выводится в полном
    // снимке (/api/status → relayLatchedNoData), а data/app.js берёт в
    // живом путь fo И m: оба значения уже есть в кадре, а выводить одно и
    // то же дважды — значит завести второй источник рассинхрона.
    // [AUD-09c] Последнее достоверное измерение нужно резервному режиму:
    // в нём больше нет ни одного источника, и по нему автомат решает,
    // можно ли греть.
    // [A-H1] Расхождение датчиков в живом кадре.
    j.add(",\"dv\":%u",  (unsigned)s.divergenceSeconds);
    j.add(",\"do\":%d",  (int)((int8_t)s.outlierChannel));
    // [8.3 п.5] Причина последнего перехода между режимами — по ней UI выбирает
    // текст тоста. Без этого поля ложный трип stuck-детектора и реальный отказ
    // шины показывались ОДНИМ и тем же текстом, и различить их в интерфейсе
    // было невозможно.
    j.add(",\"lr\":%u",  (unsigned)s.lastReason);
    // [8.3 п.7] Идёт принудительная проверка охлаждением. 1/0 вместо
    // true/false — в кадре важен каждый байт (см. g_wsBuf ниже).
    j.add(",\"sv\":%u",  s.stuckVerifying ? 1u : 0u);
    // [C-02] Причина, по которой фаза резерва идёт ВСЛЕПУЮ, — тремя полями.
    //
    // Раньше эти данные жили только в 30-секундном снимке /api/status, а при
    // живом WebSocket снимок не обновляется вовсе. Отсюда то же, что в
    // [BUG-036] и [BUG-037]: показание «последнее измерение 5 минут назад» или
    // «фаза по холодному старту» застывало бы на моменте загрузки страницы и
    // выглядело бы живым. Для поля причины это особенно опасно: устаревшее
    // «измерение было минуту назад» при реальном простое вторые сутки
    // сообщает ровно противоположное тому, что происходит.
    //
    // bc — расписание выбрано на холодном старте (фиксированные 30/30), то
    //      есть история циклов не использовалась;
    // bv — было ли в этой сессии хоть одно достоверное измерение;
    // bl — возраст последнего измерения в МИНУТАХ: минуты, а не секунды,
    //      потому что в резерве это число растёт сутками, а разрядность в
    //      кадре стоит денег. Секунды остаются в полном снимке.
    j.add(",\"bc\":%u",  s.backupColdStart ? 1u : 0u);
    j.add(",\"bv\":%u",  s.lastTempValid ? 1u : 0u);
    j.add(",\"bl\":%u",  s.lastTempValid ? (s.lastTempAgeSeconds / 60UL) : 0UL);
    // [M-03 п.4] Свободная куча ЖИВЫМ кадром.
    //
    // В снимке /api/status поле есть, но при живом WebSocket снимок не
    // обновляется, то есть показатель обновлялся раз в 30 с. Для диагностики
    // памяти этого мало: провал кучи виден по одному кадру, а не по двум
    // соседним снимкам, и не нужен отдельный запрос.
    //
    // В БАЙТАХ, а не в килобайтах: округление до килобайта дало бы в интерфейсе
    // «12.0 KB», то есть видимость десятых при фактическом шаге 1 КБ. Это ровно
    // та ложная точность, ради устранения которой в проекте введены и проверка
    // переполнения буфера, и запрет подставлять ноль вместо отсутствующего.
    // Пять цифр стоят 10 байт кадра — в запасе g_wsBuf (448 при фактических 358).
    j.add(",\"hf\":%u",  (unsigned)s.freeHeap);
    // [v2] Время в живом кадре. Два компактных поля: время известно ли
    // (cv) и сколько секунд прошло с начала эпохи (ce). Признак обязателен
    // отдельно от числа, потому что 0 при неизвестном времени — это не
    // «полночь 1970 года», а отсутствие времени; без признака интерфейс
    // показал бы владельцу дату, которой нет.
    //
    // Время НЕ выводится текстом: строка «ГГГГ-ММ-ДД ЧЧ:ММ:СС» стоила бы
    // 22 байта против 15 у эпохи, а смену часа интерфейс и так видит по
    // изменению ce.
    j.add(",\"cv\":%u", s.clockValid ? 1u : 0u);
    j.add(",\"ce\":%lu", (unsigned long)s.clockEpochUtc);
    // [v3] Расписание — три поля. Их мало, и каждое обязано быть живым:
    // действующая уставка меняется по часам, а из 30-секундного снимка
    // она отставала бы на полминуты — то есть ровно на том интервале, ради
    // которого расписание и затевалось.
    //
    // as — действующая уставка (sp остаётся ручной: разводить их обязательно,
    // иначе в интерфейсе нельзя показать «ручная 25.0, действующая 24.0»).
    // sc — состояние одним числом: 0 выключено, 1 действует, 2 включено, но
    // времени нет, 3 время есть, но не подтверждено (RTC стоял без батарейки).
    // nc — ближайшая смена, epoch UTC, 0 = неизвестно.
    j.add(",\"as\":");    j.addF(s.activeSetpoint, 2);
    j.add(",\"sc\":%u",   (unsigned)s.scheduleState);
    j.add(",\"nc\":%lu",  (unsigned long)s.scheduleNextChange);
    // [v4] Флаг «расписание ВКЛЮЧЕНО». Состояние (sc) его НЕ различает: SCHED_OFF
    // = 0 и когда расписание выключено, и когда включено, но точек нет. Без этого
    // поля чекбокс «Расписание включено» обновлялся только из 30-секундного
    // снимка /api/status, и переключение расписания из HA (MQTT) отражалось в
    // web-UI с задержкой до 30 с; кнопка «Сохранить» из-за того же выглядела
    // «странно» — откатывала галочку до следующего снимка (найдено 17.10.2026).
    j.add(",\"se\":%u",   s.scheduleEnabled ? 1u : 0u);
#if TH_BLE_USE
    // Источник температуры (план 9.3). Поле называется sb, а не sp из плана:
    // sp в кадре уже занято уставкой, и переиспользовать его значило бы
    // сломать существующий UI. sa — активен BLE, sr — код причины 0..5,
    // sl — предпочтительный BLE жив.
    j.add(",\"sa\":%u", s.sourceActive == 2 ? 1u : 0u);
    j.add(",\"sb\":%u", s.sourcePreferredBle ? 1u : 0u);
    j.add(",\"sr\":%u", (unsigned)s.sourceReason);
    j.add(",\"sl\":%u", s.sourcePreferredLive ? 1u : 0u);
#endif
    j.add("}");

    // [A-L17] Переполнение g_wsBuf раньше не обнаруживалось: обрезанный
    // кадр уходил клиенту целиком и просто молча игнорировался в браузере —
    // выглядело бы как «устройство перестало обновлять интерфейс».
    // Теперь такой кадр не отправляется, а причина печатается в журнал.
    if (j.overflow()) {
        LOG_E("WS", "message overflow, frame skipped");
        return false;
    }
    return true;
}

// Вызывающий обязан смотреть результат: окно отправки сокета может быть
// меньше кадра, и «отправили» в этом смысле означает «не отправилось».
static bool wsBroadcast(const char* msg) {
    return g_ws.broadcastText(msg);
}

// ---------------------------------------------------------------------------
//  Сканирование Wi-Fi (неблокирующее)
//
//  Синхронный scanNetworks() блокирует loop() на 1–3 с, что недопустимо:
//  термостат не должен терять темп из-за запроса из браузера. Поэтому
//  сканирование асинхронное, результат отдаётся когда готов.
//
//  Состояния: IDLE -> RUNNING -> DONE -> IDLE
//
//  Два неочевидных, но обязательных момента:
//
//  1) Скан стартует НЕ из обработчика HTTP, а из следующего прохода loop().
//     Если вызвать scanNetworks() прямо в обработчике, радио уходит на
//     сканирование ДО отправки ответа, и TCP-соединение, через которое
//     пришёл запрос, рвётся. Браузер остаётся ждать ответа, который
//     никогда не придёт, — кнопка «молчит».
//
//  2) Результат хранится в памяти TH_WIFI_SCAN_KEEP_MS. Пока скан идёт,
//     точка доступа фактически не отвечает (чип перебирает каналы), и
//     первый же опрос браузера может не дойти. Кэш позволяет отдать
//     результат позднее, когда клиент снова свяжется с устройством.
//
//  3) ОТКАЗ — ЭТО НЕ НОЛЬ СЕТЕЙ, и это отдельное состояние (SCAN_FAILED).
//     Ядра Arduino различают три кода: -1 «идёт», -2 «отказ»,
//     >= 0 «найдено столько». Проверка `done >= 0` стирает различие, и
//     отказ чипа (на ESP32 esp_wifi_scan_start() при поднятой точке
//     доступа возвращает ошибку и НЕ ставит ни одного бита состояния)
//     выглядит снаружи как «сетей ноль» — то есть как пустой дом. Отказ
//     поэтому не кэшируется: следующий запрос повторяет скан.
// ---------------------------------------------------------------------------
enum ScanState : uint8_t { SCAN_IDLE = 0, SCAN_RUNNING, SCAN_DONE, SCAN_FAILED };
static ScanState g_scanState   = SCAN_IDLE;
static bool      g_scanRequested = false;   // ждёт старта в следующем loop()
static uint32_t   g_scanStartMs = 0;
static int        g_scanCount   = 0;
static bool       g_resultFresh = false;    // результат готов и ещё актуален
static uint32_t   g_resultMs    = 0;
static uint8_t    g_resultCh[16] = {0};     // каналы найденных сетей

#define TH_WIFI_SCAN_KEEP_MS  30000UL

static void wifiScanTick(uint32_t nowMs) {
    // Старт отложен на следующий проход цикла: ответ HTTP должен уйти
    // ДО того, как радио уйдёт на сканирование.
    if (g_scanRequested && g_scanState != SCAN_IDLE) {
        // Запрос есть, а состояние не позволяет его выполнить. Состояние не
        // меняется тут НИКОГДА: скан завершает wifiScanTick(), и до него
        // запрос отложен. Значит это заедание, и молчать о нём нельзя —
        // иначе кнопка сканирования просто ничего не делает.
        LOG_W("WIFI", "scan: request pending but state=%d, not starting",
              (int)g_scanState);
        g_scanRequested = false;
    }
    if (g_scanRequested && g_scanState == SCAN_IDLE) {
        // [AUD-030] Скан при придавленной куче не стартует: SDK аллоцирует
        // список bss_info динамически, то есть это ещё один потребитель кучи
        // в момент, когда кучу и так держат очереди отправки. Запрос НЕ теряется
        // (g_scanRequested остаётся true) — старт повторится, когда куча
        // восстановится. Деградация осознанная: кнопка «Сканировать» отвечает
        // с задержкой, а не валит устройство.
        if (port::heapLow()) return;

        g_scanRequested = false;
        g_scanCount     = 0;
        g_resultFresh   = false;
        g_scanStartMs   = nowMs;
        g_scanState     = (port::wifiScanBegin(TH_WIFI_SCAN_MAX_MS_PER_CHAN)
                            == port::WifiScanState::kRunning)
                            ? SCAN_RUNNING : SCAN_FAILED;
        return;
    }

    // Результат протухает — следующий запрос запустит новый скан.
    if (g_resultFresh && (uint32_t)(nowMs - g_resultMs) > TH_WIFI_SCAN_KEEP_MS) {
        g_resultFresh = false;
    }

    if (!g_resultFresh && g_scanState == SCAN_DONE) g_scanState = SCAN_IDLE;
    if (g_scanState != SCAN_RUNNING) return;

    switch (port::wifiScanPoll()) {
        case port::WifiScanState::kDone: {
            const int done = port::wifiScanCount();
            g_scanCount   = done;
            g_scanState   = SCAN_DONE;
            g_resultFresh = true;
            g_resultMs    = nowMs;
            for (int i = 0; i < done && i < 16; i++) g_resultCh[i] = (uint8_t)WiFi.channel(i);
            LOG_I("WIFI", "scan done: %d network(s)", done);
            return;
        }
        case port::WifiScanState::kFailed:
            // Отказ чипа, а не пустой список. Кэш НЕ ставим: иначе все
            // запросы до истечения TH_WIFI_SCAN_KEEP_MS видели бы «0 сетей».
            LOG_W("WIFI", "scan failed (radio refused)");
            g_scanState = SCAN_FAILED;
            return;
        case port::WifiScanState::kRunning:
            break;
    }

    // Скан может «зависнуть»: при активной точке доступа чип переключает
    // канал, и если STA не видит ни одной сети, скан не завершается.
    if ((uint32_t)(nowMs - g_scanStartMs) > TH_WIFI_SCAN_TIMEOUT_MS) {
        WiFi.scanDelete();
        LOG_W("WIFI", "scan timeout (AP may interfere)");
        g_scanState = SCAN_FAILED;
    }
}

// ===========================================================================
//  REST API
// ===========================================================================
// Общий буфер сборки JSON. Держится статическим: 1 КБ на стеке в самом
// глубоком месте вызова (loop -> handleClient -> обработчик) съел бы две
// трети документированного бюджета стека ~1.5 КБ.
//
// РАЗМЕР. После [P0-1] (снимок в поток), [P2-2] (скан в поток) и перевода
// истории циклов в поток (streamHistoryStep) в буфере остались только
// компактные документы: /api/wifi (до ~600 Б с экранированными SSID, именем
// хоста и apSsid), /api/sensors (~550 Б), /api/settings и /api/schedule
// (до ~500 Б), ответы PUT. Буфер 1024 даёт к ним ~70 % запаса.
// История сжатия: 2048 → 2560 [AUD-02/09c] → 3072 [clock] → 3584 [D-03]
// → 2560 [P0-1] → 2048 [P2-2] → 1024 [history-stream]: из общего резерва
// возвращено 2560 Б — это ~78 % доказанного порога «работает/Exception 29»
// (steal-эксперимент: 3264 Б перехвата кучи).
//
// Проверка переполнения в обработчиках остаётся единственной защитой от
// молчаливого обрезания: не помещается — 503 с журналом, а не обрезанный JSON.
static char g_jsonBuf[TH_JSON_BUF_SIZE];

static void sendJson(const char* json) {
    g_server.res().setHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    g_server.res().setHeader("Pragma", "no-cache");
    g_server.res().send(200, "application/json; charset=utf-8", json);
}

static void logRequest(const char* uri);

// ===========================================================================
//  Авторизация изменяющих запросов  [BUG-003, BUG-011]
// ===========================================================================
//
// Ставится ПЕРЕД телом обработчика. Возвращает false, если запрос не
// прошёл проверку — в этом случае ответ уже отправлен и обработчик
// обязан выйти немедленно.
//
// Что проверяется:
//   1. Заголовок X-Auth-Token (общий секрет из NVS).
//   2. Origin: должен указывать на это же устройство.
//
// Открытыми остаются только GET-маршруты: ни один из них не меняет
// состояние термостата, поэтому они безопасны и нужны для аварийной
// диагностики (в том числе когда пользователь ещё не знает токен).
// ===========================================================================
static bool requireAuth() {
    const bool ok = auth::authorized(g_server.req().hasHeader(TH_AUTH_HEADER)
                                         ? g_server.req().header(TH_AUTH_HEADER).c_str()
                                         : nullptr,
                                     g_server.req().uri().c_str());
    if (!ok) {
        g_server.res().setHeader("WWW-Authenticate", "Token realm=\"Thermostat\"");
        g_server.res().send(401, "application/json",
                      "{\"ok\":false,\"error\":\"unauthorized\","
                      "\"hint\":\"send X-Auth-Token header, see Serial log\"}");
        return false;
    }

    if (!auth::csrfOk(g_server.req().hasHeader("Origin")
                          ? g_server.req().header("Origin").c_str() : nullptr,
                      g_server.req().hasHeader("Host")
                          ? g_server.req().header("Host").c_str() : nullptr)) {
        LOG_W("AUTH", "CSRF: rejected %s from Origin=%s",
              g_server.req().uri().c_str(),
              g_server.req().hasHeader("Origin") ? g_server.req().header("Origin").c_str() : "");
        g_server.res().send(403, "application/json",
                      "{\"ok\":false,\"error\":\"forbidden origin\"}");
        return false;
    }
    return true;
}

// [AUD-004, ревью] Отказать новому запросу, пока идёт поток, ДО того как он
// тронет общее состояние потока (g_stream.path / g_stream.snap).
//
// Проверка внутри streamRespondHead() была слишком поздно: обработчик к
// этому моменту уже подменял path и снимок у идущего потока — то есть
// документы смешивались ровно так, как проверка и должна была мешать.
//
// Текст отказа отличается от отказа по нехватке памяти («device busy»), иначе
// по коду ответа нельзя понять, что именно произошло.
static bool refuseIfStreamBusy() {
    if (g_stream.kind == STREAM_NONE) return false;
    LOG_W("HTTP", "another stream is in progress (%s) - request refused",
          g_stream.path);
    g_server.res().send(503, "application/json",
                        "{\"ok\":false,\"error\":\"stream in progress, retry\"}");
    return true;
}

static void handleWifiScan() {
    // [AUD-003] Скан меняет состояние радио: он останавливает ответы точки
    // доступа и приостанавливает сканирование BLE (web.cpp:3143-3145). Раньше
    // маршрут был открыт, то есть любой, кто видит HTTP-порт, мог запускать
    // сканы и собирать список SSID/BSSID соседей. Теперь — только с токеном.
    if (!requireAuth()) return;

    // A status read must never trigger another radio scan. Bare GET remains
    // compatible with legacy clients. Allow time for the queued start.
    const bool statusOnly = g_server.req().method() == port::Method::kGet &&
                            g_server.req().hasArg("status");

    // Нет свежего результата и скан не идёт -> ставим ЗАПРОС на запуск.
    // Сам запуск выполнит wifiScanTick() на следующем проходе loop(),
    // то есть уже ПОСЛЕ того, как этот ответ уйдёт клиенту.
    //
    // Флаг ставится ЧЕРЕЗ ОЧЕРЕДЬ, а не напрямую: на ESP32 обработчик идёт в
    // задаче AsyncTCP, и запись в g_scanRequested оттуда была бы гонкой с
    // читающим его wifiScanTick(). Ответ при этом не меняется ни на байт —
    // он и раньше описывал запрос, а не результат.
    if (g_scanState == SCAN_IDLE && !g_resultFresh) {
        if (statusOnly) {
            sendJson(g_scanRequested ? "{\"scanning\":true,\"started\":false}"
                                     : "{\"scanning\":false,\"idle\":true}");
            return;
        }
        if (g_wifiTrial || g_stream.kind == STREAM_SCAN) {
            g_server.res().send(503, "application/json", "{\"error\":\"wifi busy\"}");
            return;
        }
        if (!postCommand(Command{Cmd::kScanWifiRequest, 0})) {
            LOG_W("WIFI", "scan: queue busy");
            g_server.res().send(503, "application/json",
                                "{\"ok\":false,\"error\":\"queue busy\"}");
            return;
        }
        LOG_I("WIFI", "scan: queued (state=%d)", (int)g_scanState);
        Json j;
        j.begin(g_jsonBuf, sizeof(g_jsonBuf));
        j.add("{\"scanning\":true,\"started\":true}");
        g_server.res().send(202, "application/json", j.c_str());
        return;
    }

    if (g_scanState == SCAN_RUNNING) {
        Json j;
        j.begin(g_jsonBuf, sizeof(g_jsonBuf));
        j.add("{\"scanning\":true,\"started\":false}");
        g_server.res().send(202, "application/json", j.c_str());
        return;
    }

    // Отказ скана — НЕ результат «сетей ноль». Интерфейс обязан отличать
    // «не нашлось сетей» от «чип не ответил»: второе приводит к решению
    // владельца настроить несуществующую сеть. Поэтому error без networks[]
    // и БЕЗ кэша — следующий запрос повторит попытку.
    if (g_scanState == SCAN_FAILED) {
        LOG_W("WIFI", "scan: report failure");
        g_scanState = SCAN_IDLE;
        Json j;
        j.begin(g_jsonBuf, sizeof(g_jsonBuf));
        j.add("{\"scanning\":false,\"count\":0,\"error\":\"scan failed\"}");
        sendJson(j.c_str());
        return;
    }

    // Готов результат -> отдаём его ПОТОКОМ [P2-2]. Результат остаётся в
    // кэше на 30 с, поэтому повторный запрос тоже получит данные, даже если
    // первый ответ потерялся из-за помех от сканирования.
    //
    // Раньше документ собирался в g_jsonBuf (3584 Б), и именно этот endpoint
    // после перевода /api/status на поток задавал размер буфера: до 20 сетей
    // с SSID до 32 байтов — около 2.25 КБ в пределе. Теперь отдача
    // пошаговая: по одной сети за проход петли (STREAM_SCAN, SH_NET), в
    // накопитель g_txBuf порциями с проверками места. Размер g_jsonBuf после
    // этого задавала история циклов (переведена в поток следом), а теперь —
    // компактные документы настроек/датчиков/расписания (~600 Б в пределе).
    //
    // Флаги кэша снимаются ДО начала потока: сеть i читается из результатов
    // драйвера на каждом шаге, и если поток прервётся — следующий запрос
    // получит 202 «scanning» и повторит скан, как и раньше при потере ответа.
    // [BUG-061] Число сетей обязано фиксироваться ПОСЛЕ
    // streamRespondHead(): streamBegin() обнуляет состояние потока, и запись
    // total до вызова давала "count":0 с пустым списком при реально найденных
    // сетях. Тот же порядок, что в handleGraph() и handleGraphHistory().
    // [AUD-004, ревью] Пока идёт другой поток, состояние потока не трогаем.
    if (refuseIfStreamBusy()) return;

    const uint32_t scanTotal = (uint32_t)g_scanCount;

    g_stream.index = 0;
    g_resultFresh  = false;
    g_scanState    = SCAN_IDLE;
    strncpy(g_stream.path, "wifi-scan", sizeof(g_stream.path) - 1);
    const StreamHeaders hdr = {nullptr, nullptr, nullptr, true, 0};
    if (streamRespondHead(STREAM_SCAN, "application/json; charset=utf-8", hdr, nullptr)) {
        g_stream.total = scanTotal;
    }
}

// Шаг результата скана [P2-2]. Порядок полей сети и значения — ровно прежние:
// ssid экранированный, rssi, secure (0/1), channel (из кэша для первых 16).
// Каждая сеть — один txAdd-кластер с проверкой места в начале; провал
// середины оставляет в накопителе L > 191 Б, и повторный вход шага
// блокируется инвариантом у streamRoomFor() — задвоения сети не будет.
static void streamScanStep() {
    switch (g_stream.step) {
        case SH_HEAD:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("{\"scanning\":false,\"count\":%d,\"networks\":[",
                  (int)g_stream.total);
            break;

        case SH_NET:
            if (g_stream.index < g_stream.total) {
                const int i = (int)g_stream.index;
                if (!streamRoomFor(STREAM_ITEM_MAX)) return;
                // [BUG-061] Ключ "ssid" обязателен: до перевода на поток
                // документ собирался как j.add("{\"ssid\":"); j.str(...), и
                // интерфейс (system.js fillNetworks) читает именно n.ssid.
                // Версия 21d3702 потеряла ключ и писала {""ASUS" — невалидный
                // JSON.
                txAdd(i ? ",{\"ssid\":" : "{\"ssid\":");
                if (!txEsc(WiFi.SSID(i).c_str())) return;
                if (!streamRoomFor(STREAM_ITEM_MAX)) return;
                txAdd(",\"rssi\":%d,\"secure\":%d,\"channel\":%d}",
                      (int)WiFi.RSSI(i),
                      (port::wifiScanSecurity(i) != port::WifiSecurity::kOpen) ? 1 : 0,
                      (i < 16) ? (int)g_resultCh[i] : (int)WiFi.channel(i));
                g_stream.index++;
                return;   // одна сеть за проход; шаг продвинется, когда сети кончатся
            }
            // [BUG-061] Намеренный провал в SH_END. Терминатор обязан уехать
            // в ЭТОМ ЖЕ вызове: провайдер (streamContentProvider) трактует
            // возврат 0 как конец документа и до следующего шага не дойдёт.
            // Стенд ESP32-C3 07.10.2026: ответ обрывался сразу после "networks":[ — и на
            // пустом списке, и после последней сети, — а UI показывал
            // «Unexpected end of JSON input» и предлагал ввести SSID вручную.
            [[fallthrough]];

        case SH_END:
            // Идемпотентен, как хвосты графиков ([BUG-048]): повторный вход
            // (в т.ч. после [[fallthrough]]) не дописывает "]}" второй раз.
            if (!g_stream.tailWritten && streamRoomFor(STREAM_ITEM_MAX)) {
                txAdd("]}");
                g_stream.tailWritten = true;
            }
            break;

        default:
            break;
    }
    g_stream.step++;
    g_stream.index = 0;
}


// ---------------------------------------------------------------------------
//  Журнал входящих запросов
//
//  Единственный достоверный способ убедиться, что HTTP-сервер принимает
//  соединения: видеть реальные запросы от клиента. Остальные проверки
//  (ping, connect к самому себе) в режиме точки доступа дают ложный
//  результат, потому что к AP-IP нельзя обратиться снаружи из того же
//  сегмента и нельзя подключиться к нему изнутри.
//
//  /api/status пропускаем: браузер опрашивает его постоянно, и в журнале
//  не должно быть десятка строк в секунду.
// ---------------------------------------------------------------------------
static void logRequest(const char* uri) {
    if (uri && strcmp(uri, "/api/status") == 0) return;
    if (uri && strcmp(uri, "/favicon.ico") == 0) return;
    // Адрес берётся через res().clientIp(), а НЕ через rawClient(). На ESP32
    // rawClient() отдаёт мёртвый клиент, оставленный для ESP8266-движка потока,
    // и его remoteIP() возвращает мусор: в журнал попадали 220.171.253.63,
    // 32.137.253.63 и 0.0.0.255 вместо адреса телефона. На ответ клиенту это не
    // влияло, но журнал с адресом — основной инструмент разбора «кто ходил».
    LOG_I("HTTP", "%s from %s (mode=0x%02X)", uri,
          g_server.res().clientIp().c_str(),
          (unsigned)WiFi.getMode());
}

// --- GET /api/ping: простейшая проверка доступности сервера ---
static void handlePing() {
    logRequest(g_server.req().uri().c_str());
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"pong\":true,\"uptime\":%u,\"mode\":%u,\"ip\":\"%s\"}",
          (unsigned)(millis() / 1000UL), (unsigned)WiFi.getMode(),
          WiFi.getMode() == WIFI_AP_STA ? "192.168.4.1"
              : WiFi.localIP().toString().c_str());
    sendJson(j.c_str());
}

#if TH_FREEZE_PROTECT
static void handleFreeze() {
    fz::Snapshot snapshot;
    thermostat().freezeSnapshot(snapshot);
    if (!encodeFreezeSnapshot(snapshot, g_jsonBuf, sizeof(g_jsonBuf))) {
        g_server.res().send(503, "application/json", "{\"ok\":false,\"error\":\"freeze snapshot too large\"}");
        return;
    }
    sendJson(g_jsonBuf);
}
#endif

// --- GET /api/ble: список BLE-датчиков и выбранный источник ---
//
// GET открыт, как /api/settings: он ничего не меняет. Список берётся из
// снимка службы, а не из реестра: HTTP-поток на ESP32 не имеет права читать
// реестр, который пишет loop().
static void handleBle() {
    logRequest(g_server.req().uri().c_str());
#if TH_BLE_USE
    ble::Snapshot snap;
    ble::service().snapshot(snap);

    const bool prefBle = snap.preferredBle;
    char prefMac[18] = {0};
    char actMac[18] = {0};
    if (prefBle) ble::formatMac(prefMac, sizeof(prefMac), snap.preferredMac);
    if (thermostat().sourceBleActive() && prefBle) {
        ble::formatMac(actMac, sizeof(actMac), snap.preferredMac);
    }

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"supported\":true,\"preferred\":{\"kind\":");
    j.str(prefBle ? "ble" : "ds18b20");
    j.add(",\"mac\":"); j.str(prefMac);
    j.add("},\"active\":{\"kind\":");
    j.str(src::kindName((src::Kind)thermostat().sourceActiveKind()));
    j.add(",\"mac\":"); j.str(actMac);
    j.add(",\"reason\":");
    j.str(src::reasonName((src::Reason)thermostat().sourceReasonCode()));
    j.add("},\"bleAvailable\":");
    j.raw(ble::service().available() ? "true" : "false");
    j.add(",\"dropped\":%u,\"selectionFailed\":%s,\"devices\":[",
          (unsigned)ble::service().dropped(), snap.selectionFailed ? "true" : "false");

    for (uint8_t i = 0; i < snap.count; i++) {
        const ble::DeviceView& d = snap.devices[i];
        if (i) j.ch(',');
        char mac[18];
        ble::formatMac(mac, sizeof(mac), d.mac);
        j.add("{\"mac\":"); j.str(mac);
        j.add(",\"fmt\":"); j.str(d.format == 2 ? "atc" : "custom");
        j.add(",\"name\":"); j.str(d.name);
        j.add(",\"named\":"); j.raw(d.named ? "true" : "false");
        j.add(",\"hasValue\":"); j.raw(d.hasValue ? "true" : "false");
        j.add(",\"t\":%d,\"h\":%u,\"mv\":%u,\"b\":%d,\"rssi\":%d",
              (int)d.tempCenti, (unsigned)d.humidityCenti, (unsigned)d.voltageMv,
              (d.battery <= 100) ? (int)d.battery : -1, (int)d.rssi);
        const char* st = "new";
        if (d.state == ble::DeviceState::kLive)      st = "live";
        else if (d.state == ble::DeviceState::kStale) st = "stale";
        else if (d.state == ble::DeviceState::kRestoring) st = "restoring";
        j.add(",\"state\":"); j.str(st);
        j.add(",\"ageS\":%u", (unsigned)d.ageS);
        j.add(",\"pref\":"); j.raw(d.pref ? "true" : "false");
        j.add(",\"act\":");  j.raw(d.act ? "true" : "false");
        j.add("}");
    }
    j.add("]}");

    if (j.overflow()) {
        LOG_E("BLE", "/api/ble overflow (%u B)", (unsigned)TH_JSON_BUF_SIZE);
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"response too large\"}");
        return;
    }
    sendJson(j.c_str());
#else
    sendJson("{\"supported\":false}");
#endif
}

#if TH_BLE_USE
// --- PUT /api/ble/source: выбрать DS18B20 или BLE-датчик ---
static void handlePutBleSource() {
    logRequest(g_server.req().uri().c_str());
    if (!requireAuth()) return;
    if (!g_server.req().hasArg("plain")) {
        g_server.res().send(400, "application/json",
                            "{\"ok\":false,\"error\":\"empty body\"}");
        return;
    }
    const String& body = g_server.req().arg("plain");
    if (body.length() > TH_HTTP_MAX_BODY) {
        g_server.res().send(413, "application/json",
                            "{\"ok\":false,\"error\":\"body too large\"}");
        return;
    }

    const char* v = jscan::findKey(body.c_str(), body.length(), "source");
    char kind[16] = {0};
    if (!v || !jscan::parseString(v, body.length() - (size_t)(v - body.c_str()),
                                  kind, sizeof(kind))) {
        g_server.res().send(400, "application/json",
                            "{\"ok\":false,\"error\":\"bad source\"}");
        return;
    }

    Payload pay{};
    if (strcmp(kind, "ds18b20") == 0) {
        pay.bleSelect.kind = 0;
    } else if (strcmp(kind, "ble") == 0) {
        const char* mv = jscan::findKey(body.c_str(), body.length(), "mac");
        char macStr[18] = {0};
        if (!mv || !jscan::parseString(mv, body.length() - (size_t)(mv - body.c_str()),
                                       macStr, sizeof(macStr)) ||
            !ble::parseMac(macStr, pay.bleSelect.mac)) {
            g_server.res().send(400, "application/json",
                                "{\"ok\":false,\"error\":\"bad mac\"}");
            return;
        }
        if (!ble::service().hasMac(pay.bleSelect.mac)) {
            g_server.res().send(404, "application/json",
                                "{\"ok\":false,\"error\":\"unknown mac\"}");
            return;
        }
        // [AUD-007, ревью] Проверяем ВМЕСТИМОСТЬ таблицы имён ЗДЕСЬ, до
        // постановки команды. Раньше отказ наступал в отложенном применении
        // (ble::service::selectBle()), когда HTTP-ответ «ok:true» уже ушёл, а
        // интерфейс показал «Источник: <имя>»: устройство молча оставалось на
        // DS18B20, и таблица (в которой нет API удаления) оставалась полной —
        // выбрать датчик было уже нельзя.
        if (!ble::service().canName(pay.bleSelect.mac)) {
            g_server.res().send(409, "application/json",
                                "{\"ok\":false,\"error\":\"names table is full\"}");
            return;
        }
        pay.bleSelect.kind = 1;
    } else {
        g_server.res().send(400, "application/json",
                            "{\"ok\":false,\"error\":\"bad source\"}");
        return;
    }

    if (!postCommandWithPayload(Command{Cmd::kBleSelect, 0}, pay)) {
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"queue busy\"}");
        return;
    }
    sendJson("{\"ok\":true,\"accepted\":true}");
}

// --- PUT /api/ble/name: переименовать BLE-датчик ---
static void handlePutBleName() {
    logRequest(g_server.req().uri().c_str());
    if (!requireAuth()) return;
    if (!g_server.req().hasArg("plain")) {
        g_server.res().send(400, "application/json",
                            "{\"ok\":false,\"error\":\"empty body\"}");
        return;
    }
    const String& body = g_server.req().arg("plain");
    if (body.length() > TH_HTTP_MAX_BODY) {
        g_server.res().send(413, "application/json",
                            "{\"ok\":false,\"error\":\"body too large\"}");
        return;
    }

    const char* mv = jscan::findKey(body.c_str(), body.length(), "mac");
    char macStr[18] = {0};
    Payload pay{};
    if (!mv || !jscan::parseString(mv, body.length() - (size_t)(mv - body.c_str()),
                                   macStr, sizeof(macStr)) ||
        !ble::parseMac(macStr, pay.bleRename.mac)) {
        g_server.res().send(400, "application/json",
                            "{\"ok\":false,\"error\":\"bad mac\"}");
        return;
    }

    const char* nv = jscan::findKey(body.c_str(), body.length(), "name");
    char rawName[TH_BLE_MAX_NAME_BYTES + 1] = {0};
    if (!nv || !jscan::parseString(nv, body.length() - (size_t)(nv - body.c_str()),
                                   rawName, sizeof(rawName))) {
        g_server.res().send(400, "application/json",
                            "{\"ok\":false,\"error\":\"bad name\"}");
        return;
    }
    char norm[TH_BLE_MAX_NAME_BYTES + 1] = {0};
    const uint8_t len = ble::normalizeName(rawName, strlen(rawName),
                                           norm, sizeof(norm));
    if (len == 0) {
        g_server.res().send(400, "application/json",
                            "{\"ok\":false,\"error\":\"bad name\"}");
        return;
    }
    // Payload хранит ровно TH_BLE_MAX_NAME_BYTES без NUL: длина лежит рядом.
    // normalizeName требует буфер с запасом под '\0', поэтому нормализуем в
    // локальный массив, а не прямо в поле payload.
    memcpy(pay.bleRename.name, norm, len);
    pay.bleRename.len = len;

    if (!ble::service().hasMac(pay.bleRename.mac)) {
        g_server.res().send(404, "application/json",
                            "{\"ok\":false,\"error\":\"unknown mac\"}");
        return;
    }
    if (!ble::service().canName(pay.bleRename.mac)) {
        g_server.res().send(409, "application/json",
                            "{\"ok\":false,\"error\":\"names full\"}");
        return;
    }

    if (!postCommandWithPayload(Command{Cmd::kBleRename, 0}, pay)) {
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"queue busy\"}");
        return;
    }
    sendJson("{\"ok\":true,\"accepted\":true}");
}
#endif // TH_BLE_USE

// --- GET /api/status ---
//
// Снимок отдаётся ПОТОКОМ [P0-1]: в обработчике берётся ровно один снимок
// (g_stream.snap переживает проходы петли), заголовки уходят сразу, а сам
// документ дописывают шаги streamStatusStep() между проходами петли — тем же
// механизмом, что /api/export и графики. Петля остаётся живой, пока медленный
// клиент забирает документ, и постоянные 3.5 КБ буфера снимка больше не нужны
// (g_jsonBuf после перевода в поток и истории циклов держится ради компактных
// документов настроек/датчиков/расписания).
//
// Ответ «buffer» (503) из прежней версии больше не встречается: переполнение
// невозможно физически — порции не больше накопителя, а неспособность записи
// оборачивается обрывом потока с журналом, который виден на стенде
// (streamService: «client is not reading» / «response buffer overflow»).
static void handleStatus() {
    // [AUD-004, ревью] Пока идёт другой поток, состояние потока не трогаем.
    if (refuseIfStreamBusy()) return;

    api().snapshot(g_stream.snap);
    strncpy(g_stream.path, "status", sizeof(g_stream.path) - 1);
    const StreamHeaders hdr = {nullptr, nullptr, nullptr, true, 0};
    streamRespondHead(STREAM_STATUS, "application/json; charset=utf-8", hdr, nullptr);
}

// --- GET /api/settings ---
static void handleGetSettings() {
    Settings s = settings().get();

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"setpoint\":");     j.addF(s.setpoint, 2);
    j.add(",\"hysteresis\":");   j.addF(s.hysteresis, 2);
    j.add(",\"k\":");            j.addF(s.k, 2);
    j.add(",\"autoMode\":");     j.raw(s.autoMode ? "true" : "false");
    // [v2] Смещение часов. Отдаётся в настройках, а не в статусе: это
    // редактируемое значение, и клиенту нужно знать текущее, чтобы не
    // перетирать его своим.
    j.add(",\"utcOffsetMin\":"); j.add("%d", (int)s.utcOffsetMin);
    j.add(",\"dirty\":");        j.raw(settings().dirty() ? "true" : "false");
    j.add(",\"limits\":{\"setpointMin\":");    j.addF(TH_SETPOINT_MIN, 2);
    j.add(",\"setpointMax\":");  j.addF(TH_SETPOINT_MAX, 2);
    j.add(",\"hysteresisMin\":");j.addF(TH_HYSTERESIS_MIN, 2);
    j.add(",\"hysteresisMax\":");j.addF(TH_HYSTERESIS_MAX, 2);
    j.add(",\"kMin\":");         j.addF(TH_K_MIN, 2);
    j.add(",\"kMax\":");         j.addF(TH_K_MAX, 2);
    j.add("}}");
    sendJson(j.c_str());
}

// --- PUT /api/settings ---
//
// [A-M8] Upstream ESP8266WebServer reads non-multipart bodies into a String
// before dispatching a route. The vendored parser in src/port/vendor now
// rejects Content-Length above WEBSERVER_MAX_PLAIN_BODY before that read;
// keep it equal to TH_HTTP_MAX_BODY (1024). This handler's length check is a
// second guard for requests that reach application code.
static void handlePutSettings() {
    // [BUG-003] Авторизация ДО logRequest и разбора тела:
    // неауторизованный запрос не должен ни доходить
    // до парсера, ни попадать в лог как обычный.
    if (!requireAuth()) return;
    logRequest(g_server.req().uri().c_str());
    if (!g_server.req().hasArg("plain")) {
        // [BUG-012] Раньше здесь стояли ДВА ответа: sendJson() уже
        // отправил 200 с телом, а следом g_server.res().send(400, ...) сал
        // второй статус и второе тело: клиент получал
        // испорченный HTTP-ответ. Теперь ответ ровно один.
        g_server.res().send(400, "application/json",
                      "{\"ok\":false,\"error\":\"empty body\"}");
        return;
    }

    // [A-L14] Ссылка, а не копия. arg() возвращает const String&, но
    // `const String body` создавал ПОЛНУЮ копию тела в куче на каждый PUT —
    // то есть до 1 КБ временной памяти, которой на ESP8266 и так мало.
    // Тело разбирается ниже синхронно, аргумент живёт до конца обработчика.
    const String& body = g_server.req().arg("plain");
    LOG_D("API", "PUT /api/settings: declared %d, received %u bytes",
          g_server.req().hasHeader("Content-Length")
              ? g_server.req().header("Content-Length").toInt() : -1,
          (unsigned)body.length());
    if (body.length() > TH_HTTP_MAX_BODY) {
        LOG_W("API", "PUT /api/settings: body %u bytes > %u, rejected",
              (unsigned)body.length(), (unsigned)TH_HTTP_MAX_BODY);
        g_server.res().send(413, "application/json", "{\"ok\":false,\"error\":\"body too large\"}");
        return;
    }

    ParsedSettings p;
    char err[64] = {0};
    if (!ThermostatApi::parseSettingsJson(body.c_str(), body.length(), p, err, sizeof(err))) {
        Json j;
        j.begin(g_jsonBuf, sizeof(g_jsonBuf));
        j.add("{\"ok\":false,\"error\":"); j.str(err[0] ? err : "parse error"); j.add("}");
        g_server.res().send(400, "application/json", j.c_str());
        return;
    }

    // Нормализация ЗДЕСЬ, в обработчике, а не в serviceCommands(). Зажим значений -
    // чистая функция, безопасная из сетевого обработчика, и только так полезная
    // нагрузка совпадает с тем, что реально применится: иначе проверка и
    // применение смотрели бы на разные значения.
    Payload pay{};
    if (p.hasSetpoint) {
        pay.settings.present |= kHasSetpoint;
        pay.settings.setpoint = SettingsStore::clampSetpoint(p.setpoint);
    }
    if (p.hasHysteresis) {
        pay.settings.present |= kHasHysteresis;
        pay.settings.hysteresis = SettingsStore::clampHysteresis(p.hysteresis);
    }
    if (p.hasK) {
        pay.settings.present |= kHasK;
        pay.settings.k = SettingsStore::clampK(p.k);
    }
    if (p.hasAutoMode) {
        pay.settings.present |= kHasAutoMode;
        pay.settings.autoMode = p.autoMode;
    }
    if (p.hasUtcOffset) {
        pay.settings.present |= kHasUtcOffset;
        pay.settings.utcOffsetMin = SettingsStore::clampUtcOffsetMin(p.utcOffsetMin);
    }

    // Ключ "password" в теле запроса означает «пароль задаём заново».
    // Его отсутствие — «оставить прежний»: UI не показывает сохранённый
    // пароль, иначе пустое поле затирало бы рабочий пароль в NVS.
    const bool hasNetwork = p.hasWifi;
    if (hasNetwork && (g_wifiTrial || wifiScanInProgress())) {
        g_server.res().send(503, "application/json", "{\"error\":\"wifi busy\"}");
        return;
    }
    if (hasNetwork) {
        strncpy(pay.network.ssid, p.ssid, sizeof(pay.network.ssid) - 1);
        strncpy(pay.network.host, p.hostname, sizeof(pay.network.host) - 1);
        if (p.hasPassword) strncpy(pay.network.pass, p.password, sizeof(pay.network.pass) - 1);
        pay.network.staChannel = p.staChannel;
        pay.network.hasPassword = p.hasPassword;
        pay.network.hasSsid = p.hasSsid;
    }

    // Применение - из loop(). На ESP32 обработчик идёт в задаче AsyncTCP, и
    // запись в состояние термостата оттуда была бы гонкой с регулятором.
    if (!postCommandWithPayload(
            Command{p.hasWifi ? Cmd::kApplyNetwork : Cmd::kApplySettings, 0}, pay)) {
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"queue busy\"}");
        return;
    }

    // Ответ отправляем ДО применения. Раньше WiFi.disconnect() стоял выше по
    // тексту, то есть соединение рвалось раньше, чем уходил ответ: клиент
    // получал сетевую ошибку (таймаут), хотя настройки уже были применены. В UI
    // это выглядело как «Ошибка сохранения» при фактически успешном.
    //
    // Значения в ответе — ИЗ ПОЛУЗНОЙ НАГРУЗКИ, то есть ровно те, что применит
    // loop(). Читать settings() здесь нельзя: это состояние до применения.
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"ok\":true,\"accepted\":true,\"settings\":{");
    j.kv("setpoint", pay.settings.present & kHasSetpoint
                       ? pay.settings.setpoint : settings().setpoint(), 2);
    j.kv("hysteresis", pay.settings.present & kHasHysteresis
                       ? pay.settings.hysteresis : settings().hysteresis(), 2);
    j.kv("k", pay.settings.present & kHasK
                       ? pay.settings.k : settings().k(), 2);
    j.kvB("autoMode", pay.settings.present & kHasAutoMode
                       ? pay.settings.autoMode : settings().autoMode());
    j.kv("utcOffsetMin",
         (int)(pay.settings.present & kHasUtcOffset
                   ? pay.settings.utcOffsetMin : settings().utcOffsetMin()), 0);
    j.add("},\"note\":\"saved to flash after 5 s of idle\"}");
    sendJson(j.c_str());


}

// --- GET /api/sensors ---
static void handleSensors() {
    logRequest(g_server.req().uri().c_str());
    char t0[20], t1[20];
    fmtRom(t0, sizeof(t0), sensors().info(0).rom);
    fmtRom(t1, sizeof(t1), sensors().info(1).rom);

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"count\":2,\"onlineCount\":%u,", (unsigned)sensors().onlineCount());
    j.add("\"sensors\":[");
    for (uint8_t i = 0; i < 2; i++) {
        const SensorInfo& si = sensors().info(i);
        if (i) j.ch(',');
        j.add("{\"index\":%u,", (unsigned)i);
        j.kvS("rom", si.hasAddress ? (i == 0 ? t0 : t1) : "");
        j.kvB("online", si.online);
        j.kvB("valid", si.lastReadValid);
        j.kv("raw", si.raw, 2);
        j.kv("median", si.median, 2);
        j.kv("filtered", si.filtered, 2);
        j.kv("failures", (int)si.failCount, 0);
        j.kv("resolution", (int)si.resolution, 0);
        j.kvB("state", si.state == SENSOR_ONLINE);
        // [PLAN_SENSOR_HOTSWAP] Наблюдаемость реестра. Без slot и absentScans
        // освобождение канала неотличимо от «датчик не отвечает»: снаружи
        // оба выглядят как молчащий датчик, а владелец ищет именно эту разницу.
        // slot = -1 означает, что канал свободен и ждёт датчика.
        j.kv("slot", (int)sensors().channelSlot(i), 0);
        j.kv("absentScans", (int)sensors().absentScans(i), 0);
        j.add("}");
    }
    j.add("],\"recoverySamples\":%u", (unsigned)thermostat().recoverySamples());
    j.kvB("recovering", thermostat().recoveryInProgress());
    j.kvB("skipFilters", sensors().skipFilters());
    j.kvU("outOfRangeErrors", sensors().outOfRangeErrors());
    // [A-L12] Обрыв шины отделён от повреждения данных. Это СОБЫТИЯ потери
    // канала (online -> lost), а не каждое неудачное чтение; одиночные
    // неудачные чтения без потери — в readGlitches.
    j.kvU("lossEvents", sensors().lossEvents());
    j.kvU("readGlitches", sensors().readGlitches());
    // [8.3 п.4] Перезапуски датчика (85 °C вне стартового окна).
    j.kvU("powerOnResets", sensors().powerOnResets());
    // [PLAN_SENSOR_HOTSWAP] Сколько адресов помнит реестр и сколько раз канал
    // менял датчика. Именно эти два числа отличают замену датчика от потери
    // связи: при замене растут оба сразу.
    j.kv("knownSlots", (int)sensors().knownSlots(), 0);
    j.kvU("rebinds", sensors().rebinds());
    // [PLAN_SENSOR_HOTSWAP, R7] Вытеснения из реестра. Ненулевое значение
    // означает, что датчиков менялось больше, чем помнит реестр, и кто-то из
    // прежних адресов забыт безвозвратно — полезно знать при разборе.
    j.kvU("registryEvictions", sensors().registryEvictions());
    // [8.3 п.7] Счётчики stuck-детектора: falseAlarms против trips.
    j.kvU("stuckTrips", thermostat().stuckTrips());
    j.kvU("stuckFalseAlarms", thermostat().stuckFalseAlarms());
    j.kvB("stuckVerifying", thermostat().stuckVerifying());
    j.add("}");
    // Переполнение проверяется по общему правилу проекта: молча обрезанный
    // JSON выглядит снаружи как «поля просто нет», а не как ошибка. Этот
    // документ — один из двух самых больших, оставшихся на g_jsonBuf (1024 Б):
    // экранирование строк даёт до ×6 на управляющий байт.
    if (j.overflow()) {
        LOG_E("API", "sensors: JSON overflow (%u of %u bytes)",
              (unsigned)j.size(), (unsigned)j.capacity());
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"buffer\"}");
        return;
    }
    sendJson(j.c_str());
}

// [v3] Одна строка истории цикла — в накопитель потока.
//
// Кроме длительности (она и раньше была, и остаётся основной величиной для
// SENSOR_BACKUP) отдаются начало и конец в Unix-времени и их местная запись.
// Нулевое время — НЕ ноль в JSON: отсутствие времени пропускается целиком,
// чтобы интерфейс не нарисовал «01.01.1970» там, где времени просто не было.
//
// Местная строка отдаётся потому, что интерфейсу не нужно самому считать
// календарь: тот же utcOffsetMin, что и у часов, и тот же формат, что у поля
// clock.local. Расхождение форматов в одном ответе читалось бы как разные
// данные, а это одни и те же.
//
// Вызывается ПОСЛЕ streamRoomFor(STREAM_ITEM_MAX): вся запись ≤ ~150 Б и в
// зарезервированный кластер влезает целиком. Разбиение на несколько txAdd()
// намеренно: тот же формат, что был у addCycleEntry(Json&), только в поток.
static void txCycleEntry(uint32_t seconds, uint32_t startEpoch, uint32_t endEpoch,
                         bool first) {
    char startLocal[20], endLocal[20];
    const int32_t offsetMin = settings().utcOffsetMin();
    if (startEpoch) {
        ds3231::formatLocal((int64_t)startEpoch, offsetMin, startLocal, sizeof(startLocal));
    } else {
        startLocal[0] = '\0';
    }
    if (endEpoch) {
        ds3231::formatLocal((int64_t)endEpoch, offsetMin, endLocal, sizeof(endLocal));
    } else {
        endLocal[0] = '\0';
    }
    txAdd("%s{\"seconds\":%u,\"duration\":\"%u min\"",
          first ? "" : ",", (unsigned)seconds, (unsigned)(seconds / 60));
    if (endEpoch) {
        txAdd(",\"endEpoch\":%lu", (unsigned long)endEpoch);
        txAdd(",\"endLocal\":\"%s\"", endLocal);
    }
    if (startEpoch) {
        txAdd(",\"startEpoch\":%lu", (unsigned long)startEpoch);
        txAdd(",\"startLocal\":\"%s\"", startLocal);
    }
    txAdd("}");
}

// Шаг /api/history. Порядок полей и формат строк — один в один с прежним
// единовременным сборщиком (его читает data32/history.js). Каждый кластер
// начинается резервом места (инвариант потока), а массивы циклов отдаются по
// одному элементу за проход: на быстром клиенте это один проход петли, на
// медленном — по элементу за проход.
static void streamHistoryStep() {
    const CycleHistory& h = cycleHistory();

    switch (g_stream.step) {
        case HS_HEAD:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("{\"heating\":[");
            break;

        case HS_HEATING:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            if (g_stream.index < g_stream.histHeat) {
                txCycleEntry(h.heating()[g_stream.index], h.heatingStart(g_stream.index),
                             h.heatingEnd()[g_stream.index], g_stream.index == 0);
                g_stream.index++;
                return;
            }
            txAdd("],\"cooling\":[");
            break;

        case HS_COOLING:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            if (g_stream.index < g_stream.histCool) {
                txCycleEntry(h.cooling()[g_stream.index], h.coolingStart(g_stream.index),
                             h.coolingEnd()[g_stream.index], g_stream.index == 0);
                g_stream.index++;
                return;
            }
            // Счётчики — из замороженных значений, а не из живого CycleHistory:
            // только так "counts" гарантированно совпадает с длиной массивов,
            // уже отданных выше (см. поля hist* у g_stream).
            txAdd("],\"counts\":{\"heating\":%u,\"cooling\":%u},",
                  (unsigned)g_stream.histHeat, (unsigned)g_stream.histCool);
            break;

        case HS_TAIL_A: {
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            char lh[20], lc[20], eh[20], ec[20];
            fmtDuration(lh, sizeof(lh), g_stream.histLastHeat);
            fmtDuration(lc, sizeof(lc), g_stream.histLastCool);
            fmtDuration(eh, sizeof(eh), g_stream.histEstHeat);
            fmtDuration(ec, sizeof(ec), g_stream.histEstCool);
            txAdd("\"lastHeating\":\"%s\",\"lastCooling\":\"%s\","
                  "\"estimatedHeating\":\"%s\",\"estimatedCooling\":\"%s\","
                  "\"estimatedHeatingSeconds\":%u,\"estimatedCoolingSeconds\":%u,",
                  lh, lc, eh, ec,
                  (unsigned)g_stream.histEstHeat, (unsigned)g_stream.histEstCool);
            break;
        }

        case HS_TAIL_B:
            if (!streamRoomFor(STREAM_ITEM_MAX)) return;
            txAdd("\"backupAvailable\":%s,\"minCyclesForBackup\":%u,\"weights\":[",
                  h.hasEnoughForBackup() ? "true" : "false",
                  (unsigned)TH_MIN_CYCLES_FOR_BACKUP);
            for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE; i++) {
                txAdd("%s%u", i ? "," : "", (unsigned)TH_BACKUP_WEIGHTS[i]);
            }
            txAdd("],\"currentCycleSeconds\":%u,\"interruptedCycleSeconds\":%u,"
                  "\"rejected\":%u,\"timeKnown\":%s,\"utcOffsetMin\":%d}",
                  (unsigned)thermostat().currentCycleSeconds(),
                  (unsigned)thermostat().interruptedSeconds(),
                  (unsigned)h.rejected(),
                  clock().timeValid() ? "true" : "false",
                  (int)settings().utcOffsetMin());
            break;

        default:
            break;
    }
    g_stream.step++;
    g_stream.index = 0;
}

// --- GET /api/history ---
//
// Документ отдаётся ПОТОКОМ, как /api/status и /api/export. Он был последней
// фиксированной записью, ради которой общий буфер JSON держался 2048 Б: до
// 10 циклов с датами — ~1.7 КБ worst case. Теперь буфер ужат до 1024 Б, а
// строки циклов дописываются шагами streamHistoryStep() между проходами
// петли. Формат ответа НЕ изменился — его читает data32/history.js.
static void handleHistory() {
    logRequest(g_server.req().uri().c_str());

    // [AUD-004, ревью] Пока идёт другой поток, состояние потока не трогаем.
    if (refuseIfStreamBusy()) return;

    // Заморозка счётчиков и оценок ДО старта потока — см. поля hist* у
    // g_stream: иначе цикл, завершившийся между проходами петли, развёл бы
    // "counts" с длиной уже отданных массивов.
    const CycleHistory& h = cycleHistory();
    g_stream.histHeat     = h.heatingCount();
    g_stream.histCool     = h.coolingCount();
    g_stream.histLastHeat = thermostat().lastHeatingSeconds();
    g_stream.histLastCool = thermostat().lastCoolingSeconds();
    g_stream.histEstHeat  = thermostat().estimatedHeating();
    g_stream.histEstCool  = thermostat().estimatedCooling();

    strncpy(g_stream.path, "history", sizeof(g_stream.path) - 1);
    // legacyNoCache=true: прежний sendJson() отдавал и Cache-Control, и
    // Pragma: no-cache для клиентов HTTP/1.0 — набор заголовков сохраняется.
    const StreamHeaders hdr = {nullptr, nullptr, nullptr, true, 0};
    if (streamRespondHead(STREAM_HISTORY, "application/json; charset=utf-8", hdr, nullptr)) {
        // Только ради журнала обрыва (streamService): сколько элементов всего.
        g_stream.total = (uint16_t)(g_stream.histHeat + g_stream.histCool);
    }
    // Отдачу продолжает web::loop() — см. handleGraph().
}

// ---------------------------------------------------------------------------
//  GET /api/schedule  ·  PUT /api/schedule
// ---------------------------------------------------------------------------
//
// Отдельный ресурс, а не поле в /api/settings: у расписания своя частота
// (правят раз в месяц) и свой отложенный таймаут записи. Класть его в
// настройки означало бы, что движение по полю времени переписывает запись
// настроек — то есть износ Flash на каждый символ.
static void handleGetSchedule() {
    logRequest(g_server.req().uri().c_str());
    ScheduleInfo si;
    schedule().info(si);

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"ok\":true,\"enabled\":"); j.raw(si.enabled ? "true" : "false");
    j.add(",\"count\":%u", (unsigned)si.count);
    j.add(",\"state\":\"%s\"", scheduleStateName((ScheduleState)si.state));
    j.add(",\"timeKnown\":"); j.raw(si.timeKnown ? "true" : "false");
    // [D-02] Достоверность отдельно от наличия: время может быть и видно, и
    // при этом не подтверждено (RTC стоял без батарейки). Интерфейс обязан
    // различать «нечем смотреть» и «смотреть не на что».
    j.add(",\"timeTrusted\":"); j.raw(si.timeTrusted ? "true" : "false");
    j.add(",\"activeIndex\":%d", (int)si.activeIndex);
    j.add(",\"activeSetpoint\":"); j.addF(si.activeSetpoint, 2);
    j.add(",\"manualSetpoint\":"); j.addF(si.manualSetpoint, 2);
    j.add(",\"dirty\":"); j.raw(si.dirty ? "true" : "false");
    j.add(",\"saves\":%u", (unsigned)si.saveCount);
    j.add(",\"changes\":%u", (unsigned)si.changes);
    j.add(",\"nextChange\":%lu", (unsigned long)si.nextChangeEpoch);
    {
        char stamp[20];
        if (si.nextChangeEpoch) {
            ds3231::formatLocal((int64_t)si.nextChangeEpoch, settings().utcOffsetMin(),
                                stamp, sizeof(stamp));
        } else {
            stamp[0] = '\0';
        }
        j.add(",\"nextChangeLocal\":\"%s\"", stamp);
    }
    j.add(",\"points\":[");
    for (uint8_t i = 0; i < si.count; i++) {
        if (i) j.ch(',');
        // Минуты суток, а не "HH:MM": разбор на устройстве не должен знать
        // про строковый формат времени (см. parseScheduleJson). Время для
        // показа — забота интерфейса, у которого есть utcOffsetMin.
        j.add("{\"minute\":%u,\"setpoint\":%d}",
              (unsigned)sched::minuteOfDay(si.e[i].hour, si.e[i].minute),
              (int)si.e[i].setpointCenti);
    }
    j.add("]");
    j.add(",\"limits\":{\"maxPoints\":%d,\"setpointMin\":", (int)TH_SCHEDULE_MAX_POINTS);
    j.addF(TH_SETPOINT_MIN, 2);
    j.add(",\"setpointMax\":");
    j.addF(TH_SETPOINT_MAX, 2);
    j.add("}}");
    if (j.overflow()) {
        LOG_E("API", "schedule: JSON overflow (%u of %u bytes)",
              (unsigned)j.size(), (unsigned)j.capacity());
        g_server.res().send(503, "application/json",
                      "{\"ok\":false,\"error\":\"buffer\"}");
        return;
    }
    sendJson(j.c_str());
}

static void handlePutSchedule() {
    if (!requireAuth()) return;
    logRequest(g_server.req().uri().c_str());
    if (!g_server.req().hasArg("plain")) {
        g_server.res().send(400, "application/json",
                      "{\"ok\":false,\"error\":\"empty body\"}");
        return;
    }
    const String& body = g_server.req().arg("plain");
    if (body.length() > TH_HTTP_MAX_BODY) {
        g_server.res().send(413, "application/json", "{\"ok\":false,\"error\":\"body too large\"}");
        return;
    }

    ParsedSchedule p;
    char err[64] = {0};
    if (!ThermostatApi::parseScheduleJson(body.c_str(), body.length(), p, err, sizeof(err))) {
        Json j;
        j.begin(g_jsonBuf, sizeof(g_jsonBuf));
        j.add("{\"ok\":false,\"error\":"); j.str(err[0] ? err : "parse error"); j.add("}");
        g_server.res().send(400, "application/json", j.c_str());
        return;
    }

    // Валидация и нормализация - ЗДЕСЬ, в обработчике. sched::normalize() пишет
    // в переданный буфер и зависит только от полезной нагрузки и границ
    // уставки, то есть это чистая функция: результат можно получить в сетевом
    // потоке, положить в очередь и применить из loop() без второго разбора.
    // Повторная нормализация в setEntries() на этом шаге идемпотентна.
    Payload pay{};
    pay.schedule.enabled   = p.enabled;
    pay.schedule.hasPoints = p.hasPoints;

    // ЯВНО пустой список точек (hasPoints && count == 0) — законная команда
    // «очистить расписание», а НЕ ошибка. setEntries() такое принимает
    // («Пустое расписание — законное состояние»), диалог удаления последней
    // точки в интерфейсе обещает владельцу ровно это, а README не перечисляет
    // пустой набор среди причин ответа 400. Отличить его от «пришли точки, но
    // все вне границ» можно только по ВХОДУ: normalize() вернул бы 0 и там и
    // там, но там вход был непуст. Поэтому нормализация ниже выполняется
    // только для непустого входа, а пустой уходит в очередь как count == 0.
    if (p.hasPoints && p.count > 0) {
        // Границы уставки — те же константы конфигурации, что и в
        // ScheduleManager::setpointMinCenti()/MaxCenti(), только выраженные
        // напрямую: методы приватные, а sched::normalize() принимает границы
        // параметром именно для того, чтобы вызывающая сторона решала сама.
        ScheduleEntryRecord tmp[TH_SCHEDULE_MAX_POINTS];
        memset(tmp, 0, sizeof(tmp));
        // Копия ВХОДА обязательна: sched::normalize() нормализует массив на
        // месте, то есть читает arr[i] и тут же пишет уплотнённое обратно. Без
        // копии на вход подаётся мусор, normalize() находит ноль допустимых
        // точек, и расписание отвергается как пустое - то есть ошибка выглядит
        // как «клиент прислал ерунду», хотя прислал правильные данные.
        for (uint8_t i = 0; i < p.count && i < TH_SCHEDULE_MAX_POINTS; ++i) {
            tmp[i] = p.e[i];
        }
        const uint8_t m = sched::normalize(
            tmp, p.count,
            (int16_t)(TH_SETPOINT_MIN * 100.0f),
            (int16_t)(TH_SETPOINT_MAX * 100.0f));
        if (m == 0) {
            Json j;
            j.begin(g_jsonBuf, sizeof(g_jsonBuf));
            j.add("{\"ok\":false,\"error\":\"no valid points\"}");
            g_server.res().send(400, "application/json", j.c_str());
            return;
        }
        pay.schedule.count = m;
        for (uint8_t i = 0; i < m; ++i) {
            pay.schedule.points[i].hour          = tmp[i].hour;
            pay.schedule.points[i].minute        = tmp[i].minute;
            pay.schedule.points[i].setpointCenti = tmp[i].setpointCenti;
        }
    }

    // Порядок «сначала включение, потом точки» - как в ThermostatApi::setSchedule:
    // обратный дал бы тонкое промежуточное состояние.
    if (!postCommandWithPayload(Command{Cmd::kApplySchedule, 0}, pay)) {
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"queue busy\"}");
        return;
    }

    // Ответ отправляем ДО применения и ДО записи во Flash — как и в
    // PUT /api/settings: запись отложенная, и обещать её в ответе было бы
    // враньём. Состояние dirty в ответе говорит ровно то, что происходит.
    //
    // activeSetpoint и count здесь УЖЕ известны и точны: расписание нормализовано
    // выше, а действующая уставка после нормализации не меняется - она та же
    // самая точка, просто отсортированная. Состояние в ответе не отдаётся:
    // истина - в GET /api/schedule, который интерфейс и так перезапрашивает.
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"ok\":true,\"accepted\":true,\"enabled\":");
    j.raw(pay.schedule.enabled ? "true" : "false");
    j.add(",\"count\":%u", (unsigned)(p.hasPoints ? pay.schedule.count : p.count));
    j.add(",\"note\":\"saved to flash after 5 s of idle\"}");
    sendJson(j.c_str());
}

// --- GET /api/graph ---
static void handleGraph() {
    logRequest(g_server.req().uri().c_str());
    GraphHistory& g = graphHistory();
    // Точки отдаются компактными массивами: [uptime, raw*100, filt*100, setp*100, relay, mode]
    // Целочисленные сотые градуса экономят ~40% трафика.
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    const auto usage = thermostat().relayUsageMinutes();
    j.add("{\"intervalSec\":%u,\"count\":%u,\"capacity\":%u,"
          "\"relayUsage\":{\"onMinutes\":%u,\"offMinutes\":%u},\"points\":[",
          (unsigned)TH_GRAPH_SLOT_SEC, (unsigned)g.count(), (unsigned)g.capacity(),
          (unsigned)usage.on, (unsigned)usage.off);
    if (j.overflow()) {
        LOG_E("API", "graph: head overflow");
        g_server.res().send(500, "application/json", "{\"error\":\"buffer\"}");
        return;
    }

    // [BUG-015] Массив точек отдаётся ПОТОКОМ: на 288 точках документ
    // составляет около 7.9 КБ, что вчетверо больше g_jsonBuf. Раньше
    // переполнение проглатывалось молча и клиент получал обрезанный JSON.
    //
    // [AUD-03] Обработчик только НАЧИНАЕТ поток и сразу выходит. Сама отдача
    // идёт из web::loop() порциями с бюджетом на проход: пока 288 точек
    // писались подряд внутри этого обработчика, медленный клиент держал
    // петлю занято дольше TH_SAFETY_LOOP_TIMEOUT_MS и гасил отопление.
    // [AUD-03] Заголовки и начало документа уходят сразу, тело — между
    // проходами петли. См. разбор у streamRespondHead(): режим ядра
    // [AUD-004, ревью] Пока идёт другой поток, состояние потока не трогаем.
    if (refuseIfStreamBusy()) return;

    // использовать нельзя, он завершает поток сразу после обработчика.
    strncpy(g_stream.path, "graph", sizeof(g_stream.path) - 1);
    const StreamHeaders hdr = {nullptr, nullptr, nullptr, false, 0};
    if (streamRespondHead(STREAM_GRAPH, "application/json; charset=utf-8",
                          hdr, j.c_str())) {
        // Первый проход отдачи делает web::loop() сразу после handleClient()
        // вернётся: обработчик не имеет права блокировать петлю даже на одну
        // порцию. Ничего здесь не отдаём намеренно.
        //
        // [BUG-048] Число точек фиксируется ЗДЕСЬ, после streamBegin(), который
        // обнуляет состояние потока. Шаг отдачи и sourceExhausted() читают
        // именно его, поэтому кольцо, доехавшее посреди отдачи, не продлит
        // массив после терминатора.
        g_stream.total = graphHistory().count();
    }
}

// --- GET /api/wifi ---
static void handleWifi() {
    logRequest(g_server.req().uri().c_str());

    char mdnsUrl[64];
#if TH_MDNS_USE
    snprintf(mdnsUrl, sizeof(mdnsUrl), "http://%s.local", g_host);
#else
    // [P1-audit] mDNS выключен: поле остаётся в схеме, чтобы UI не менялся,
    // но адрес честно пуст.
    mdnsUrl[0] = '\0';
#endif

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{");
    j.kvB("connected", api().networkConnected());
    j.kvS("ssid", g_ssid);
    j.kvS("ip", api().networkIp());
    j.kvS("mac", api().networkMac());
    j.kvS("mdns", g_host);
    j.kvS("mdnsUrl", mdnsUrl);
    j.kv("rssi", (int)api().networkRssi(), 0);
    j.kvS("state", g_wifiState == WST_CONNECTED ? "CONNECTED" :
                     (g_wifiState == WST_CONNECTING ? "CONNECTING" : "IDLE"));
    j.kvB("apActive", g_apActive);
    j.kvS("apSsid", g_apSsid);
    j.kvS("apIp", "192.168.4.1");
    // [A-L13] Пароль не отдаётся — см. пояснение в /api/status. Здесь маршрут
    // тоже открытый (GET), поэтому истина та же.
    j.kvS("wlStatus", wlStatusName(g_lastStatus));
    j.kv("wlStatusCode", (int)g_lastStatus);
    j.kvU("attempt", g_wifiAttemptId);
    j.kvB("testing", g_wifiTrial);
    j.kvS("wifiError", g_wifiFailure);
    j.kvB("hasPassword", settings().networkHasPassword());
    j.kvU("fails", g_staFailCount);
    j.kvU("backoffSec", (unsigned)(g_wifiCurrentBackoffMs / 1000UL));
    j.kvU("apClients", (unsigned)WiFi.softAPgetStationNum());
    j.kv("staChannel", (int)g_staChannel);
    j.kv("apChannel", (int)g_apChannel);
    j.add("}");
    // Самый большой из оставшихся документов g_jsonBuf (1024 Б): при
    // экранировании SSID/имени хоста управляющими байтами (до ×6 на байт,
    // mdnsUrl включает хост ещё раз на ESP32) предельный размер приближается
    // к буферу. Проверка обязана быть, а не подразумеваться.
    if (j.overflow()) {
        LOG_E("API", "wifi: JSON overflow (%u of %u bytes)",
              (unsigned)j.size(), (unsigned)j.capacity());
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"buffer\"}");
        return;
    }
    sendJson(j.c_str());
}

// --- GET /api/mqtt — открытый маршрут, секретов не отдаёт --------------------
//
// Пароль брокера НИКОГДА не покидает устройство: наружу идёт только признак
// hasPassword. Маршрут открыт по общему правилу (GET ничего не меняет) — по
// нему владелец видит состояние подключения, не зная токена.
static void handleGetMqtt() {
    logRequest(g_server.req().uri().c_str());
    const MqttSettings& m = settings().mqtt();

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{");
    j.kvS("host", m.host);
    j.kv("port", (int)m.port);
    j.kvS("user", m.user);
    j.kvS("prefix", m.prefix);
    j.kvB("enabled", m.enabled);
    j.kvB("hasPassword", settings().mqttHasPassword());
    // supported=false — MQTT выключен сборкой (TH_MQTT_USE=0, сейчас env:esp8266).
    // UI по этому флагу убирает карточку MQTT целиком: настраивать нечего.
    j.kvB("supported", TH_MQTT_USE != 0);
    j.kvS("deviceId", th::mqtt::mqtt().deviceId());
    j.kvS("state", th::mqtt::mqtt().stateName());
    j.kvB("connected", th::mqtt::mqtt().connected());
    j.kvU("published", th::mqtt::mqtt().publishedCount());
    j.kvU("reconnects", th::mqtt::mqtt().reconnectCount());
    j.kvU("dropped", th::mqtt::mqtt().droppedMessages());
    j.add("}");
    if (j.overflow()) {
        LOG_E("API", "mqtt: JSON overflow (%u of %u bytes)",
              (unsigned)j.size(), (unsigned)j.capacity());
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"buffer\"}");
        return;
    }
    sendJson(j.c_str());
}

// --- PUT /api/mqtt — за токеном, как PUT /api/settings ------------------------
static void handlePutMqtt() {
    if (!requireAuth()) return;
    logRequest(g_server.req().uri().c_str());
    if (!g_server.req().hasArg("plain")) {
        g_server.res().send(400, "application/json",
                      "{\"ok\":false,\"error\":\"empty body\"}");
        return;
    }
    const String& body = g_server.req().arg("plain");
    if (body.length() > TH_HTTP_MAX_BODY) {
        g_server.res().send(413, "application/json",
                            "{\"ok\":false,\"error\":\"body too large\"}");
        return;
    }

    ParsedMqtt p;
    char err[64] = {0};
    if (!ThermostatApi::parseMqttJson(body.c_str(), body.length(), p, err, sizeof(err))) {
        Json j;
        j.begin(g_jsonBuf, sizeof(g_jsonBuf));
        j.add("{\"ok\":false,\"error\":"); j.str(err[0] ? err : "parse error"); j.add("}");
        g_server.res().send(400, "application/json", j.c_str());
        return;
    }

    // Частичный PUT: базой служат ТЕКУЩИЕ значения, присланные поля перекрывают
    // их. Так «прислали только enabled» не стирает host, а отсутствие ключа
    // password не стирает пароль (UI его не показывает).
    MqttSettings cfg = settings().mqtt();
    if (p.hasHost) {
        strncpy(cfg.host, p.host, sizeof(cfg.host) - 1);
        cfg.host[sizeof(cfg.host) - 1] = '\0';
    }
    if (p.hasUser) {
        strncpy(cfg.user, p.user, sizeof(cfg.user) - 1);
        cfg.user[sizeof(cfg.user) - 1] = '\0';
    }
    if (p.hasPassword) {
        strncpy(cfg.password, p.password, sizeof(cfg.password) - 1);
        cfg.password[sizeof(cfg.password) - 1] = '\0';
    }
    if (p.hasPrefix) {
        strncpy(cfg.prefix, p.prefix, sizeof(cfg.prefix) - 1);
        cfg.prefix[sizeof(cfg.prefix) - 1] = '\0';
    }
    if (p.hasPort)    cfg.port    = p.port;
    if (p.hasEnabled) cfg.enabled = p.enabled;

    // Нормализация — ЗДЕСЬ, как и для настроек: полезная нагрузка обязана
    // совпадать с тем, что реально применится.
    SettingsStore::normalizeMqtt(cfg);

    Payload pay{};
    memcpy(pay.mqtt.host, cfg.host, sizeof(pay.mqtt.host));
    memcpy(pay.mqtt.user, cfg.user, sizeof(pay.mqtt.user));
    memcpy(pay.mqtt.password, cfg.password, sizeof(pay.mqtt.password));
    memcpy(pay.mqtt.prefix, cfg.prefix, sizeof(pay.mqtt.prefix));
    pay.mqtt.port        = cfg.port;
    pay.mqtt.enabled     = cfg.enabled;

    if (!postCommandWithPayload(Command{Cmd::kApplyMqtt, 0}, pay)) {
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"queue busy\"}");
        return;
    }

    // Ответ ДО применения и с значениями ИЗ ПОЛУЗНОЙ НАГРУЗКИ — ровно теми, что
    // применит loop(). Пароль не эхоится ни в каком виде, только hasPassword.
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"ok\":true,\"accepted\":true,\"mqtt\":{");
    j.kvS("host", pay.mqtt.host);
    j.kv("port", (int)pay.mqtt.port);
    j.kvS("user", pay.mqtt.user);
    j.kvS("prefix", pay.mqtt.prefix);
    j.kvB("enabled", pay.mqtt.enabled);
    j.kvB("hasPassword", settings().mqttHasPassword());
    j.add("},\"note\":\"saved to flash after 5 s of idle\"}");
    sendJson(j.c_str());
}

//
// Отдельный маршрут, а не продолжение /api/graph: там лежат 5-минутные
// точки за 24 часа (из ОЗУ), здесь — агрегаты по часам из Flash с
// глубиной до TH_GRAPH_PERSIST_HOURS. Клиент сам решает, какой ряд
// показать, и может переключать период без потери уже загруженного.
static void handleGraphHistory() {
    logRequest(g_server.req().uri().c_str());
    GraphHistory& g = graphHistory();

    // [AUD-004, ревью] Пока идёт другой поток, состояние потока не трогаем.
    if (refuseIfStreamBusy()) return;

    // [AUD-06] Сортировка по hourIdx исчезла вместе с двумя статическими
    // массивами по 288 байт (576 байт DRAM). persistedGet() теперь сам
    // отдаёт агрегаты в порядке времени: номера страниц выстроены по их
    // собственному baseHourIdx, а накопленная страница в ОЗУ идёт последней
    // и она всегда самая свежая. Сортировать больше нечего, и браузер
    // получает точки уже в том порядке, в котором их рисует.
    //
    // Побочная выгода: чтений Flash на элемент стало одно вместо
    // «до восьми плюс ещё одно на сортировку».
    uint16_t n = g.persistedCount();
    if (n > (uint16_t)TH_GRAPH_PERSIST_HOURS) n = (uint16_t)TH_GRAPH_PERSIST_HOURS;

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"intervalSec\":3600,\"count\":%u,\"capacity\":%u,\"saves\":%u,\"hours\":[",
          (unsigned)n, (unsigned)TH_GRAPH_PERSIST_HOURS,
          (unsigned)g.persistCount());
    if (j.overflow()) {
        LOG_E("API", "graph/history: head overflow");
        g_server.res().send(500, "application/json", "{\"error\":\"buffer\"}");
        return;
    }

    // [BUG-015] + [AUD-03] Массив агрегатов (~5.2 КБ на 144 штуки) не
    // помещаются в g_jsonBuf, поэтому отдаётся потоком. Обработчик
    // только начинает поток; отдача идёт из web::loop() с бюджетом на
    // проход, иначе 144 чтения из Flash подряд держали бы петлю занято
    // дольше порога watchdog'а.
    strncpy(g_stream.path, "graph-hist", sizeof(g_stream.path) - 1);
    const StreamHeaders hdr = {nullptr, nullptr, nullptr, false, 0};
    if (streamRespondHead(STREAM_GRAPH_HISTORY, "application/json; charset=utf-8",
                          hdr, j.c_str())) {
        g_stream.total = n;   // n <= TH_GRAPH_PERSIST_HOURS (144), тип uint16_t с запасом
    }
    // Отдачу продолжает web::loop() — см. handleGraph().
}

// ===========================================================================
//  OTA-обновление прошивки [SPEC §25 — только локально, без облака]
// ===========================================================================
//
// Отдельные маршруты вместо готовой формы ESP8266HTTPUpdateServer, потому
// что нужен русский интерфейс и обязательное отключение реле ДО записи
// во Flash. Обработчик POST вызывается ядром сервера уже после приёма
// всего файла, поэтому реле гасится заранее — на GET формы и на
// подтверждении пользователя.
//
// Почему реле выключается: прошивка занимает секунды, в течение которых
// loop() не выполняется. Без явного отключения термостат либо сработает
// watchdog'ом по таймауту 15 с (отопление выключится ПОСЛЕ установки
// прошивки без предупреждения), либо, что хуже, останется включённым
// без контроля. Поэтому на время OTA реле принудительно OFF, а флаг
// снимается только явным действием пользователя.
static void otaPrepare() {
    // Stop WS traffic immediately; OTA callbacks and ESP32 broadcasts may run
    // on different tasks, so waiting for the next web::loop() leaves a race.
    port::setOtaBusy(true);

    // [BUG-064] КЛИЕНТЫ WS ОТДАЮТСЯ КУЧЕ СРАЗУ — при открытии окна, а не в
    // kStart. Замер 14.10 (COM10): closeClients() прямо в kStart возвращал
    // куче лишь ~72 Б «в момент вызова» — память pcb/pbuf уходит после
    // завершения FIN, то есть сотнями миллисекунд позже проверки
    // port::heapLow(), а тело образа уже льётся. Открытая форма /update —
    // это и есть сессия OTA (реле уже заблокировано ниже), и пока человек
    // выбирает файл, FIN успевает доезжать: kStart видит освобождённую кучу.
    // Вклад WS-слота (pcb + очередь TX + буфер рукопожатия) — тот самый
    // запас, которого не хватало записи 2 МБ: kStart видел free=1760..2856 B
    // при поле 3072, и запись, начатая на грани, ловила Exception 29 (blob
    // 212 Б без сплошного блока — mem:esp8266_slow_client_crash).
    // [A-H2] Сверяемся с safety, а не только со своим флагом: защёлка
    // охватывает физический выход реле и снимается только после очистки OTA.
    if (g_otaRelayOff && safety::otaLocked()) {
        // Повторное открытие страницы не должно полагаться на то, что
        // applyLatch уже успел пройти в основном loop().
        port::boardSetRelay(false);
        return;
    }
    g_otaRelayOff = true;
    port::setOtaBusy(true);
    g_otaUnlockPending.store(false);

    // [BUG-002] Ставим блокировку OTA в safety, а не только «гасим реле».
    //
    // Раньше здесь был только safety::relayOff(), то есть watchdog-
    // блокировка. Её снимает rearm(), а он вызывался из handleSensorTick
    // КАЖДУЮ секунду при наличии достоверной температуры — то есть
    // практически сразу. Нагрев возобновлялся прямо во время записи во
    // Flash, несмотря на все обещания в комментариях ниже.
    //
    // safety::otaLock() держится до успешного reboot или до отмены OTA и
    // попытки remount; снятие после ошибки выполняется основным loop().
    safety::otaLock(true);
    // Погасить GPIO до Update.begin()/первой записи. applyLatch() синхронизирует
    // relay_ с этим физическим OFF при следующем проходе основного loop().
    port::boardSetRelay(false);
    g_otaFlushPending.store(true);
    LOG_W("OTA", "relay LOCKED during OTA (firmware update)");

    // Закрываем WS после физического OFF: закрытие клиента может занять время,
    // поэтому оно не должно отодвигать релейную защёлку.
    const uint8_t wsBefore = (uint8_t)g_ws.clientCount();
    g_ws.closeClients();
    if (wsBefore) {
        LOG_W("OTA", "WS clients closed for OTA session (was=%u)",
              (unsigned)wsBefore);
    }
}

// [AUD-012] Обновляет метку последнего прогресса. Если сессия оборвётся без
// kEnd (закрытая вкладка), основной loop после таймаута отменит Update,
// попробует смонтировать LittleFS и только затем поставит запрос на снятие
// блокировки.
// Раньше такой сессии не было — флаг g_otaActive оставался в true навсегда,
// port::setOtaBusy(true) глушил WebSocket, и живые кадры не шли до
// перезагрузки.
void otaUploadProgress() {
    g_otaLastProgressMs.store((uint32_t)millis());

    // [OTA-8266] Кормим аппаратный watchdog реле на КАЖДОЙ порции приёма.
    //
    // Симптом (стенд 20.11.2026, ESP8266 .109, COM7): прошивка 454 КБ
    // проходит за ~9 с, а образ LittleFS 2 МБ обрывается ровно на 15-й
    // секунде — «relay lock set (watchdog)», затем rst cause:2 прямо посреди
    // записи. Это TH_SAFETY_LOOP_TIMEOUT_MS: Ticker реле (board.cpp) видит,
    // что heartbeat не обновлялся 15 с, и делает ESP.restart().
    //
    // Почему heartbeat не обновлялся: на ESP8266 тело multipart разбирает
    // САМО ядро (ESP8266WebServer::_parseMultipartPostByte), то есть loop()
    // не возвращается, пока не придёт весь файл. Приём 2 МБ занимает ~28 с —
    // почти вдвое больше порога. На ESP32 этой ветки нет: загрузку ведёт
    // задача AsyncTCP, а loop() продолжает кормить watchdog.
    //
    // Почему кормить здесь БЕЗОПАСНО: кормление идёт только при активной
    // OTA-блокировке, а она (safety::otaLock) уже держит реле выключенным —
    // safety::locked() запрещает включение в setRelay() при любых условиях.
    // То есть «зависшая петля» в этот момент не может привести к нагреву,
    // ради предотвращения которого watchdog и перезапускает плату.
    //
    // Почему это не отключает защиту: кормление привязано к ПРОГРЕССУ.
    // Если передача встала (клиент пропал, Wi-Fi отвалился), вызовов больше
    // нет, и через те же 15 с watchdog срабатывает как раньше. Семантика
    // сохранена: «нет движения 15 с → рестарт», а не «OTA отключает
    // watchdog».
    if (safety::otaLocked()) port::boardFeedRelayWatchdog();
}

// [BUG-064] ЧИСТЫЙ ОТКАЗ НА ПРИЁМ: ответ клиенту и РАЗРЫВ соединения.
//
// Почему нельзя «просто return». Отказанный на kStart клиент ВСЁ РАВНО
// докачивает тело: ядро читает multipart до конца запроса, и 2 МБ образа FS
// проходят через разбор на куче, которая уже ниже пола. Именно это и уронило
// стенд 14.10 (COM10): «rejected, heap low (free=2384 B)» → Exception 29
// (StoreProhibited) → wdt reset ДО того, как 503 дошёл до браузера, и
// интерфейс показывал «Ошибка сети: Failed to fetch» при полностью честном
// отказе. [AUD-030] называл такой отказ «чистым» — чистым он был только для
// Flash, а для кучи добивка 2 МБ тела была убийственной. Для прошивки
// (443 КБ) добивка выживала, поэтому дефект выглядел как «только FS».
//
// Как обрыв помогает: send() пишет ответ в сокет синхронно, пауза даёт lwIP
// его передать (та же причина, что и delay(1000) перед stop() в
// handleUpdatePost: stop() срывает неотданное), затем клиент закрывается.
// Ядро в _uploadReadByte видит !connected(), выходит из чтения тела с
// «aborted» и доигрывает запрос штатно — без обрыва петли (см. [BUG-054]).
//
// Вызывается ТОЛЬКО из веток kStart ДО otaPrepare(): блокировки реле ещё нет,
// и хвост «update failed» (её снятие) не нужен.
#if !TH_RELIABLE_OTA
static void rejectUpload(port::Response& res, int code, const char* msg) {
    res.send(code, "text/plain", msg);
    delay(500);
    res.clientStop();
    LOG_W("OTA", "upload refused (HTTP %d) - connection closed, body not read",
          code);
}

static void handleUpdatePage() {
    logRequest(g_server.req().uri().c_str());

    // [BUG-003] Даже открытие страницы обновления требует токена:
    // страница ставит блокировку реле, то есть влияет на отопление.
    if (!requireAuth()) return;

    // Статус готовим вручную: собственный экран нужен, чтобы показать
    // русский текст и предупреждение об отключении реле.
    // Палитра страницы повторяет тему основного UI и переключается вместе с
    // ней. Раньше цвета были зашиты тёмными, что работало только пока
    // модальное окно тоже было всегда тёмным: в светлой теме получался
    // тёмный текст на тёмных блоках, то есть ничего не читалось.
    //
    // Переменные на :root здесь использовать нельзя: страницу открывают
    // через innerHTML, её <style> попадает в общий документ и перебил бы
    // тему всего приложения. Поэтому палитра задаётся на собственном
    // классе .ota, а не на корне документа.
    //
    // [P2-1] Раньше страница собиралась в String с reserve(1900): почти
    // 2 КБ кучи, живые весь медленный ответ, при редком но тяжёлом пути
    // (страницу открывают как раз когда хотят сменить прошивку — и часто
    // с телефона, то есть с медленного клиента). Теперь весь HTML лежит
    // в PROGMEM и уходит в сокет тремя кусками прямо из flash: ноль кучи,
    // ноль статики, тот же байт в байт документ.
    static const char OTA_HEAD[] PROGMEM =
        "<!doctype html><html lang=ru><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>Обновление прошивки</title><style>"
        "body{font:16px system-ui;margin:1.2rem;max-width:34rem;"
        "background:#0e1116;color:#e6edf3}"
        ".ota{background:#0e1116;color:#e6edf3;padding:1rem;border-radius:12px}"
        ".ota h1{font-size:1.2rem;margin:0 0 .8rem}"
        ".ota .box{background:#161b22;border:1px solid #2a323d;color:#e6edf3;"
        "border-radius:10px;padding:1rem;margin:1rem 0}"
        ".ota .warn{border-left:4px solid #d29922}"
        ".ota input,.ota button{font:inherit;padding:.5rem;width:100%;"
        "box-sizing:border-box;margin-top:.5rem}"
        ".ota input{background:#0e1116;color:#e6edf3;border:1px solid #2a323d;"
        "border-radius:8px}"
        ".ota button{background:#2b6cb0;color:#fff;border:0;border-radius:8px;"
        "cursor:pointer}"
        ".ota a{color:#6cf}"
        "@media(prefers-color-scheme:light){"
        "body{background:#f4f6f9;color:#1b1f24}"
        ".ota{background:#f4f6f9;color:#1b1f24}"
        ".ota .box{background:#fff;border-color:#d8dee6;color:#1b1f24}"
        ".ota .warn{border-left-color:#b8860b}"
        ".ota input{background:#fff;color:#1b1f24;border-color:#d8dee6}"
        ".ota button{background:#1f5fbf}"
        ".ota a{color:#1f5fbf}}"
        "</style><body><div class=ota><h1>Обновление прошивки</h1>"
        "<div class='box warn'><b>Внимание.</b> Пока открыто окно, реле "
        "отключено принудительно. Закрытие окна снимает блокировку; "
        "после установки прошивки устройство перезагрузится.</div>"
        "<div class='box'>Текущая прошивка: <b>";
    static const char OTA_MID[] PROGMEM = "</b>, устройство: ";
    static const char OTA_TAIL[] PROGMEM =
        "</div>"
        "<div class='box'><form method='POST' action='/api/update' "
        "enctype='multipart/form-data'>"
        "<b>Файл прошивки</b> (.bin или littlefs.bin)"
        "<input type='file' name='firmware' accept='.bin,.bin.gz' required>"
        "<button type='submit'>Установить и перезагрузить</button>"
        "<p class=hint id=otahint>littlefs.bin обновляет только Web UI; "
        ".bin — прошивку. Образ должен быть собран для этой платы.</p></form></div>";
    // [BUG-016] Ссылка «Вернуться к термостату» удалена. В модальном окне
    // она делала обычную навигацию, то есть перезагружала всю страницу
    // ради того же, что уже делает кнопка «Закрыть», и не снимала
    // блокировку реле — то есть выглядела безопасным выходом, оставляя
    // отопление выключенным. Закрыть окно теперь снимает блокировку.

    g_server.res().setContentLengthUnknown();
    g_server.res().send(200, "text/html; charset=utf-8", "");
    g_server.res().sendContent_P(OTA_HEAD);
    g_server.res().sendContent(TH_FIRMWARE_VERSION);
    g_server.res().sendContent_P(OTA_MID);
    g_server.res().sendContent(TH_DEVICE_MODEL);
    g_server.res().sendContent_P(OTA_TAIL);
    // [BUG-059] Сниппет отдаёт форме данные ЭТОЙ платы: платформа и ожидаемый
    // размер FS-образа. UI сверит выбранный файл ещё до отправки и внятно
    // откажет при образе чужой платформы — вместо «ошибки» после минуты
    // передачи двух мегабайт. Имя платформы берётся из порта
    // (sysPlatformName), guard чист.
    // [Шаг 7] data-upload сообщает UI транспорт: raw (голое тело, точный
    // размер файла до записи) или multipart (запасной путь, тот же, что был).
    // Выбор живёт в порту: платформу web.cpp знать не должен.
    char js[192];
    snprintf(js, sizeof(js),
             "<script>(function(){var f=document.querySelector('form');"
             "f.dataset.platform='%s';f.dataset.fssize='%u';"
             "f.dataset.upload='%s';})();</script>",
             port::sysPlatformName(), (unsigned)TH_OTA_FS_MAX_SIZE,
             port::otaRawBodyAvailable() ? "raw" : "multipart");
    g_server.res().sendContent(js);
    g_server.res().sendContent_P("</div></body></html>");
    g_server.res().endChunked();
}

static void handleUpdatePost() {
    const uintptr_t requestId = g_server.req().identity();
    // Post-обработчик может прийти и для отказанного параллельного запроса.
    // Он не владеет Update и не имеет права завершать или разблокировать чужую
    // загрузку.
    if (requestId == 0 || requestId != g_otaOwnerRequest.load()) return;

    logRequest(g_server.req().uri().c_str());

    // [BUG-005] Условие успеха — результат Update.end(), а не отсутствие
    // ошибок в обработчике загрузки. Раньше здесь стояло
    // «bool ok = !Update.hasError();», что проверяло не то: обработчик
    // загрузки мог завершиться успешно, ничего не записав (например,
    // из-за отклонённого размера), и устройство всё равно перезагружалось
    // с сообщением «прошивка установлена».
    //
    // Теперь единственный источник истины — Update.getError()/isFinished(),
    // доступные после завершения записи.
    const bool ok = g_otaActive && !port::otaHasError() && port::otaFinished();

    if (ok) {
        LOG_W("OTA", "update finished, restarting");
        // Страница ответа собирается вручную: send() ждёт одну строку, а
        // макрос F() не допускает запятых внутри аргумента.
        g_server.res().setHeader("Connection", "close");
        g_server.res().setContentLengthUnknown();
        g_server.res().send(200, "text/html; charset=utf-8", "");
        // [A-M7] Клиент мог перестать забирать предыдущие данные. Ждать
        // отправки бессмысленно: устройство всё равно перезагружается, и
        // браузер получит ответ самой страницы. Порог — «не забирает ничего».
        // [BUG-055] Проверка в порте: на ESP32 она всегда true (сокет там
        // не живёт в объекте, availableForWrite мёртвого клиента всегда 0 —
        // именно это навсегда лишало пользователя страницы успеха).
        if (g_server.res().clientWritable()) {
            // Литерал БЕЗ F(): Response::sendContent принимает const char*,
            // а F() даёт тип, существующий только на ESP8266. Плата выигрывает
            // ровно ноль байт: страница уходит один раз, перед перезагрузкой.
            // [BUG-058] Текст зависит от типа образа: у FS после рестарта
            // Web UI приходит уже из нового раздела.
            if (g_otaIsFs) {
                g_server.res().sendContent(
                    "<meta http-equiv=refresh content=10;url=/>"
                    "<h3>Файловая система обновлена. Перезагрузка...</h3>"
                    "<p>Раздел Web UI записан. После перезагрузки интерфейс "
                    "загрузится из нового образа. Блокировка реле снимется "
                    "при старте, отопление вернётся в обычный режим.</p>");
            } else {
                g_server.res().sendContent(
                    "<meta http-equiv=refresh content=8;url=/>"
                    "<h3>Прошивка установлена. Перезагрузка...</h3>"
                    "<p>Устройство перезагружается. Блокировка реле "
                    "снимется при старте, отопление вернётся в "
                    "обычный режим.</p>");
            }
            g_server.res().endChunked();
        } else {
            LOG_W("OTA", "client stalled on result page");
        }
        // Отдаём ответ и перезагружаемся. delay(1000) ПЕРЕД stop() —
        // единственное исключение из правила «без delay», и вот зачем.
        //
        // [BUG-064] Замер 14.10 (COM10): stop() шёл сразу за endChunked(),
        // и на быстром канале (curl с ПК) ответ успевал уйти, а на медленном
        // (телефон, 2.4 ГГц, засыпающая точка) — нет: TCP срывался до
        // доставки 311 байт, браузер показывал «Failed to fetch» при
        // ПОЛНОСТЬЮ УСПЕШНОЙ прошивке, а устройство при этом перезагружалось.
        // Секунда покрывает любой DTIM-интервал засыпающей точки; за это
        // время lwIP успевает передать ответ, и только потом сокет
        // закрывается. Реле всё это время уже принудительно OFF — пауза
        // безопасна для котла.
        // [BUG-056] НА ESP32 ЭТОТ БЛОК ДРУГОЙ: обработчик идёт в задаче
        // AsyncTCP, send() только ставит ответ в очередь, и синхронный
        // sysRestart() из обработчика перезагружал устройство ДО отправки —
        // браузер висел на «Отправка…» навсегда (стенд 06.10: curl HTTP 100,
        // пустое тело). Теперь: сохраняем состояние, затем рестарт через
        // очередь команд — он случится из loop(), когда задача AsyncTCP
        // уже выльет ответ. На ESP8266 порядок прежний: там send синхронный.
        delay(1000);
        g_server.rawClient().stop();
        LOG_I("OTA", "client stopped before restart");

        // На ESP32 сохранение журнала и перезапуск выполняет основной цикл.
        // В обработчике ESP8266 уже выполняется тот же цикл.
        if (port::sysRestartSafeFromHandler()) {
            api().flushForRestart();
            delay(200);
            LOG_I("OTA", "restarting now");
            port::sysRestart();
        } else {
            g_otaRestartPending.store(true);
            LOG_I("OTA", "restart scheduled from loop");
        }
        // [BUG-057] ОБЯЗАТЕЛЬНЫЙ return. Ниже идёт общий хвост «update
        // failed» (снятие блокировки реле + страница ошибки), и без
        // возврата он выполняется И ПОСЛЕ УСПЕХА: на ESP8266 это было
        // незаметно (рестарт в seq 5/5 не возвращал управление), а на ESP32
        // с отложенным рестартом хвост (а) снимал блокировку реле раньше
        // подтверждения пользователя, (б) отправлял ВТОРОЙ ответ, которым
        // AsyncWebServer заменял первый — браузер показывал «Ошибка
        // обновления / No Error» после реально успешной прошивки
        // (стенд 06.10, строки 30-46 журнала).
        return;
    }

    // [BUG-016] При отказе устройство НЕ перезагружается, значит блокировка
    // OTA оставалась бы до перезагрузки питания, а снять её из интерфейса
    // было нечем: страница обновления так и не открылась повторно. Раньше
    // это был прямой путь к «отопление выключено навсегда».
    // При успехе снимать не нужно — ESP.restart() обнуляет флаг в
    // safety::begin().
    const String err = port::otaErrorString();
    port::otaAbort();
    g_otaActive.store(false);
    if (g_otaFsUnmounted.exchange(false)) {
        g_fsMounted = port::fsBegin();
        LOG_W("OTA", "filesystem remount after failed upload: %s",
              g_fsMounted ? "ok" : "failed");
    }
    g_otaFsStarted = false;
    g_otaFsPreflightUsed = 0;
    g_otaIsFs = false;
    g_otaOwnerRequest.store(0);
    g_otaRelayOff = false;
    // Release is serviced by web::loop() after the main loop has had one
    // applyLatch() pass to reconcile the logical relay state with GPIO OFF.
    g_otaUnlockPending.store(true);
    LOG_W("OTA", "relay lock release queued after failed update");

    LOG_E("OTA", "update failed");
    // [BUG-059] Код 500, а не 200: страница отказа с HTTP 200 вводила в
    // обман ЛЮБОГО клиента — браузерный интерфейс показывал «Файловая
    // система принята, устройство перезагружается» при загрузке образа
    // чужой платформы (стенд 06.10 10:34), curl показывал 200 на отказ.
    // С 500 проверка r.ok в интерфейсе сразу видит отказ; текст тела
    // остаётся единственным источником деталей.
    g_server.res().send(500, "text/html; charset=utf-8",
                  String(F("<h3>Ошибка обновления</h3><p>"))
                  + (err.length() ? err : F("загрузка отклонена или прервана"))
                  + F("</p><p>Управление отоплением возвращено в обычный режим."
                      " Прошивка не изменилась.</p>"));
}

// POST /api/update/confirm — снять блокировку реле после прошивки.
// Отдельный маршрут: перезагрузка стирает состояние, и пользователь
// должен явно подтвердить, что готов возобновить отопление.
static void handleUpdateConfirm() {
    if (!requireAuth()) return;          // [BUG-003] снимает защиту реле
    logRequest(g_server.req().uri().c_str());

    // [AUD-009] Пока идёт запись образа, блокировку снимать нельзя: реле
    // вернулось бы под управление регулятора в середине стирания и записи
    // флеша. Раньше обработчик снимал блокировку безусловно, и второй
    // клиент с токеном мог открыть ворота прямо во время прошивки.
    //
    // [AUD-005, ревью] Но оборванная загрузка (закрытая вкладка, потеря
    // линии) до kEnd не доходит, и g_otaActive остаётся истинным до
    // таймаута. Раньше (до 409) пользователь мог снять блокировку сразу, а
    // теперь получил бы отказ — и нагрев остался бы выключенным на минуты.
    // Поэтому зависшая сессия (нет прогресса дольше 5 минут) сначала
    // отменяется; после её очистки блокировка снимается основным loop().
    //
    // [AUD-012, регрессия 20.10.2026] Разность ЗНАКОВАЯ: отметку прогресса
    // обновляет задача AsyncTCP, и между чтением millis() и чтением отметки
    // отметка успевает уехать вперёд на пару миллисекунд. Беззнаковая
    // разность переполнялась и считала это «простоем 4294967294 мс» — то есть
    // и здесь, и в петле, живая загрузка объявлялась зависшей.
    const int32_t idleMs = (int32_t)((uint32_t)millis() - g_otaLastProgressMs.load());
    const bool hasSession = g_otaOwnerRequest.load() != 0;
    const bool stale = hasSession && idleMs > (int32_t)TH_OTA_LOCK_TIMEOUT_MS;
    if (hasSession && !stale) {
        g_server.res().send(409, "application/json",
                            "{\"ok\":false,\"error\":\"update in progress\"}");
        return;
    }
    if (stale) {
        LOG_W("OTA", "confirm: stale session (no progress for %u ms) - releasing lock",
              (unsigned)idleMs);
        port::otaAbort();
        if (g_otaFsUnmounted.exchange(false)) {
            g_fsMounted = port::fsBegin();
            LOG_W("OTA", "filesystem remount after stale upload: %s",
                  g_fsMounted ? "ok" : "failed");
        }
        g_otaOwnerRequest.store(0);
        g_otaFsStarted = false;
        g_otaFsPreflightUsed = 0;
        g_otaIsFs = false;
    }

    g_otaRelayOff = false;
    g_otaActive.store(false);

    // [BUG-002] Снимаем ИМЕННО блокировку OTA в safety.
    //
    // Раньше здесь стоял только safety::rearm(), который снимает
    // watchdog-блокировку, но НЕ OTA-блокировку — той просто не
    // существовало. А rearm() в handleSensorTick и так вызывался каждые
    // 1 секунду при наличии достоверной температуры, то есть блокировка
    // «на время прошивки» слетала сама, и нагрев возобновлялся прямо во
    // время записи во Flash.
    //
    // Снятие блокировки откладывается до основного loop(), чтобы applyLatch()
    // синхронизировал физический и логический выход реле перед повторным ON.
    // The callback may run in AsyncTCP. Let the main loop reconcile the relay
    // before removing the output inhibit.
    g_otaUnlockPending.store(true);

    LOG_W("OTA", "relay control restored by user");
    sendJson("{\"ok\":true,\"relayRestored\":true}");
}
#else
enum class UpdateType : uint8_t { Firmware, Interface, RecoveryFs };

struct VerifiedUpload {
    UpdateType type = UpdateType::Firmware;
    size_t expected = 0;
    size_t received = 0;
    uint8_t prefix[port::kOtaImagePrefix]{};
    uint8_t digest[32]{};
    port::TrialTicket ticket{};
    uint16_t apiMin = 0;
    uint16_t apiMax = 0;
    bool started = false;
    bool ended = false;
    const char* error = nullptr;
};

static VerifiedUpload g_upload;
static port::Sha256 g_uploadHash;
static std::unique_ptr<uint8_t[]> g_recoveryPrefix;
static const char* g_uploadStatus = "idle";
static const char* g_uploadError = "";
static uint32_t g_verifiedRestartAt = 0;
static bool g_verifiedRestart = false;
static uint16_t g_previewFiles = 0;
static constexpr uint16_t kPreviewFiles = (1u << 9) - 1;

static bool parseNumber(const String& text, uint32_t max, uint32_t& result) {
    if (!text.length() || text.length() > 10) return false;
    uint32_t value = 0;
    for (const char* digit = text.c_str(); *digit; ++digit) {
        if (*digit < '0' || *digit > '9') return false;
        const uint32_t next = *digit - '0';
        if (next > max || value > (max - next) / 10) return false;
        value = value * 10 + next;
    }
    result = value;
    return true;
}

static int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + c - 'a';
    if (c >= 'A' && c <= 'F') return 10 + c - 'A';
    return -1;
}

static bool parseDigest(const String& text, uint8_t digest[32]) {
    if (text.length() != 64) return false;
    for (size_t i = 0; i < 32; ++i) {
        const int hi = hexDigit(text[2 * i]);
        const int lo = hexDigit(text[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        digest[i] = (hi << 4) | lo;
    }
    return true;
}

static void otaReply(int status, const char* result) {
    char json[128];
    snprintf(json, sizeof(json), "{\"ok\":%s,\"result\":\"%s\"}", status < 400 ? "true" : "false", result);
    g_server.res().setHeader("Cache-Control", "no-store");
    g_server.res().send(status, "application/json", json);
}

static void closeVerifiedUpload(const char* error, bool reboot) {
    if (g_upload.type == UpdateType::Interface) {
        g_ui.abort();
        measureUiFilesystem();
    } else if (error && g_upload.started) {
        port::otaAbort();
    }
    g_recoveryPrefix.reset();
    if (!reboot && g_otaFsUnmounted.exchange(false)) {
        g_fsMounted = port::fsBegin();
        g_ui.begin(g_fsMounted.load(), uiPlatform());
        measureUiFilesystem();
    }
    if (error) {
        g_uploadStatus = "failed";
        g_uploadError = error;
        LOG_W("OTA", "upload failed: %s (%u/%u bytes)", error,
              (unsigned)g_upload.received, (unsigned)g_upload.expected);
    }
    g_otaOwnerRequest.store(0);
    g_otaActive.store(false);
    if (!reboot && g_otaRelayOff.load()) g_otaUnlockPending.store(true);
}

static void verifiedUploadDisconnected(uintptr_t identity) {
    if (identity != g_otaOwnerRequest.load()) return;
    const port::OtaLock lock(g_updateMutex);
    if (identity == g_otaOwnerRequest.load()) {
        closeVerifiedUpload(g_upload.error ? g_upload.error : "disconnected", false);
    }
}

static bool startVerifiedUpload(UpdateType type, uintptr_t owner) {
    auto& request = g_server.req();
    auto& response = g_server.res();
    if (!requireAuth()) return false;
    if (g_ui.selectionUnknown()) { otaReply(409, g_ui.error()); return false; }
    if (!g_otaAllowed.load() || g_otaOwnerRequest.load() || g_verifiedRestart || g_otaRelayOff.load() || g_ui.trial()) {
        otaReply(409, "ota_busy_or_pending");
        return false;
    }
    const auto total = response.uploadTotalSize();
    if (!owner || !response.uploadSizeExact() || request.header("Content-Type") != "application/octet-stream") {
        otaReply(415, "raw_octet_stream_required");
        return false;
    }
    if (port::sysFreeHeap() < TH_HEAP_LOW_WARN || port::sysMaxFreeBlock() < 8192) {
        otaReply(503, "ota_low_heap");
        return false;
    }
    g_upload = VerifiedUpload{};
    g_upload.type = type;
    g_upload.expected = total;
    if (type == UpdateType::Interface) {
        if (!g_ui.start(total)) { otaReply(400, g_ui.error()); return false; }
    } else {
        uint32_t size = 0;
        const auto other = port::otaOtherImage();
        if (!port::otaLayoutMatches() || request.header("X-OTA-Profile") != TH_TARGET_NAME ||
            request.header("X-OTA-Layout") != String(TH_FLASH_LAYOUT_ID)) {
            otaReply(400, "ota_profile_or_layout");
            return false;
        }
        if (!parseNumber(request.header("X-OTA-Size"), TH_OTA_MAX_SIZE, size) || size != total ||
            !parseDigest(request.header("X-OTA-SHA256"), g_upload.digest) || !g_uploadHash.begin()) {
            otaReply(400, "ota_size_or_sha256");
            return false;
        }
        if (type == UpdateType::Firmware) {
            uint32_t minApi = 0;
            uint32_t maxApi = 0;
            if (size < TH_OTA_MIN_SIZE || size > other.size ||
                !parseNumber(request.header("X-OTA-API-Min"), UINT16_MAX, minApi) || !minApi ||
                !parseNumber(request.header("X-OTA-API-Max"), UINT16_MAX, maxApi) || maxApi < minApi ||
                !g_ui.compatible(minApi, maxApi)) {
                otaReply(400, "ota_size_or_ui_api");
                return false;
            }
            g_upload.ticket.targetAddress = other.address;
            g_upload.apiMin = minApi;
            g_upload.apiMax = maxApi;
            g_upload.ticket.recoveryOnly = !g_ui.identity(g_upload.ticket.uiDigest);
            if (g_upload.ticket.recoveryOnly && request.arg("recovery") != "1") {
                otaReply(409, "ota_recovery_confirmation_required");
                return false;
            }
        } else if (request.arg("erase") != "1" || total != TH_OTA_FS_MAX_SIZE ||
                   g_ui.active().slot != ota::Slot::None || port::staticFileReaders()) {
            otaReply(409, "recovery_requires_unusable_ui_and_confirmation");
            return false;
        } else {
            g_recoveryPrefix.reset(new (std::nothrow) uint8_t[ota::kLittleFsRootPair]);
            if (!g_recoveryPrefix) { otaReply(503, "ota_low_heap"); return false; }
        }
    }

    g_otaOwnerRequest.store(owner);
    request.onDisconnect(verifiedUploadDisconnected);
    g_otaActive.store(true);
    g_uploadStatus = "receiving";
    g_uploadError = "";
    otaUploadProgress();
    return true;
}

static const char* writeVerifiedImage(const uint8_t* bytes, size_t count) {
    if (!g_uploadHash.add(bytes, count)) return "sha256_update";
    if (!g_upload.started) {
        const bool firmware = g_upload.type == UpdateType::Firmware;
        const size_t prefixSize = firmware ? sizeof(g_upload.prefix) : ota::kLittleFsRootPair;
        uint8_t* prefix = firmware ? g_upload.prefix : g_recoveryPrefix.get();
        const size_t room = prefixSize - g_upload.received;
        const size_t take = count < room ? count : room;
        memcpy(prefix + g_upload.received, bytes, take);
        if (take < room) return nullptr;
        if (firmware) {
            if (!port::otaImageHeaderMatches(prefix, prefixSize,
                                             g_upload.apiMin, g_upload.apiMax, g_upload.ticket.build)) {
                return "firmware_header";
            }
        } else {
            if (!ota::littleFsImageMatches(prefix, prefixSize, TH_OTA_FS_MAX_SIZE)) return "littlefs_header";
            if (port::staticFileReaders()) return "ui_stream_open";
        }

        otaPrepare();
        if (g_upload.type == UpdateType::RecoveryFs && g_fsMounted.exchange(false)) {
            LittleFS.end();
            g_otaFsUnmounted.store(true);
        }
        g_upload.started = firmware ? port::otaBeginExact(g_upload.expected) : port::otaBeginFs(g_upload.expected);
        if (!g_upload.started) return "flash_begin";
        if (port::otaWrite(prefix, prefixSize) != prefixSize) return "flash_write";
        g_recoveryPrefix.reset();
        bytes += take;
        count -= take;
    }
    return count == 0 || port::otaWrite(bytes, count) == count ? nullptr : "flash_write";
}

static void verifiedUploadData(UpdateType type) {
    const port::OtaLock lock(g_updateMutex);
    auto& response = g_server.res();
    const uintptr_t identity = g_server.req().identity();
    if (response.uploadStage() == port::UploadStage::kStart) {
        startVerifiedUpload(type, identity);
        return;
    }
    if (!identity || identity != g_otaOwnerRequest.load() || type != g_upload.type || g_upload.error) return;
    if (response.uploadStage() == port::UploadStage::kEnd) {
        g_upload.ended = true;
        return;
    }
    const auto length = response.uploadCurrentSize();
    if (g_upload.ended || response.uploadOffset() != g_upload.received ||
        length > g_upload.expected - g_upload.received) {
        g_upload.error = "upload_length";
        return;
    }
    otaUploadProgress();
    const uint8_t* bytes = response.uploadBuffer();
    if (type == UpdateType::Interface) {
        if (!g_ui.write(bytes, length, !port::staticFileReaders())) g_upload.error = g_ui.error();
    } else {
        g_upload.error = writeVerifiedImage(bytes, length);
    }
    g_upload.received += length;
}

static void verifiedUploadPost() {
    const port::OtaLock lock(g_updateMutex);
    const auto identity = g_server.req().identity();
    if (!identity || identity != g_otaOwnerRequest.load()) {
        otaReply(400, "upload_session_missing");
        return;
    }
    const bool uploadUi = g_upload.type == UpdateType::Interface;
    const char* error = g_upload.error;
    if (!error && (!g_upload.ended || g_upload.received != g_upload.expected)) error = "upload_length";
    if (!error && uploadUi && !g_ui.finish(millis())) error = g_ui.error();
    if (!error && !uploadUi) {
        uint8_t digest[32];
        if (!g_upload.started || port::otaWritten() != g_upload.expected || !g_uploadHash.finish(digest) ||
            memcmp(digest, g_upload.digest, sizeof(digest))) {
            error = "upload_sha256";
        } else if (g_upload.type == UpdateType::Firmware && !port::otaSaveTrialTicket(g_upload.ticket)) {
            error = "ota_trial_record";
        } else if (!port::otaEnd() || port::otaHasError() || !port::otaFinished()) {
            error = "flash_finalize";
        }
    }
    if (error) {
        closeVerifiedUpload(error, false);
        otaReply(422, error);
        return;
    }
    const bool reboot = !uploadUi;
    g_uploadStatus = uploadUi ? "ui_trial" : "written";
    if (uploadUi) g_previewFiles = 0;
    closeVerifiedUpload(nullptr, reboot);
    if (reboot) {
        g_verifiedRestartAt = millis() + 1000;
        g_verifiedRestart = true;
    }
    LOG_I("OTA", "%s (%u bytes)", g_uploadStatus, (unsigned)g_upload.received);
    otaReply(202, g_uploadStatus);
}

static void handleUiSelect(bool commit, bool cancel = false) {
    if (!requireAuth()) return;
    const port::OtaLock lock(g_updateMutex);
    if (g_ui.selectionUnknown()) { otaReply(409, g_ui.error()); return; }
    if (!g_otaAllowed.load() || g_otaOwnerRequest.load() || g_verifiedRestart) {
        otaReply(409, "ota_busy_or_pending");
        return;
    }
    const String id = g_server.req().arg("release");
    if (!id.length() || id.length() >= ota::kReleaseSize) { otaReply(400, "ui_release"); return; }
    if (commit && (g_server.req().header("X-UI-Checked") != id || g_previewFiles != kPreviewFiles)) {
        otaReply(400, "ui_check_required");
        return;
    }
    g_ui.expire(millis());
    const bool ok = cancel ? g_ui.cancelTrial(id.c_str()) :
                    commit ? g_ui.commit(id.c_str(), millis()) : g_ui.select(id.c_str());
    if (ok) {
        g_uploadStatus = cancel ? "idle" : commit ? "ui_committed" : "ui_selected";
        g_uploadError = "";
    }
    LOG_I("OTA", "UI %s release %s: %s", cancel ? "cancel" : commit ? "confirm" : "select", id.c_str(), g_ui.error());
    otaReply(ok ? 200 : 409, g_ui.error());
}

// Run on the probe task after a successful local HEAD /recovery. Never hash
// files or erase blocks on the regulator loop or during a trial boot.
static void migrateUiAfterProbe() {
    const port::OtaLock lock(g_updateMutex);
    if (!g_otaAllowed.load() || g_otaOwnerRequest.load() || g_verifiedRestart ||
        !g_fsMounted.load() || port::staticFileReaders() || !g_ui.needsMigration()) return;
    const bool ok = g_ui.retireLegacy();
    measureUiFilesystem();
    LOG_I("OTA", "legacy UI migration: %s", ok ? "complete" : "deferred");
}

static void handleRecoveryPage() {
    g_server.res().setHeader("Cache-Control", "no-store");
    g_server.res().sendStaticHtml(kRecoveryPage, sizeof(kRecoveryPage) - 1);
}

static void handleOtaStatus() {
    const port::OtaLock lock(g_updateMutex);
    g_ui.expire(millis());
    const auto running = port::otaRunningImage();
    const auto other = port::otaOtherImage();
    const auto active = g_ui.active();
    const auto candidate = g_ui.candidate();
    const bool mounted = g_fsMounted.load();
    const auto total = mounted ? g_uiTotalBytes : 0;
    const auto used = mounted ? g_uiUsedBytes : 0;
    const bool rolledBack = other.build[0] && (!strcmp(other.state, "aborted") || !strcmp(other.state, "invalid"));
    char available[256] = "";
    size_t written = 0;
    for (const auto slot : {ota::Slot::A, ota::Slot::B, ota::Slot::Legacy}) {
        const auto release = g_ui.selectable(slot);
        if (release.slot == ota::Slot::None || release.slot == candidate.slot || release.slot == active.slot) continue;
        written += snprintf(available + written, sizeof(available) - written,
                            "%s{\"id\":\"%s\",\"directory\":\"%s\"}", written ? "," : "",
                            release.id, ota::UiStore::directory(slot));
    }
    char output[1536];
    snprintf(output, sizeof(output),
             "{\"firmware\":\"%s\",\"profile\":\"%s\",\"layout\":%u,\"api\":%u,"
             "\"resetReason\":\"%s\",\"phase\":\"%s\",\"rollback\":\"%s\","
             "\"running\":{\"build\":\"%s\",\"address\":%u,\"size\":%u,\"state\":\"%s\"},"
             "\"target\":{\"build\":\"%s\",\"address\":%u,\"size\":%u,\"state\":\"%s\"},"
             "\"otaMax\":%u,\"minHeap\":%u,\"maxLoopGapMs\":%u,\"bootExitMs\":%u,"
             "\"filesystem\":{\"mounted\":%s,\"total\":%u,\"used\":%u},"
             "\"progress\":{\"received\":%u,\"expected\":%u},"
             "\"stage\":\"%s\",\"error\":\"%s\",\"canUpdate\":%s,\"relayLocked\":%s,"
             "\"active\":{\"id\":\"%s\",\"directory\":\"%s\"},"
             "\"candidate\":{\"id\":\"%s\",\"directory\":\"%s\"},\"available\":[%s],\"trialMs\":%u}",
             TH_FIRMWARE_VERSION, TH_TARGET_NAME, (unsigned)TH_FLASH_LAYOUT_ID, (unsigned)ota::kHttpApi,
             port::sysResetReason(), g_trialStatus.load(), rolledBack ? "rolled_back" : "unknown",
             running.build, (unsigned)running.address, (unsigned)running.size, running.state,
             other.build, (unsigned)other.address, (unsigned)other.size, other.state,
             (unsigned)TH_OTA_MAX_SIZE, (unsigned)g_trialMinHeap.load(),
             (unsigned)g_trialMaxGap.load(), (unsigned)g_trialBootExit.load(),
             mounted ? "true" : "false", (unsigned)total, (unsigned)used,
             (unsigned)g_upload.received, (unsigned)g_upload.expected, g_uploadStatus,
             g_ui.selectionUnknown() ? g_ui.error() : *g_uploadError ? g_uploadError : g_upload.error ? g_upload.error :
             (strcmp(g_ui.error(), "ui_trial_expired") == 0 ? g_ui.error() : ""),
             g_otaAllowed.load() && !g_otaOwnerRequest.load() && !g_verifiedRestart &&
                 !g_ui.selectionUnknown() && !g_otaRelayOff.load() ? "true" : "false",
             safety::otaLocked() ? "true" : "false", active.id, ota::UiStore::directory(active.slot),
             candidate.id, ota::UiStore::directory(candidate.slot), available, (unsigned)g_ui.trialRemaining(millis()));
    g_server.res().setHeader("Cache-Control", "no-store");
    sendJson(output);
}
#endif

// --- GET /api/export — выгрузка настроек и статистики в JSON
//
// Файл скачивается браузером целиком: это самый надёжный способ забрать
// данные перед factory reset или для архива.
//
// [AUD-03] Раньше документ писался пятнадцатью отдельными вызовами
// writeChunked() подряд, по 60-600 байт каждый, не отдавая петлю управления.
// На клиенте, который не успевает забирать, это до 15 * 5 с = 75 с
// блокировки петли — то есть watchdog срабатывал на ЛЮБОЙ выгрузке отчёта по
// медленной сети и гасил отопление. Теперь обработчик только начинает поток,
// а выдача идёт шагами из web::loop() с бюджетом на проход.
//
// Формат документа не менялся ни на байт: тем же пользуются уже сохранённые
// выгрузки и внешние скрипты разбора.
static void handleExport() {
    logRequest(g_server.req().uri().c_str());

    // [AUD-004, ревью] Пока идёт другой поток, состояние потока не трогаем.
    if (refuseIfStreamBusy()) return;

    // Снимок и настройки берутся ОДИН раз и живут в g_stream до конца
    // выгрузки. Иначе поля менялись бы посреди документа и он вышел бы
    // внутренне противоречивым: например, relay = true при uptime, взятом
    // уже после следующего переключения.
    //
    // Заголовки пишутся вручную: режим ядра здесь использовать нельзя, см.
    // разбор у streamRespondHead(). Ни sendHeader(), ни send(),
    // ни setContentLength() в этом пути не вызываются — иначе ядро
    // завершит chunked-поток сразу после обработчика (именно это и ломало
    // выгрузку на первой версии: клиент получал пустое тело).
    strncpy(g_stream.path, "export", sizeof(g_stream.path) - 1);
    const StreamHeaders hdr = {nullptr, nullptr,
                               "attachment; filename=thermostat-export.json", false, 0};
    streamRespondHead(STREAM_EXPORT, "application/json; charset=utf-8", hdr, "");
    api().snapshot(g_stream.snap);
    g_stream.set = settings().get();
    // Отдачу продолжает web::loop() — см. handleGraph().
}

// --- POST /api/reboot ---
static void handleReboot() {
    // [BUG-003] Перезапуск доступен только с токеном: без него любой клиент
    // локальной сети мог бы перезагрузить устройство и на время вывести
    // отопление из-под управления (а при разряженных настройках — оставить
    // реле в состоянии, которое после сброса не восстановится само).
    if (!requireAuth()) return;
    logRequest(g_server.req().uri().c_str());
    // Через очередь: на ESP32 обработчик идёт в задаче AsyncTCP, а
    // requestReboot() перезагружает устройство и обязан выполняться из loop().
    // Ответ клиенту не меняется - он и раньше обещал «pending».
    if (!postCommand(Command{Cmd::kReboot, 0})) {
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"queue busy\"}");
        return;
    }
    g_server.res().send(202, "application/json", "{\"ok\":true,\"action\":\"reboot\",\"pending\":true}");
}

// --- POST /api/ap/enable ---
//
// Кнопка «Изменить сеть». Поднимает точку доступа даже при живом
// подключении к роутеру.
//
// Зачем: карточка «Сеть Wi-Fi» скрыта, когда пользователь зашёл через
// роутер, а точка доступа в этом случае погашена. Без этого маршрута
// настроить сеть было бы нечем — простая перезагрузка не помогает, потому
// что устройство успешно подключается при старте и гасит точку снова.
static void handleApEnable() {
    if (!requireAuth()) return;
    logRequest(g_server.req().uri().c_str());

    // Реквизиты точки доступа вычисляются ЗДЕСЬ, в обработчике, а не в
    // serviceCommands(): клиент обязан получить SSID и пароль в этом ответе,
    // иначе к точке доступа не подключиться. Вычисление чистое, побочных
    // эффектов не имеет, поэтому из сетевого обработчика безопасно.
    // Сам подъём - уже через очередь.
    computeApCredentials();
    // [AUD-012, ревью] Без пароля точку доступа поднимать нельзя: пустой
    // пароль — это открытая сеть. Секрет к этому моменту обычно готов, но
    // если нет — отвечаем честно, а не поднимаем точку без пароля.
    if (!g_apPassword[0]) {
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"secret not ready\"}");
        return;
    }
    if (!postCommand(Command{Cmd::kApEnable, 0})) {
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"queue busy\"}");
        return;
    }

    // Показываем адрес и пароль: без них к точке доступа не подключиться.
    // [A-L6] Раньше здесь стояло j.add(g_apSsid) — значение передавалось
    // ФОРМАТНОЙ СТРОКОЙ, то есть любой «%» в значении исказил ответ, а
    // кавычки и обратные слэши не экранировались. Собираем через str(),
    // который экранирует всё корректно.
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"ok\":true,\"apActive\":");
    // apActive теперь всегда true, и это НЕ упрощение ответа, а его уточнение:
    // команда поставлена в очередь, то есть подъём гарантированно произойдёт
    // на следующем проходе loop(). Раньше здесь читалось g_apActive, и на ПЕРВОМ
    // вызове — до переноса — это было осмысленно только потому, что подъём
    // делался прямо здесь же. Теперь читать было бы нельзя: точка доступа ещё
    // не поднята, и интерфейс показал бы «точка доступа выключена» сразу после
    // успешного запроса на её включение.
    j.raw("true");
    j.add(",\"apSsid\":");
    j.str(g_apSsid);
    j.add(",\"apIp\":");
    j.str("192.168.4.1");
    // SSID и пароль печатаются в Serial. Здесь отдаём то же самое: к этому
    // моменту клиент уже предъявил токен, то есть это его собственное
    // устройство, а посторонний клиент токен не предъявил бы.
    j.add(",\"apPassword\":");
    j.str(g_apPassword);
    j.add("}");
    sendJson(j.c_str());
}

// --- POST /api/factory-reset ---
static void handleFactoryReset() {
    // [BUG-003] Стирает NVS вместе с ром-адресами
    // датчиков и токеном аутентификации, поэтому
    // запрос требует и сам токен.
    if (!requireAuth()) return;
    logRequest(g_server.req().uri().c_str());
    // Через очередь по той же причине, что и reboot: сброс стирает NVS и
    // перезагружает устройство, то есть обязан выполняться из loop().
    if (!postCommand(Command{Cmd::kFactoryReset, 0})) {
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"queue busy\"}");
        return;
    }
    g_server.res().send(202, "application/json", "{\"ok\":true,\"action\":\"factory-reset\",\"pending\":true}");
}

// --- Отдача файла из LittleFS блоками (без полного чтения в ОЗУ) ---

// [BUG-013] Буфер чтения держим в статической памяти, а не на стеке.
//
// Раньше здесь стояло uint8_t buf[1400] внутри функции. При документированном
// в самом проекте бюджете стека ~1.5 КБ (storage.h) это почти весь стек
// в самом глубоком месте вызова: loop() -> handleClient() -> handleRequest()
// -> обработчик маршрута -> serveFile(). Тот же класс дефекта в 70ea6c3 уже
// правили для GraphPage (192 байта) — и здесь оставили.
//
// [AUD-03] Отдельный буфер чтения больше не нужен: файл отдаётся потоком
// через общий накопитель g_txBuf, который тоже статический. Место в DRAM
// освободилось, а вместе с ним исчезла возможность двух разных путей
// отдачи файла — раньше они расходились по таймауту записи.

/** Начать потоковую отдачу файла через ручной движок (только ESP8266).
 *
 *  Вынесено отдельно от serveFile(), потому что к нему есть доступ из порта:
 *  sendStaticFile() вызывает его через указатель на функцию. Так web.cpp
 *  обходится без #if по платформе, а знание о том, чей это движок, остаётся
 *  в порту.
 *
 *  Файл уже открыт вызывающим: переоткрывать его на каждом проходе петли
 *  означало бы заново читать заголовок. */
#if !TH_RELIABLE_OTA
static bool beginFileStream(const char* realPath, size_t size,
                            const char* contentType) {
    const char* cachePolicy = g_server.req().hasArg("v")
        ? "public, max-age=31536000, immutable"
        : "no-store, no-cache, must-revalidate, max-age=0";
    const bool gzip = (realPath && strlen(realPath) > 3 &&
                       strcmp(realPath + strlen(realPath) - 3, ".gz") == 0);
#if TH_HTTP_STREAM_DIAG
    // РУЧКА СТЕНДА, снять вместе с TH_HTTP_STREAM_DIAG. Позволяет менять
    // задержку перед записью без пересборки прошивки на каждом шаге розыска
    // падения под медленным клиентом. Значение НИЧЕГО не меняет в устройстве
    // как таковом: ни NVS, ни настроек, ни поведения — только на время работы
    // стенда. Значение 0 возвращает умолчание из config.h.
    //
    // atoi, а не strtoul с проверкой: это отладочная ручка, и её нельзя
    // спутать с пользовательской настройкой, потому что в сборке без
    // TH_HTTP_STREAM_DIAG её просто не существует.
    if (g_server.req().hasArg("txdelay")) {
        port::setStreamWriteDelayUs(
            (uint32_t)atoi(g_server.req().arg("txdelay").c_str()));
    }
#endif

    // [AUD-004, ревью] Пока идёт другой поток, состояние потока не трогаем.
    if (refuseIfStreamBusy()) return false;

    strncpy(g_stream.path, realPath, sizeof(g_stream.path) - 1);
    g_stream.path[sizeof(g_stream.path) - 1] = '\0';

    // [AUD-08 14.10] Файл открывается ДО заголовков, а не после. Заголовки
    // уходят с Content-Length, и если повторный open после них провалится,
    // тело не допишется: клиент получит 200 с усечённым файлом, и браузер не
    // отличит это от битой копии (тот же класс, что отказ404 против обрыва
    // mid-body при [BUG-064]). Теперь сбой открытия — это ответ ДО заголовков:
    // 503 лечится повтором, как и отказ по куче в streamRespondHead().
    g_stream.file = LittleFS.open(realPath, "r");
    if (!g_stream.file || g_stream.file.size() == 0) {
        if (g_stream.file) g_stream.file.close();
        LOG_W("HTTP", "ui stream: %s reopen failed, refusing before headers",
              realPath);
        g_server.res().send(503, "application/json",
                            "{\"ok\":false,\"error\":\"device busy, retry\"}");
        return false;
    }

    const StreamHeaders hdr = {cachePolicy, gzip ? "gzip" : nullptr, nullptr,
                               !g_server.req().hasArg("v"), (size_t)size};
    // Тип содержимого — ИМЕННО ТОТ, который выбрал вызывающий (/style.css →
    // text/css и так далее). Раньше здесь стоял «text/html; charset=utf-8» для
    // любого файла, потому что движок потока пишет заголовки ответа сам, мимо
    // ядра сервера, и тип просто никто не передавал. Браузер отвергает таблицу
    // стилей с чужим типом: страница приходила текстом без оформления, а
    // classic-скрипт с тем же типом выполнялся, и живые данные обновлялись —
    // то есть поломка выглядела как «панель работает, но выглядит не так».
    if (!streamRespondHead(STREAM_FILE,
                           contentType ? contentType : "application/octet-stream",
                           hdr, "")) {
        // Заголовки не ушли (например, отказ по куче — там уже отправлен 503):
        // открытый выше файл надо закрыть, иначе дескриптор течёт на каждую
        // отведённую попытку.
        g_stream.file.close();
        return false;
    }
    g_stream.remain = (uint32_t)size;
    // ВРЕМЕННО (розыск Exception 29): водяной знак кучи отсчитывается на
    // ОДНУ передачу, иначе в нём смешались бы все предыдущие.
    port::crashDiagHeapReset();
#if TH_HTTP_STREAM_DIAG
    // Счётчики отсчётываются на ОДИН файл. Без сброса к моменту чтения
    // /api/status в них смешались бы все предыдущие отдачи за сессию, и
    // «errMemSuspect > 0» нельзя было бы связать с конкретным файлом.
    port::resetStreamDiag();
#endif
    return true;
}

static void serveFile(const char* path, const char* contentType) {
    // --- gzip-вариант файла ---
    //
    // Pre-build скрипт scripts/gzip_data.py кладёт рядом с каждым файлом UI
    // его сжатую копию (app.js.gz и т.п.). app.js — 97 КБ в обычном виде и
    // ~26 КБ в gzip: на канале 2.4 ГГц с окном отправки ~1 КБ это разница
    // между «страница грузится раза с двадцатого» и «грузится всегда».
    // Отдаём сжатый вариант только клиенту, который объявил gzip в
    // Accept-Encoding (заголовок собирается в prepareRequestHeaders()).
    char realPath[32];
    strncpy(realPath, path, sizeof(realPath) - 1);
    realPath[sizeof(realPath) - 1] = '\0';

    bool gzip = false;
    if (g_server.req().hasHeader("Accept-Encoding") &&
        strstr(g_server.req().header("Accept-Encoding").c_str(), "gzip")) {
        char gzPath[36];
        snprintf(gzPath, sizeof(gzPath), "%s.gz", path);
        if (LittleFS.exists(gzPath)) {
            strncpy(realPath, gzPath, sizeof(realPath) - 1);
            realPath[sizeof(realPath) - 1] = '\0';
            gzip = true;
        }
    }

    File f = LittleFS.open(realPath, "r");
    if (!f || f.size() == 0) {
        if (f) f.close();
        // Статика нигде не логируется, и потому её отказ невидим: страница
        // приходит текстом без стилей, а в журнале нет ни слова. Строка с
        // выбранным путём и размером — единственное, что отличает «файла нет
        // в образе» от «ядро не смогло отдать».
        LOG_W("HTTP", "ui: %s -> %s NOT FOUND", path, realPath);
        g_server.res().send(404, "text/plain", "not found");
        return;
    }
    LOG_I("HTTP", "ui: %s -> %s, %u B%s", path, realPath,
          (unsigned)f.size(), gzip ? " gzip" : "");

    // --- политика кэша ---
    //
    // index.html ссылается на статику по ВЕРСИОННЫМ URL (app.js?v=...,
    // style.css?v=...). Для таких запросов отдаём долгий кэш: повторная
    // загрузка страницы скачивает только сам index.html (~5 КБ в gzip),
    // а не все ~134 КБ UI. Это снимает исходную проблему «интерфейс
    // загружается с 20-го рефреша по 2.4 ГГц»: длинная передача через
    // крошечное окно TCP ESP8266 была уязвима к каждой потере пакета.
    //
    // ИНВАРИАНТ: при ЛЮБОМ изменении файлов в data/ номер версии в ?v=
    // в index.html ОБЯЗАТЕЛЬНО поднимается, иначе браузер продолжит
    // отдавать старую копию из кэша, и правки будут выглядеть как
    // «ничего не изменилось» (та самая ловушка, ради которой здесь
    // когда-то стоял no-store).
    //
    // Запросы БЕЗ ?v= (прямой набор /app.js, старые закладки) по-прежнему
    // получают no-store — кэшировать нельзя то, чья свежесть не контролируется.
    //
    // [AUD-03] Заголовки НЕ идут через sendHeader(): ответ потока пишется
    // мимо ядра сервера, а sendHeader() копит их в общий буфер _responseHeaders,
    // который ядро подставило бы в СЛЕДУЮЩИЙ ответ. Для /api/status такое
    // выглядело бы как «у /app.js вдруг появился Content-Encoding».
    const char* cachePolicy = g_server.req().hasArg("v")
        ? "public, max-age=31536000, immutable"
        : "no-store, no-cache, must-revalidate, max-age=0";

    // Отдача файла платформенная, а решение «что отдавать» — здесь: путь уже
    // выбран с учётом gzip, политика кэша вычислена. На ESP8266 дальше работает
    // ручной движок потока (файл остаётся открытым между проходами петли), на
    // ESP32 файл отдаёт сам сетевой стек. Различие спрятано в порту, и #if здесь
    // не нужен: beginFileStream просто не вызывается на ESP32.
    //
    // [AUD-03] Именно из-за неблокирующей отдачи медленный клиент не может
    // погасить отопление: петля продолжает крутить тики регулятора и watchdog,
    // пока файл уходит порциями.
    const bool sent = port::sendStaticFile(
        realPath, contentType,
        gzip ? "gzip" : nullptr,
        cachePolicy, !g_server.req().hasArg("v"),
        &beginFileStream);
    if (!sent && f) f.close();
}

#else
static bool acceptsGzip() {
    String header = g_server.req().header("Accept-Encoding");
    header.toLowerCase();
    int start = 0;
    while (start < static_cast<int>(header.length())) {
        int end = header.indexOf(',', start);
        if (end < 0) end = header.length();
        String item = header.substring(start, end);
        item.trim();
        const int delimiter = item.indexOf(';');
        String coding = delimiter < 0 ? item : item.substring(0, delimiter);
        coding.trim();
        if (coding == "gzip") {
            if (delimiter < 0) return true;
            String quality = item.substring(delimiter + 1);
            quality.trim();
            return quality.startsWith("q=") && quality.substring(2).toFloat() > 0;
        }
        start = end + 1;
    }
    return false;
}

static void serveReliableUi(const char* path, const char* contentType) {
    const port::OtaLock lock(g_updateMutex);
    g_ui.expire(millis());
    const bool html = !strcmp(path, "/index.html");
    const String trial = g_server.req().arg("trial");
    const String assetRelease = g_server.req().arg("ui");
    auto active = g_ui.active();
    ota::UiRelease release = active;
    if (html) {
        release = g_ui.page(trial.c_str());
    } else if (assetRelease.length()) {
        release = g_ui.assets(assetRelease.c_str());
    } else {
        const auto legacy = g_ui.legacy();
        const String version = g_server.req().arg("v");
        if ((!version.length() && active.slot == ota::Slot::Legacy) || version == legacy.id ||
            (version == "1" && !strcmp(path, "/favicon.ico"))) {
            release = legacy;
        } else {
            release = {ota::Slot::None, {}};
        }
    }
    if (!g_fsMounted.load() || release.slot == ota::Slot::None) {
        if (html && !trial.length()) { handleRecoveryPage(); return; }
        g_server.res().setHeader("Cache-Control", "no-store");
        g_server.res().send(410, "text/plain; charset=utf-8", "Версия интерфейса недоступна. Перезагрузите страницу.");
        return;
    }
    const bool icon = !strcmp(path, "/favicon.ico") || !strcmp(path, "/favicon.svg");
    const bool gzip = !icon && acceptsGzip();
    if (!icon && !gzip && release.slot != ota::Slot::Legacy) {
        g_server.res().setHeader("Cache-Control", "no-store");
        g_server.res().setHeader("Vary", "Accept-Encoding");
        g_server.res().setHeader("Location", "/recovery");
        g_server.res().send(303, "text/plain; charset=utf-8", "Для этого интерфейса нужна поддержка gzip.");
        return;
    }
    char file[36];
    snprintf(file, sizeof(file), "%s%s%s", ota::UiStore::directory(release.slot), path, gzip ? ".gz" : "");
    const bool candidateFile = release.slot == g_ui.candidate().slot;
    const bool immutable = !html && !candidateFile && (assetRelease.length() || g_server.req().hasArg("v"));
    const char* policy = html && candidateFile ?
        "sandbox allow-scripts; connect-src 'none'; form-action 'none'; object-src 'none'; base-uri 'none'" : nullptr;
    if (!port::sendStaticFile(file, contentType, gzip ? "gzip" : nullptr,
                              immutable ? "public, max-age=31536000, immutable" : "no-store",
                              !immutable, nullptr, policy)) {
        LOG_W("UI", "unable to read %s", file);
        g_server.res().setHeader("Cache-Control", "no-store");
        g_server.res().send(503, "text/html; charset=utf-8", "Интерфейс недоступен. <a href=/recovery>Восстановление</a>");
    } else if (candidateFile && gzip && g_server.req().method() == port::Method::kGet) {
        const char* name = strrchr(file, '/') + 1;
        for (size_t i = 0; i < 9; ++i) {
            if (!strcmp(name, ota::kUiFiles[i])) {
                g_previewFiles |= 1u << i;
                break;
            }
        }
    }
}
#endif


// Разрешённые к сбору заголовки запроса.
//
// ВАЖНО: ESP8266WebServer разбирает ТОЛЬКО те заголовки, которые перечислены
// здесь. Без collectHeaders() счётчик _headerKeysCount остаётся 0, и
// hasHeader() всегда возвращает false. Последствия были тяжёлыми:
//   * X-Auth-Token не доходил до авторизации, поэтому ЛЮБОЙ токен
//     отвергался с HTTP 401 — включить отопление через интерфейс было
//     невозможно;
//   * Origin и Host тоже не читались, csrfOk() получал два nullptr и
//     возвращал true, то есть CSRF-защита молча не работала.
//
// Вызывается при каждом пересоздании сервера.
static void ensureServers() {
    const uint8_t mode = (uint8_t)WiFi.getMode();
    if (mode == g_serverMode) return;

    // [AUD-03] Смена режима Wi-Fi пересоздаёт сервер, то есть и сокет.
    // Продолжать писать в старый бессмысленно — файл пришлось бы читать
    // заново, а клиент всё равно получил бы оборванный ответ. Оборванный
    // ответ браузер распознаёт по оборванному chunked-потоку и попробует
    // перезагрузить файл сам.
    if (g_stream.kind != STREAM_NONE) {
        g_stream.file.close();
        g_stream.kind = STREAM_NONE;
        txReset();
    }

    // Именно restartServers(), а не голый stop(): прежний вариант ОСТАНАВЛИВАЛ
    // сервер и забывал его поднять. Любая смена режима Wi-Fi, прошедшая не
    // через stopApFallback(), то есть есть, закрывала порт 80 НАВСЕГДА —
    // begin() не вызывался, и поднять сервер было уже нечем. На стенде это
    // выглядело как «устройство подключилось к сети, а страница не
    // открывается», при живом пинге.
    restartServers();

    LOG_W("HTTP", "servers restarted for WiFi mode 0x%02X", (unsigned)mode);
}

// ===========================================================================
//  Инициализация
// ===========================================================================
bool begin() {
    // ВРЕМЕННО (розыск Exception 29): перехват настоящего exception frame.
    // Ставится первым, чтобы падение в любом последующем коде — включая
    // инициализацию сети — уже попало в ловушку.
    port::installCrashDiag();

    // [BUG-067] Разрыв клиента посреди chunked-ответа обязан освободить
    // поток. На ESP8266 обратный вызов не приходит (поток ведёт петля и сама
    // видит пропажу сокета), на ESP32 без него слот остаётся занятым навсегда.
    port::setChunkedStreamClosedHandler(streamClientGone);

    // --- файловая система с Web UI ---
    // Монтирование - через шов: на ESP8266 аргументов нет, на ESP32 ядру нужна
    // метка раздела, иначе ищется "spiffs" и файловая система не находится.
    // Подробности и история дефекта - в src/port/fs.h.
    g_fsMounted = port::fsBegin();
#if TH_RELIABLE_OTA
    g_ui.begin(g_fsMounted.load(), uiPlatform());
    measureUiFilesystem();
    const auto release = g_ui.active();
    LOG_I("UI", "directory=%s release=%s mounted=%u", ota::UiStore::directory(release.slot), release.id,
          (unsigned)g_fsMounted.load());
#else
    if (g_fsMounted) {
        LOG_I("FS", "LittleFS mounted");
        if (!LittleFS.exists("/index.html")) {
            LOG_W("FS", "/index.html missing - upload with: pio run -t uploadfs");
        }
    } else {
        LOG_E("FS", "LittleFS mount failed - Web UI unavailable");
    }
#endif

    // Сервер поднимается ПОСЛЕ регистрации маршрутов и ПОСЛЕ настройки Wi-Fi:
    // на ESP8266 порядок безразличен, на ESP32 AsyncWebServer.begin() вызывает
    // lwIP, который ещё не инициализирован, и устройство уходит в цикл
    // перезагрузки. Подробности — в Server::begin() и в Server::on().

    // --- Web UI ---
    //
    // ВАЖНО: НЕ используем serveStatic("/", LittleFS, "/")!
    // Он создаёт StaticDirectoryRequestHandler, у которого
    // canHandle() == requestUri.startsWith("/"), то есть он перехватывает
    // ВСЕ пути, включая /api/*. Зарегистрированный раньше маршрутов API,
    // он отдавал для них 404, а index.html/css/js отдавал нормально —
    // страница выглядела рабочей, но ни один API-запрос не проходил.
    //
    // Поэтому отдаём файлы UI по ЯВНОМУ белому списку путей. Это надёжнее:
    //   * маршруты API не могут быть перекрыты никогда;
    //   * наружу не торчит ничего, кроме файлов интерфейса.
#if TH_RELIABLE_OTA
    {
        g_server.on("/recovery", port::Method::kGet, handleRecoveryPage);
        g_server.on("/", port::Method::kGet, []() { serveReliableUi("/index.html", "text/html; charset=utf-8"); });
        g_server.on("/index.html", port::Method::kGet, []() { serveReliableUi("/index.html", "text/html; charset=utf-8"); });
        g_server.on("/style.css", port::Method::kGet, []() { serveReliableUi("/style.css", "text/css; charset=utf-8"); });
        g_server.on("/app.js", port::Method::kGet, []() { serveReliableUi("/app.js", "application/javascript; charset=utf-8"); });
        g_server.on("/favicon.ico", port::Method::kGet, []() { serveReliableUi("/favicon.ico", "image/x-icon"); });
        g_server.on("/favicon.svg", port::Method::kGet, []() { serveReliableUi("/favicon.svg", "image/svg+xml"); });
        g_server.on("/climate.js", port::Method::kGet, []() { serveReliableUi("/climate.js", "application/javascript; charset=utf-8"); });
        g_server.on("/graph.js", port::Method::kGet, []() { serveReliableUi("/graph.js", "application/javascript; charset=utf-8"); });
        g_server.on("/history.js", port::Method::kGet, []() { serveReliableUi("/history.js", "application/javascript; charset=utf-8"); });
        g_server.on("/schedule.js", port::Method::kGet, []() { serveReliableUi("/schedule.js", "application/javascript; charset=utf-8"); });
        g_server.on("/sensors.js", port::Method::kGet, []() { serveReliableUi("/sensors.js", "application/javascript; charset=utf-8"); });
        g_server.on("/system.js", port::Method::kGet, []() { serveReliableUi("/system.js", "application/javascript; charset=utf-8"); });
    }
#else
    if (g_fsMounted) {
        g_server.on("/", port::Method::kGet, []() { serveFile("/index.html", "text/html; charset=utf-8"); });
        g_server.on("/index.html", port::Method::kGet, []() { serveFile("/index.html", "text/html; charset=utf-8"); });
        g_server.on("/style.css", port::Method::kGet, []() { serveFile("/style.css",  "text/css; charset=utf-8"); });
        g_server.on("/app.js", port::Method::kGet, []() { serveFile("/app.js",     "application/javascript; charset=utf-8"); });
        // Страницы-модули грузятся лениво (динамический <script> с ?v=).
        // Явные маршруты: serveStatic("/") перехватил бы /api/*.
        //
        // [L-03] ПОРОЙ pages.js. Все шесть модулей лежат в одном файле
        // (data/pages.js, собирается из climate.js…system.js), и интерфейс
        // запрашивает только его. Причина в платформе, а не в стиле: lwIP на
        // ESP8266 держит 1 принятое + 5 ожидающих SYN'ов на порт, а браузер
        // при открытии раздела делает до девяти одновременных запросов
        // (/, style.css, app.js, модуль, следом /api/*). Всё, что за шестым,
        // в порт не доходит вовсе — SYN не получает ответа, браузер бросает
        // соединение, и раздел остаётся нерабочим. Одним файлом файлы
        // запрашиваются одним соединением.
        //
        // Отдельные модули существуют РОВНО на одной платформе каждая: на
        // ESP8266 (data/) их нет — UI грузит единый /pages.js; на ESP32/C3
        // (data32/) нет /pages.js — модули грузятся лениво отдельными <script>.
        // Держать мёртвый маршрут — не «просто лишний on()»: у ядра
        // ESP8266WebServer это ~90 Б кучи на маршрут (см. GetHeadHandler в
        // port/http.cpp), а на ESP8266 куча — самый дефицитный ресурс. Поэтому
        // набор маршрутов разведён по платформам, а не оставлен «на всякий
        // случай»: [2.0.15] 6 мёртвых модулей стоили ~0,5 КБ idle-кучи.
        // Платформу спрашиваем у порта, а не по #if: web.cpp остаётся единым.
        if (port::uiSingleBundle()) {
            g_server.on("/pages.js", port::Method::kGet, []() { serveFile("/pages.js", "application/javascript; charset=utf-8"); });
        } else {
            g_server.on("/favicon.ico", port::Method::kGet, []() { serveFile("/favicon.ico", "image/x-icon"); });
            g_server.on("/favicon.svg", port::Method::kGet, []() { serveFile("/favicon.svg", "image/svg+xml"); });
            g_server.on("/climate.js",  port::Method::kGet, []() { serveFile("/climate.js",  "application/javascript; charset=utf-8"); });
            g_server.on("/graph.js",    port::Method::kGet, []() { serveFile("/graph.js",    "application/javascript; charset=utf-8"); });
            g_server.on("/history.js",  port::Method::kGet, []() { serveFile("/history.js",  "application/javascript; charset=utf-8"); });
            g_server.on("/schedule.js", port::Method::kGet, []() { serveFile("/schedule.js", "application/javascript; charset=utf-8"); });
            g_server.on("/sensors.js",  port::Method::kGet, []() { serveFile("/sensors.js",  "application/javascript; charset=utf-8"); });
            g_server.on("/system.js",   port::Method::kGet, []() { serveFile("/system.js",   "application/javascript; charset=utf-8"); });
        }
    } else {
        // Файловой системы нет — отдаём минимальную страницу, чтобы
        // устройство было видно в сети и не выглядело «мёртвым».
        g_server.on("/", port::Method::kGet, []() {
            String page;
            page.reserve(1400);
            page += F("<!doctype html><meta charset=utf-8>"
                      "<meta name=viewport content='width=device-width,initial-scale=1'>"
                      "<title>Thermostat</title>"
                      "<style>body{font:16px system-ui;margin:1.5rem;background:#111;color:#eee;"
                      "max-width:34rem}h1{font-size:1.2rem}a{color:#6cf}"
                      "code{background:#222;padding:.15em .4em;border-radius:4px}"
                      ".box{background:#1b2028;border:1px solid #2a323d;border-radius:10px;"
                      "padding:1rem;margin:1rem 0}</style>"
                      "<h1>ESP8266 Thermostat</h1>"
                      "<p>Web UI не загружен. Выполните <code>pio run -t uploadfs</code>.</p>");
            page += "<div class=box><b>Подключение к сети</b><br>"
                    "1. Откройте настройки Wi-Fi и подключитесь к точке доступа<br>"
                    "2. Пароль точки доступа напечатан в Serial при запуске<br>"
                    "3. Откройте <a href=http://192.168.4.1>192.168.4.1</a> и укажите SSID "
                    "и пароль роутера</div>";
            page += F("<p>REST API доступен: <a href=/api/status>/api/status</a>, "
                      "<a href=/api/sensors>/api/sensors</a>, "
                      "<a href=/api/history>/api/history</a>.</p>"
                      "<p>Thermostat Core работает независимо от этой страницы.</p>");
            g_server.res().send(200, "text/html; charset=utf-8", page);
        });
    }
#endif

    // --- REST API ---
    g_server.on("/api/ping", port::Method::kGet,  handlePing);
    g_server.on("/api/status", port::Method::kGet,  handleStatus);
#if TH_FREEZE_PROTECT
    g_server.on("/api/freeze", port::Method::kGet,  handleFreeze);
#endif
    g_server.on("/api/settings", port::Method::kGet,  handleGetSettings);
    g_server.on("/api/settings", port::Method::kPut,  handlePutSettings);
    g_server.on("/api/settings", port::Method::kPost, handlePutSettings);
    g_server.on("/api/sensors", port::Method::kGet,  handleSensors);
    g_server.on("/api/history", port::Method::kGet,  handleHistory);
    // [v3] Расписание: свой ресурс со своим отложенным таймаутом записи.
    g_server.on("/api/schedule", port::Method::kGet,  handleGetSchedule);
    g_server.on("/api/schedule", port::Method::kPut,  handlePutSchedule);
    g_server.on("/api/schedule", port::Method::kPost, handlePutSchedule);
    g_server.on("/api/graph", port::Method::kGet,  handleGraph);
    g_server.on("/api/graph/history", port::Method::kGet, handleGraphHistory);
    g_server.on("/api/export", port::Method::kGet,  handleExport);
    g_server.on("/api/wifi", port::Method::kGet,  handleWifi);
    g_server.on("/api/wifi/scan", port::Method::kGet, handleWifiScan);
    g_server.on("/api/wifi/scan", port::Method::kPost, handleWifiScan);
    // MQTT / Home Assistant. GET открыт (секретов не отдаёт), PUT за токеном.
    g_server.on("/api/mqtt", port::Method::kGet,  handleGetMqtt);
    g_server.on("/api/mqtt", port::Method::kPut,  handlePutMqtt);
    g_server.on("/api/mqtt", port::Method::kPost, handlePutMqtt);
#if TH_BLE_USE
    g_server.on("/api/ble", port::Method::kGet,  handleBle);
    g_server.on("/api/ble/source", port::Method::kPut,  handlePutBleSource);
    g_server.on("/api/ble/source", port::Method::kPost, handlePutBleSource);
    g_server.on("/api/ble/name", port::Method::kPut,  handlePutBleName);
    g_server.on("/api/ble/name", port::Method::kPost, handlePutBleName);
#else
    g_server.on("/api/ble", port::Method::kGet, handleBle);
#endif
    g_server.on("/api/reboot", port::Method::kPost, handleReboot);
    g_server.on("/api/ap/enable", port::Method::kPost, handleApEnable);
    g_server.on("/api/factory-reset", port::Method::kPost, handleFactoryReset);

    // --- OTA [SPEC §25] ---
    // GET /update открывает форму и СРАЗУ гасит реле: пока пользователь
    // выбирает файл, отопление уже выключено, а не во время самой записи.
#if TH_RELIABLE_OTA
    {
        g_server.on("/update", port::Method::kGet, handleRecoveryPage);
        g_server.on("/api/update", port::Method::kPost, []() {
            if (g_server.res().uploadStage() == port::UploadStage::kStart && requireAuth()) {
                otaReply(410, "open_/recovery_for_updates");
            }
        }, []() {
            if (requireAuth()) otaReply(410, "open_/recovery_for_updates");
        });
        g_server.on("/api/ota/status", port::Method::kGet, handleOtaStatus);
        g_server.on("/api/ota/access", port::Method::kGet, []() {
            g_server.res().setHeader("Cache-Control", "no-store");
            if (requireAuth()) otaReply(200, "authorized");
        });
        g_server.on("/api/ota/firmware", port::Method::kPost,
                    []() { verifiedUploadData(UpdateType::Firmware); }, verifiedUploadPost);
        g_server.on("/api/ota/ui", port::Method::kPost,
                    []() { verifiedUploadData(UpdateType::Interface); }, verifiedUploadPost);
        g_server.on("/api/ota/recovery-fs", port::Method::kPost,
                    []() { verifiedUploadData(UpdateType::RecoveryFs); }, verifiedUploadPost);
        g_server.on("/api/ota/ui/commit", port::Method::kPost, []() { handleUiSelect(true); });
        g_server.on("/api/ota/ui/cancel", port::Method::kPost, []() { handleUiSelect(false, true); });
        g_server.on("/api/ota/ui/select", port::Method::kPost, []() { handleUiSelect(false); });
    }
#else
    g_server.on("/update", port::Method::kGet, []() {
        // [A-H2] Сначала токен, потом блокировка. Обратный порядок позволял
        // отключить отопление без токена: requireAuth() отвечал 401, но
        // otaPrepare() уже успевал заблокировать реле. Авторизация должна
        // пройти раньше, чем запрос затронет состояние реле.
        if (!requireAuth()) return;
        otaPrepare();
        handleUpdatePage();
    });
    // Потоковая загрузка: файл не хранится в ОЗУ целиком, что важно —
    // прошивка занимает ~400 КБ, а свободной кучи после HTTP-сервера
    // столько может не быть.
    g_server.on("/api/update", port::Method::kPost,
        []() {
            port::Response& res = g_server.res();

                // [BUG-005] Приём файла разрешён только после проверки токена.
                // Проверка стоит на первой же ветке: поток загрузки вызывается
                // обработчиком по мере поступления данных, и без проверки
                // злоумышленник успевает начать запись в Flash до того, как
                // основной обработчик что-то проверит.
                if (res.uploadStage() == port::UploadStage::kStart) {
                    // [BUG-054] Полуоткрытое соединение вешает приём тела
                    // ядерной петлёй _uploadReadByte навсегда (см. config.h).
                    // TCP keep-alive обеспечивает выход: probe на неответ —
                    // RST, connected() = false, ядро выходит с «aborted»,
                    // обработчик доигрывает штатно. Ставится ДО проверок:
                    // отвергнутые по токену/размеру клиенты всё равно
                    // продолжают докачивать тело, и обрыв в этот момент так
                    // же вешает петлю. Только ESP8266: порт на ESP32 пуст.
                    g_server.res().uploadKeepAlive(TH_OTA_TCP_KEEPALIVE_S);

                    if (!auth::authorized(g_server.req().hasHeader(TH_AUTH_HEADER)
                                             ? g_server.req().header(TH_AUTH_HEADER).c_str()
                                             : nullptr,
                                         g_server.req().uri().c_str())) {
                        LOG_E("OTA", "unauthorized upload attempt");
                        // Ничего не начинаем: Update.begin() не вызывается,
                        // значит ни один байт не будет записан. [BUG-064] И тело
                        // не докачиваем: см. rejectUpload().
                        rejectUpload(res, 401, "unauthorized");
                        return;
                    }

                    // Сначала авторизуем запрос, и только затем читаем его тип.
                    // До захвата владельца этот признак остаётся локальным:
                    // отклонённый параллельный POST не может изменить сессию.
                    const uintptr_t requestId = g_server.req().identity();
                    const bool requestIsFs = g_server.req().hasArg("fs");
                    if (requestId == 0) {
                        rejectUpload(res, 400, "invalid upload request");
                        return;
                    }

                    // [AUD-11 14.10] ОДНА сессия OTA за раз. Подтверждено на
                    // стенде (COM7, два одновременных POST /api/update): оба
                    // дошли до kStart, оба получили «receiving firmware» —
                    // общих флагов g_otaActive/Update по одному на всех, а на
                    // ESP32 колбэки двух запросов идут из одной задачи по
                    // мере прихода данных, то есть вторая сессия ломает первую
                    // (в прогоне первая упала в «write failed», и её байты
                    // перестали писаться вовсе).
                    //
                    // Условие со связкой с владельцем: единственную сессию
                    // держим до завершения или stale-session cleanup; прогресс
                    // обновляет дедлайн, а cleanup сначала отменяет Update и
                    // только потом разрешает повторную загрузку. Ответ ДО
                    // otaPrepare(): отказанный клиент не блокирует реле и WS.
                    if (g_otaOwnerRequest.load() != 0 ||
                        (g_otaActive.load() && safety::otaLocked())) {
                        LOG_W("OTA", "second upload while session active - refused");
                        rejectUpload(res, 409, "update already in progress");
                        return;
                    }

                    // [BUG-005] Проверка размера ДО стирания Flash.
                    //
                    // Раньше Update.begin() проверялся, но результат только
                    // логировался, а запись продолжалась. В сочетании с
                    // Update.end(true) (evenIfRemaining = true обходит штатную
                    // проверку свободного места) это позволяло записать в
                    // sketch-раздел обрывок файла и получить не загружающееся
                    // устройство — кирпич без возможности восстановления по
                    // сети.
                    //
                    // [BUG-053b] На multipart-пути здесь проверяется размер
                    // ЗАПРОСА (Content-Length), а не файла: точный размер
                    // файла неизвестен до приёма, и запрос больше файла на
                    // multipart-оверхед (~0.5 КБ). Границы ниже отсекают и
                    // слишком мелкие, и слишком крупные файлы с запасом;
                    // точная сверка размера файла — на стадии kEnd.
                    //
                    // [Шаг 7] Raw body (ESP32, uploadSizeExact()) несёт файл
                    // голым телом: total == Content-Length == размер файла, и
                    // негодный размер отвергается ЗДЕСЬ, до otaBegin(), то
                    // есть до всякого стирания — защита [BUG-005] в исходном
                    // виде. Поправка slop для такого пути равна нулю.
                    const size_t total = res.uploadTotalSize();
                    // [BUG-058] Multipart-оверхед (~220 Б на boundary-хвост)
                    // кроется в Content-Length; для FS-образа, который физически
                    // РОВЕН размеру области, kStart-порог обязан его пропускать,
                    // иначе «ровно в размер» упирается в «expected .. 2097152»
                    // и каждый корректный файл отвергается (стенд 06.10:
                    // запрос 2097372 > 2097152). Граница MAX для kStart =
                    // FS_MAX + 512 (запас на оверхед); точная сверка файла
                    // остаётся на kEnd и остаётся строгой (ровно FS_MAX).
                    const size_t slop    = res.uploadSizeExact() ? 0u : 512u;
                    const size_t startMax = requestIsFs ? (TH_OTA_FS_MAX_SIZE + slop)
                                                        : TH_OTA_MAX_SIZE;
                    const size_t minSize = requestIsFs ? TH_OTA_FS_MIN_SIZE
                                                       : TH_OTA_MIN_SIZE;
                    if (total < minSize || total > startMax) {
                        LOG_E("OTA",
                              "rejected %s size %u bytes (expected %u..%u)",
                              requestIsFs ? "filesystem image" : "firmware",
                              (unsigned)total, (unsigned)minSize,
                              (unsigned)startMax);
                        // [BUG-064] Обрыв вместо добивки тела: см. rejectUpload().
                        rejectUpload(res, 400, "bad image size");
                        return;
                    }

                    // [AUD-030] OTA при придавленной куче не начинается. Приём
                    // прошивки пишет в Flash и держит собственные буферы; на
                    // фоне провала кучи это уже давало крэш того же класса —
                    // Exception 28 в igmp_send при minBlock 0x8b0 сразу после
                    // OTA-отказа (стенд 06.10). Здесь Update.begin() ещё не
                    // вызывался, ни один байт не записан, поэтому отказ чистый.
                    // Клиенту отвечаем 503 (send() из upload-обработчика на
                    // ESP8266 — штатный путь ядра HTTPUpdateServer), повтор
                    // через минуту — нормальный сценарий.
                    // [BUG-064] ПЕРЕД отказом — отдать куче всё лишнее и
                    // проверить снова. Замер 14.10 (COM10, браузер с WS и
                    // опросами): kStart видел free=2384 B при поле 3072, и
                    // это ПОСЛЕ того, как запрос сам съел ~5 КБ (окно TCP +
                    // буфер загрузчика). Отказ здесь был бы отказом ЛЮБОЙ
                    // загрузки образа из интерфейса: повтор шлёт тот же
                    // запрос и тот же провал кучи. Между тем WS-клиенты и
                    // аварийный резерв в этот момент — мёртвый груз: петля
                    // занята приёмом, кадры WS и так молчат [BUG-064], а
                    // резерв страхует blob'а «между проходами петли», которых
                    // во время приёма не существует.
                    if (port::heapLow()) {
                        const uint32_t freeBefore  = port::sysFreeHeap();
                        const uint32_t blockBefore = port::sysMaxFreeBlock();
                        g_ws.closeClients();
                        port::heapGuardRelease();
                        // FIN WS-клиента доезжает за миллисекунды, а память
                        // pcb/pbuf возвращается куче только с ним: без паузы
                        // повторная проверка видит ровно ту же кучу и отказала
                        // бы загрузке, которую только что «разгрузили».
                        delay(300);
                        LOG_W("OTA",
                              "heap low at kStart (free=%u B, maxBlock=%u B), shed WS+reserve -> free=%u B",
                              (unsigned)freeBefore, (unsigned)blockBefore,
                              (unsigned)port::sysFreeHeap());
                    }
                    if (port::heapLow()) {
                        LOG_E("OTA",
                              "rejected, heap low (free=%u B, maxBlock=%u B)",
                              (unsigned)port::sysFreeHeap(),
                              (unsigned)port::sysMaxFreeBlock());
                        // [BUG-064] Чистый отказ: 503 + обрыв, БЕЗ добивки
                        // 2 МБ тела — именно она роняла устройство (см.
                        // rejectUpload).
                        rejectUpload(res, 503, "heap low, retry later");
                        return;
                    }

                    uintptr_t noOwner = 0;
                    if (!g_otaOwnerRequest.compare_exchange_strong(noOwner, requestId)) {
                        rejectUpload(res, 409, "update already in progress");
                        return;
                    }
                    g_otaIsFs = requestIsFs;
                    g_otaFsPreflightUsed = 0;
                    g_otaFsStarted = false;
                    otaPrepare();
                    g_otaActive.store(true);
                    g_otaLastProgressMs.store((uint32_t)millis());
                    // Счётчик принятого обнуляет otaBegin()/otaBeginFs() ниже
                    // (port::otaWritten()); держать второй — значит разъехаться.
                    otaUploadProgress();   // [A-H2] зафиксировать старт передачи

                    if (g_otaIsFs) {
                        // Сначала принимаем и проверяем профильный маркер
                        // образа в небольшом статическом буфере. LittleFS
                        // остаётся смонтированной до конца preflight, так что
                        // чужой layout не может стереть живой UI.
                        LOG_W("OTA", "filesystem image incoming - preflight pending");
                    } else {
                        const bool okBegin = port::otaBegin(total);
                        if (!okBegin) {
                            LOG_E("OTA", "Update.begin failed: %s",
                                  port::otaErrorString());
                            g_otaActive = false;
                            return;
                        }
                    }

                    LOG_W("OTA", "receiving %s %s (%u bytes)",
                          g_otaIsFs ? "filesystem image" : "firmware",
                          res.uploadName().c_str(), (unsigned)total);
                } else if (res.uploadStage() == port::UploadStage::kWrite) {
                if (g_server.req().identity() != g_otaOwnerRequest.load()) return;
                // Обновляем отметку прогресса для поиска оборванной сессии;
                // сама блокировка не снимается до abort/remount.
                otaUploadProgress();
                // Запись только если begin() прошёл и клиент авторизован.
                if (!g_otaActive) return;
                const size_t chunk = res.uploadCurrentSize();
                uint8_t* data = res.uploadBuffer();
                size_t offset = 0;

                if (g_otaIsFs && !g_otaFsStarted) {
                    const size_t used = g_otaFsPreflightUsed.load();
                    const size_t need = sizeof(g_otaFsPreflight) -
                                        used;
                    const size_t take = (chunk < need) ? chunk : need;
                    if (take > 0) {
                        memcpy(g_otaFsPreflight + used,
                               data, take);
                        g_otaFsPreflightUsed.store(used + take);
                        offset = take;
                    }
                    if (g_otaFsPreflightUsed.load() < sizeof(g_otaFsPreflight)) return;

                    if (!otaFsPreflightValid()) {
                        LOG_E("OTA", "filesystem preflight rejected (magic/platform/layout)");
                        g_otaActive = false;
                        return;
                    }

                    LittleFS.end();
                    g_otaFsUnmounted.store(true);
                    g_fsMounted = false;
                    LOG_W("OTA", "filesystem preflight passed - FS unmounted");
                    if (!port::otaBeginFs(TH_OTA_FS_MAX_SIZE)) {
                        LOG_E("OTA", "filesystem Update.begin failed: %s",
                              port::otaErrorString());
                        if (g_otaFsUnmounted.exchange(false)) {
                            g_fsMounted = port::fsBegin();
                            LOG_W("OTA", "filesystem remount after begin failure: %s",
                                  g_fsMounted ? "ok" : "failed");
                        }
                        g_otaActive = false;
                        return;
                    }
                    g_otaFsStarted = true;
                    const size_t prefixWrote =
                        port::otaWrite(g_otaFsPreflight, sizeof(g_otaFsPreflight));
                    if (prefixWrote != sizeof(g_otaFsPreflight)) {
                        LOG_E("OTA", "filesystem prefix write failed: %s",
                              port::otaErrorString());
                        port::otaAbort();
                        g_otaActive = false;
                        return;
                    }
                }

                // [шаг 7] Запись через шов: счётчик принятого растёт тем же
                // вызовом (port::otaWritten()), и «принято» = «передано
                // загрузчику», а не «получено по сети».
                const size_t remaining = chunk - offset;
                const size_t wrote = remaining
                    ? port::otaWrite(data + offset, remaining) : 0;
                if (wrote != remaining) {
                    LOG_E("OTA", "write failed: %s",
                          port::otaErrorString());
                    port::otaAbort();
                    g_otaActive = false;
                }
            } else if (res.uploadStage() == port::UploadStage::kEnd) {
                if (g_server.req().identity() != g_otaOwnerRequest.load()) return;
                if (!g_otaActive) return;
                if (g_otaIsFs && !g_otaFsStarted) {
                    LOG_E("OTA", "filesystem image ended before preflight completed");
                    g_otaActive = false;
                    return;
                }
                // [BUG-053b] Точная сверка размера ФАЙЛА по факту приёма —
                // замена прежней строгой Update.end(false): точный размер на
                // multipart-пути известен только сейчас (port::otaWritten() —
                // счётчик фактически переданных загрузчику байтов). Обрыв
                // загрузки до этой стадии к ребуту не приводит (eboot-команда
                // пишется только при успешном end()), поэтому «обрыв стал
                // успехом» по-прежнему невозможен.
                //
                // [BUG-058] Для FS-образа сверка СТРОЖЕ: littlefs.bin от PIO
                // приходит ровно размером области/раздела, и файл меньшего
                // размера оставил бы хвост от старой FS несёртым — это не
                // «короче, но годно», а гарантированно битый раздел.
                // Сверка честная: ровно TH_OTA_FS_MAX_SIZE.
                const uint32_t expectMin = g_otaIsFs ? TH_OTA_FS_MAX_SIZE
                                                     : TH_OTA_MIN_SIZE;
                const uint32_t expectMax = g_otaIsFs ? TH_OTA_FS_MAX_SIZE
                                                     : TH_OTA_MAX_SIZE;
                const size_t received = port::otaWritten();
                if (received < expectMin || received > expectMax) {
                    LOG_E("OTA",
                          "received %u bytes, expected %s%u..%u - rejected",
                          (unsigned)received,
                          g_otaIsFs ? "exactly " : "",
                          (unsigned)expectMin, (unsigned)expectMax);
                    port::otaAbort();
                    g_otaActive = false;
                    return;
                }
                if (port::otaEnd()) {
                    // Считаем САМИ, а не берём Update.size(): успешный end()
                    // вызывает _reset(), и после него size() всегда ноль. На
                    // стенде это печатало «0 bytes written» при удачной
                    // прошивке — то есть журнал врал о главном событии.
                    LOG_W("OTA", "%u bytes written (%s)",
                          (unsigned)received,
                          g_otaIsFs ? "filesystem" : "firmware");
                    if (g_otaIsFs) port::otaFsFinish();
                } else {
                    LOG_E("OTA", "Update.end failed: %s",
                          port::otaErrorString());
                    g_otaActive = false;
                }
            }
        },
        handleUpdatePost);
#endif
    g_server.on("/api/update/confirm", port::Method::kPost, []() {
#if TH_RELIABLE_OTA
        if (!requireAuth()) return;
        const port::OtaLock lock(g_updateMutex);
        if (g_otaOwnerRequest.load() || g_verifiedRestart || !g_otaAllowed.load()) {
            otaReply(409, "ota_busy");
            return;
        }
        if (g_otaRelayOff.load()) g_otaUnlockPending.store(true);
        sendJson("{\"ok\":true,\"relayRestored\":true}");
#else
        handleUpdateConfirm();
#endif
    });

    // Перечень маршрутов — это диагностика при разборе лога, поэтому он
    // должен совпадать с реально зарегистрированными: забытый здесь маршрут
    // выглядит так, будто его нет вовсе.
    //
    // ВАЖНО: буфер tlog — 192 байта, префикс формата съедает ~28, и
    // vsnprintf обрезает молча — на стенде список обрывался на «factory-reset,»
    // и диагностика врала. Отсюда короткая запись: без методов и без пробелов
    // после запятых (150 символов, запас 13).
    LOG_I("API",
          "routes: ping,status,settings,sensors,history,schedule,graph,"
          "graph/history,export,wifi,wifi/scan,reboot,ap/enable,"
          "factory-reset,update,update/confirm");

    g_server.onNotFound([]() {
        // Очень полезно для диагностики: сразу видно, КАКОЙ именно запрос
        // не совпал ни с одним маршрутом (метод, путь, откуда).
        LOG_W("HTTP", "404 no route: %s %s from %s",
              g_server.req().method() == port::Method::kGet  ? "GET" :
              g_server.req().method() == port::Method::kPost ? "POST" :
              g_server.req().method() == port::Method::kPut  ? "PUT" : "?",
              g_server.req().uri().c_str(),
              g_server.rawClient().remoteIP().toString().c_str());
        g_server.res().send(404, "application/json", "{\"ok\":false,\"error\":\"not found\"}");
    });

    // --- Wi-Fi ---
    // Порядок ВАЖЕН: сначала поднимаем точку доступа (если она нужна),
    // и только потом стартуем серверы. Смена режима Wi-Fi пересоздаёт
    // сетевой стек, поэтому сервер, поднятый ДО переключения, перестаёт
    // принимать соединения (устройство пингуется, но HTTP не отвечает).
    settings().getNetwork(g_ssid, sizeof(g_ssid), g_pass, sizeof(g_pass), g_host, sizeof(g_host));

#if WIFI_POWER_7DBM
    // Ограничение TX-мощности до 7 дБм вместо максимальной.
    // Включается только флагом сборки -D WIFI_POWER_7DBM (env:esp32-c3 в
    // platformio.ini); без флага здесь ничего не компилируется и мощность
    // остаётся максимальной (PHY default).
    // Вызов ставится именно в onEvent, а не сразу после WiFi.mode():
    // WiFi.setTxPower() до старта STA/AP возвращает false, а STA_STARTED_BIT
    // выставляется только по событию STA_START (ядро, WiFiGeneric.cpp).
    // Обработчик регистрируется ДО WiFi.mode(), чтобы события не пролететь.
    // Мощность одна на STA и AP, на приём и скан не влияет.
    WiFi.onEvent([](arduino_event_id_t event, arduino_event_info_t) {
        if (event != ARDUINO_EVENT_WIFI_STA_START &&
            event != ARDUINO_EVENT_WIFI_AP_START) {
            return;
        }
        // Событий старта за бут несколько (mode(STA) в setup, затем режим
        // AP_STA и конфигурация точки в startApFallback), вызовы идемпотентны,
        // поэтому применяем каждый раз, а ПЕЧАТАЕМ ОДИН раз — иначе в журнале
        // одно и то же сообщение повторяется троекратно.
        const bool ok = WiFi.setTxPower(WIFI_POWER_7dBm);
        static bool okLogged = false;
        static bool failLogged = false;
        if (ok && !okLogged) {
            okLogged = true;
            LOG_I("WIFI", "TX power limited to 7 dBm");
        } else if (!ok && !failLogged) {
            failLogged = true;
            LOG_W("WIFI", "setTxPower(7dBm) failed");
        }
    });
#endif

    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    // [STA-RECONNECT] setAutoReconnect(false): переподключением управляет наш автомат wifiTick()
    // с экспоненциальным откатом (backoff). Включение системного autoReconnect в SDK параллельно
    // с нашим автоматом вызывало бесконечные фоновые сканирования эфира драйвером, конфликт
    // каналов радиомодуля и зависание SoftAP при долгом отсутствии роутера.
    WiFi.setAutoReconnect(false);
    WiFi.hostname(g_host);
#if TH_BLE_USE
    // BLE и Wi-Fi делят одно радио. Software coexistence ESP-IDF требует
    // включённого modem sleep: с WIFI_PS_NONE esp_bt_controller_enable()
    // вызывает coex_core_enable() и уходит в abort (проверено на .106,
    // 17.10.2026: abort на 4-й секунде сразу после NimBLE init). Цена —
    // DTIM-задержка отклика Wi-Fi, для термостата незаметная. На ESP8266 BLE
    // нет, там остаётся прежний «не спим».
    WiFi.setSleep(true);
    LOG_I("WIFI", "modem sleep ON: required by BLE coexistence");
#else
    WiFi.setSleep(false);          // не спим: термостат должен отвечать в сети
#endif
    g_wifiAttemptMs = 0;           // первая попытка — сразу, но НЕ блокируя

    if (g_ssid[0] == '\0') {
        LOG_W("WIFI", "no SSID configured, starting setup access point");
        startApFallback(F("no SSID configured"));
    } else {
        // Канал сохранённой сети берём из NVS только для отчёта и стартовой
        // настройки точки доступа. WiFi.begin() канал не получает намеренно
        // (см. wifiTick): жёсткая фиксация канала ломает подключение при
        // смене канала роутера.
        const uint8_t ch = settings().networkChannel();
        if (ch >= 1 && ch <= 13) {
            g_staChannel = ch;
            g_apChannel  = ch;
        }
        LOG_I("WIFI", "saved SSID \"%s\" on channel %u",
              g_ssid, (unsigned)g_staChannel);
    }
    g_ws.begin(port::WsServer::WS_PORT);
    g_serverMode = (uint8_t)WiFi.getMode();

    // Сервер начинает слушать ПОСЛЕ настройки Wi-Fi, и это не перестановка для
    // красоты: AsyncWebServer.begin() вызывает lwIP, а lwIP на ESP32
    // инициализируется только после WiFi.mode()/softAP(). Вызвать раньше —
    // значит поймать
    //   assert failed: tcpip_api_call ... (Invalid mbox)
    // и уйти в цикл перезагрузки, что и случилось на стенде 03.10.2026.
    // Маршруты к этому моменту уже зарегистрированы.
    g_server.begin(TH_MDNS_DEFAULT_PORT);
    g_server.prepareRequestHeaders();

#if TH_RELIABLE_OTA
    g_serverStarted.store(true);
#endif
    LOG_I("HTTP", "HTTP on port %d, WebSocket on port 81, mode 0x%02X",
          TH_MDNS_DEFAULT_PORT, (unsigned)g_serverMode);
    return true;
}

// ===========================================================================
//  Обслуживание
// ===========================================================================

// Команды, оставленные сетевыми обработчиками. Выполняются здесь, а не в самом
// обработчике, потому что на ESP32 обработчики идут в задаче AsyncTCP.
//
// Порядок внутри команды тот же, что был до переноса, - перенесено ТОЛЬКО
// место выполнения. Ни одна команда не меняет ответ клиенту: либо она
// описывает намерение (скан запустится следующим проходом и раньше), либо её
// результат клиенту не показывают вовсе (перезагрузка, сброс).
void serviceCommands() {
    Command c;
    Payload p;
    uint8_t done = 0;

    // Ограничение на проход нужно: команда может положить новую (сейчас не
    // может, но ограничение стоит уже), и без него петля не завершится.
    while (done < 4 && popCommand(c, p)) {
        ++done;
        switch (c.kind) {
            case Cmd::kScanWifiRequest:
                LOG_I("WIFI", "scan: dispatch (state=%d resultFresh=%d)",
                      (int)g_scanState, (int)g_resultFresh);
                g_scanRequested = true;
                break;

            case Cmd::kReboot:
                api().requestReboot();
                break;

            case Cmd::kFactoryReset:
                api().requestFactoryReset();
                break;

            case Cmd::kApEnable:
                g_apForced = true;
                g_apForcedSinceMs = millis();
                startApFallback(F("requested by user to change network"));
                break;

            // Настройки, расписание и смена сети. Данные пришли НОРМАЛИЗОВАННЫМИ
            // и уже проверенными обработчиком - повторная проверка здесь не
            // нужна и была бы вторым местом, где живут правила валидации.
            case Cmd::kApplyNetwork:
            case Cmd::kApplySettings:
                if (p.settings.present & kHasSetpoint)
                    api().setSetpoint(p.settings.setpoint);
                if (p.settings.present & kHasHysteresis)
                    api().setHysteresis(p.settings.hysteresis);
                if (p.settings.present & kHasK)
                    api().setK(p.settings.k);
                if (p.settings.present & kHasAutoMode)
                    api().setAutoMode(p.settings.autoMode);
                // [v2] Смещение часов применяется сразу, без записи во Flash:
                // часы читают его каждый раз, когда печатают дату.
                if (p.settings.present & kHasUtcOffset)
                    api().setUtcOffsetMin(p.settings.utcOffsetMin);
                if (c.kind != Cmd::kApplyNetwork) break;
                // Keep the last working credentials in SettingsStore until DHCP succeeds.
                if (g_wifiTrial) break;
                // Do not mix fields from separate commands waiting in the same queue.
                settings().getNetwork(g_ssid, sizeof(g_ssid), g_pass, sizeof(g_pass),
                                      g_host, sizeof(g_host));
                if (p.network.hasSsid) strlcpy(g_ssid, p.network.ssid, sizeof(g_ssid));
                if (p.network.hasPassword) strlcpy(g_pass, p.network.pass, sizeof(g_pass));
                if (p.network.host[0]) strlcpy(g_host, p.network.host, sizeof(g_host));
                g_staChannel = p.network.staChannel ? p.network.staChannel : 1;
                g_wifiTrial = g_ssid[0] && (p.network.hasSsid || p.network.hasPassword);
                g_wifiTrialMs = millis();
                g_wifiFailure = "";
                if (!g_wifiTrial && !api().setWifi(g_ssid, g_pass, g_host, g_staChannel)) {
                    restoreWifi("storage");
                } else {
                    restartWifi();
                }
                ++g_wifiAttemptId;
                break;

            case Cmd::kApplySchedule: {
                ParsedSchedule ps;
                ps.hasEnabled  = true;
                ps.enabled     = p.schedule.enabled;
                // Признак «точки вообще присылались» переносится вместе с ними:
                // без него частичный PUT («только включение») читался бы как
                // «очистить», а setEntries(0) законно очищает расписание —
                // то есть точечное включение стирало бы точки молча.
                ps.hasPoints   = p.schedule.hasPoints;
                ps.count       = p.schedule.count;
                for (uint8_t i = 0; i < p.schedule.count; ++i) {
                    ps.e[i].hour          = p.schedule.points[i].hour;
                    ps.e[i].minute        = p.schedule.points[i].minute;
                    ps.e[i].setpointCenti = p.schedule.points[i].setpointCenti;
                }
                char err[64] = {0};
                if (!api().setSchedule(ps, err, sizeof(err))) {
                    // Обработчик уже проверил те же данные, поэтому сюда можно
                    // попасть только при изменении правил валидации после его
                    // проверки. Молчать об этом нельзя: интерфейс показал бы
                    // «сохранено», а устройство не применило.
                    LOG_E("API", "schedule rejected at apply: %s",
                          err[0] ? err : "rejected");
                }
                break;
            }



            // Реквизиты брокера MQTT. Данные пришли УЖЕ слитыми с текущими и
            // нормализованными обработчиком (частичный PUT), поэтому здесь —
            // прямая запись в SettingsStore + отложенная запись в Flash. Затем
            // менеджер MQTT переконфигурируется: единственный путь смены
            // реквизитов — эта команда, и «когда переподключаться» имеет один
            // источник истины.
            case Cmd::kApplyMqtt: {
                MqttSettings m;
                memcpy(m.host,     p.mqtt.host,     sizeof(m.host));
                memcpy(m.user,     p.mqtt.user,     sizeof(m.user));
                memcpy(m.password, p.mqtt.password, sizeof(m.password));
                memcpy(m.prefix,   p.mqtt.prefix,   sizeof(m.prefix));
                m.port    = p.mqtt.port;
                m.enabled = p.mqtt.enabled;
                settings().setMqtt(m);
                mqtt::mqtt().reconfigure();
                break;
            }

#if TH_BLE_USE
            // Второй рубеж проверки: обработчик уже проверил MAC и имя теми же
            // чистыми функциями, но применение не должно доверять очереди.
            case Cmd::kBleSelect:
                if (p.bleSelect.kind == 0) {
                    if (!ble::service().selectDs18b20()) {
                        LOG_W("BLE", "DS18B20 source selection could not be saved");
                    }
                } else if (p.bleSelect.kind == 1) {
                    if (!ble::service().selectBle(p.bleSelect.mac)) {
                        char mac[18];
                        ble::formatMac(mac, sizeof(mac), p.bleSelect.mac);
                        // Причина отказа проверена в обработчике (canName) —
                        // здесь она уже исключена, но состояние могло измениться
                        // между постановкой команды и её применением.
                        LOG_W("BLE", "select %s rejected at apply", mac);
                    }
                } else {
                    LOG_W("BLE", "select rejected at apply: kind %u",
                          (unsigned)p.bleSelect.kind);
                }
                break;

            case Cmd::kBleRename: {
                char name[TH_BLE_MAX_NAME_BYTES + 1] = {0};
                const uint8_t len = ble::normalizeName(p.bleRename.name,
                                                       p.bleRename.len,
                                                       name, sizeof(name));
                if (len == 0) {
                    LOG_W("BLE", "rename rejected at apply: bad name");
                    break;
                }
                const ble::RenameResult rr =
                    ble::service().rename(p.bleRename.mac, name, len);
                if (rr != ble::RenameResult::kOk) {
                    char mac[18];
                    ble::formatMac(mac, sizeof(mac), p.bleRename.mac);
                    LOG_W("BLE", "rename %s rejected at apply: %s", mac,
                          rr == ble::RenameResult::kFull ? "names full"
                                                                  : "unknown mac");
                }
                break;
            }
#endif

            case Cmd::kNone:
            default:
                break;
        }
    }
}

void loop() {
    if (g_otaRestartPending.exchange(false)) {
        g_otaFlushPending.store(false);
        api().requestReboot();
    } else if (g_otaFlushPending.exchange(false)) {
        settings().flush();
    }
    const uint32_t now = millis();

#if TH_RELIABLE_OTA
    {
        const port::OtaLock lock(g_updateMutex, true);
        if (lock) {
            g_ui.expire(millis());
            constexpr int32_t kIdleUploadMs = 30000;
            static uint32_t lastMigrationProbe = 0;
            if (g_otaAllowed.load() && g_serverStarted.load() && g_trialBootExit.load() &&
                !g_otaOwnerRequest.load() && !g_verifiedRestart && g_ui.needsMigration() &&
                now - lastMigrationProbe >= 30000 && port::sysFreeHeap() >= TH_HEAP_LOW_WARN + 8192) {
                lastMigrationProbe = now;
                port::otaStartHttpProbe(true, nullptr, migrateUiAfterProbe);
            }
            if (g_otaOwnerRequest.load() &&
                static_cast<int32_t>(now - g_otaLastProgressMs.load()) >= kIdleUploadMs) {
                closeVerifiedUpload("upload_timeout", false);
            }
            if (g_verifiedRestart && static_cast<int32_t>(now - g_verifiedRestartAt) >= 0) {
                g_verifiedRestart = false;
                g_otaAllowed.store(false);
                g_otaRestartPending.store(true);
            }
            // AsyncTCP can start and cancel after this pass's applyLatch().
            // Keep the lock until the core has observed OFF on a subsequent pass.
            if (!g_otaOwnerRequest.load() && g_otaUnlockPending.load() && !thermostat().relayState()) {
                g_otaUnlockPending.store(false);
                g_otaRelayOff.store(false);
                safety::otaLock(false);
                LOG_W("OTA", "relay lock released after main-loop reconciliation");
            }
        }
    }
#else
    // OTA callbacks can run outside the thermostat loop. Unlock only here,
    // after the preceding main-loop applyLatch() has synchronized relay_.
    // Require an empty session as well, so a newly accepted upload cannot
    // inherit a stale release request.
    if (g_otaUnlockPending.load() && g_otaOwnerRequest.load() == 0 &&
        !g_otaActive.load()) {
        bool pending = true;
        if (g_otaUnlockPending.compare_exchange_strong(pending, false)) {
            g_otaRelayOff = false;
            safety::otaLock(false);
            LOG_W("OTA", "relay lock released after main-loop reconciliation");
        }
    }
#endif

    // [AUD-030] Обслуживание аварийного резерва кучи: освободить резерв, если
    // куча провалилась, вернуть его, когда восстановилась. Стоит в начале
    // петли, чтобы решение принималось до того, как этот проход нальёт новые
    // данные в очереди отправки. На ESP32 — пустой вызов.
    port::heapGuardTick();

    // [BUG-064] Порт WS должен знать о защищённой OTA-сессии: пока передаётся
    // образ или активна OTA-защёлка реле, broadcastText() не шлёт ни кадры,
    // ни keepalive [L-02]. Приём образа голоден по куче, а защёлка держит
    // ресурсы освобождёнными, пока пользователь выбирает файл. otaPrepare()
    // выставляет флаг немедленно, эта синхронизация страхует пути выхода.
    //
    // [AUD-012] Зависшая сессия (нет прогресса 5 минут) отменяется здесь.
    // Abort и remount выполняются до отложенного снятия блокировки, чтобы не
    // включить реле во время записи во Flash.
#if !TH_RELIABLE_OTA
    if (g_otaActive.load() || g_otaOwnerRequest.load() != 0) {
        // [AUD-012, регрессия 20.10.2026] Разность ЗНАКОВАЯ.
        //
        // Отметку прогресса обновляет задача AsyncTCP (otaUploadProgress() на
        // каждой порции), а проверка идёт в петле main. Между чтением millis()
        // и чтением отметки отметка успевает уехать ВПЕРЁД на пару
        // миллисекунд: беззнаковая разность переполнялась и давала «простоя
        // 4294967294 мс» — сессия убивалась В СЕРЕДИНЕ загрузки, и OTA
        // перестала работать совсем (стенд 20.10.2026: .168 и .105, оба
        // получали «Ошибка обновления / No Error», потому что загрузчик
        // оставался в состоянии «сессия идёт» и следующий begin() отвергал
        // образ). Со знаком отрицательная разность (отметка свежее чтения
        // millis()) означает «прогресс был только что» — и зависанием не
        // считается. Переполнение самого millis() через 49,7 сут знак тоже
        // переживает: срок блокировки заведомо меньше 2^31 мс.
        const int32_t idleMs = (int32_t)((uint32_t)millis() -
                                          g_otaLastProgressMs.load());
        if (idleMs > (int32_t)TH_OTA_LOCK_TIMEOUT_MS) {
            LOG_W("OTA", "stale session cleared (no progress for %u ms)",
                  (unsigned)idleMs);
            port::otaAbort();
            if (g_otaFsUnmounted.exchange(false)) {
                g_fsMounted = port::fsBegin();
                LOG_W("OTA", "filesystem remount after stale upload: %s",
                      g_fsMounted ? "ok" : "failed");
            }
            g_otaOwnerRequest.store(0);
            g_otaFsStarted = false;
            g_otaFsPreflightUsed = 0;
            g_otaIsFs = false;
            g_otaActive.store(false);
            g_otaRelayOff = false;
            g_otaUnlockPending.store(true);
        }
    }
#endif
    port::setOtaBusy(g_otaActive.load() || g_otaRelayOff.load());

    // [AUD-030] ТРЕТИЙ ЭШЕЛОН: аварийный провал (резерв отдан, куча была ниже
    // TH_HEAP_CRITICAL). Мягкой паузы недостаточно — уже налитая очередь TCP TX
    // держит кучу, пока клиент её не заберёт, а медленный клиент забирает
    // минутами. Стенд steal-4288 (07.10): резерв отдан, minBlock упал до 280 Б,
    // Exception 29 наступил всё равно. Здесь очередь освобождается
    // ПРИНУДИТЕЛЬНО: stop() закрывает PCB вместе со всеми pbuf'ами, и эти
    // килобайты возвращаются куче немедленно, а не по ACK клиента.
    if (port::heapCritical() && g_stream.kind != STREAM_NONE) {
        LOG_E("HTTP",
              "heap critical - aborting stream %s, TX queue freed",
              g_stream.path);
        streamAbort();
    }

    wifiTick(now);
    wifiScanTick(now);
    ensureServers();
    // Повтор отложенного перезапуска серверов: пока у интерфейса нет адреса,
    // bind() не пройдёт, а попытка была бы одноразовой.
    serviceServerRestart();
    // Проверка результата: begin() молчит об ошибке bind, а отказ выглядит
    // как «устройство подключилось, а страница не открывается».
    serviceServerVerify();
    selfTestTick(now);

    if (api().networkConnected()) port::mdnsPoll();

    // [AUD-03] Пока идёт потоковая отдача, handleClient() не вызывается:
    // сервер обслуживает одно соединение, и разбор нового запроса посреди
    // незакрытого chunked-ответа перемешал бы их. Обслуживание остальных
    // клиентов от этого не страдает — и без потока они не получили бы
    // ответ, пока предыдущий не дочитан.
    //
    // Порядок обратный: сначала handleClient() (он может вызвать обработчик,
    // который ТОЛЬКО НАЧНЁТ поток и выйдет), затем — продолжение потока.
    if (g_stream.kind != STREAM_NONE) {
        if (port::chunkedStreamAvailable()) {
            // [BUG-067] Второй эшелон защиты от брошенного потока. Порт
            // освобождает состояние по разрыву клиента, но если уведомление
            // почему-то не придёт (или поток остался без провайдера), слот
            // обязан освободиться сам: иначе ВСЕ GET-API навсегда отвечают
            // 503 «stream in progress, retry», а страницы открываются пустыми.
            // Порог тот же, что у предохранителя ESP8266: 30 с без единого
            // байта прогресса — это мёртвый поток, а не медленный клиент.
            // [BUG-067] Разность ЗНАКОВАЯ и millis() читается здесь же:
            // lastProgressMs пишет задача AsyncTCP, и она могла уехать вперёд
            // относительно now, снятого в начале петли. Беззнаковая разность
            // тогда переполнялась бы в ~4.29e9 мс и рвала ЖИВОЙ поток.
            const int32_t idleMs =
                (int32_t)((uint32_t)millis() - g_stream.lastProgressMs);
            if (!s_providerBusy && idleMs > (int32_t)TH_HTTP_STREAM_STALL_MS) {
                LOG_W("HTTP",
                      "%s: no progress for %d ms - stream released, retry the request",
                      g_stream.path, (int)idleMs);
                // Только снимаем занятость. Полный streamAbort() из петли
                // трогал бы g_txLen/file, пока провайдер работает в задаче
                // AsyncTCP: memmove в провайдере увидел бы обнулённый g_txLen.
                // Накопитель освободит следующий streamBegin()/провайдер, а
                // filler, привязанный к токену, не даст старому ответу
                // прочитать уже начавшийся новый поток.
                g_stream.kind    = STREAM_NONE;
                g_stream.stalled = false;
            }
        } else {
            streamService();
        }
    } else {
        g_server.poll();
        // Обработчик мог запустить поток, который не поместился в этот проход.
        streamService();
    }
    g_ws.poll();

    // [5.1] После рукопожатия клиент получает указание обновить снимок.
    //
    // Раньше новый клиент получал только живые кадры, а полный снимок ждал
    // либо refreshAll() (гонка: сокет мог открыться раньше или позже
    // запроса), либо первого 30-секундного опроса. То есть до двух секунд
    // интерфейс показывал пустое состояние, а при обрыве и переподключении
    // повторял это снова.
    //
    // Планировалось отдать снимок ОДНИМ кадром, но это невозможно:
    // измерено на стенде — окно отправки только что принятого сокета
    // 778..1072 байта, а снимок вместе с заголовком кадра занимает 1675.
    // Окно не растёт: клиент забирает живые кадры по 290 байт, а полезная
    // нагрузка сокета на ESP8266 столько не вмещает в принципе, сколько ни
    // жди. Сборка снимка по 384-байтным кадрам с последующей склейкой на
    // клиенте потребовала бы ещё и второго 2-КБ буфера на ESP, то есть
    // 13 % свободной кучи, ради сообщения размером 24 байта.
    //
    // Поэтому устройство просит, а не отдаёт. Гонки не остаётся: запрос
    // уходит строго после рукопожатия, и любой живой кадр, пришедший до
    // ответа, будет перезаписан свежим полным документом.
    if (g_ws.snapshotPending() && g_ws.clientCount() > 0) {
        wsBroadcast(kWsRefreshHint);
        g_ws.clearSnapshotRequest();
    }

    // Live-обновление по WebSocket: не чаще TH_WS_PUSH_INTERVAL_MS [SPEC §12]
    if (g_ws.clientCount() > 0 && (uint32_t)(now - g_wsLastPushMs) >= TH_WS_PUSH_INTERVAL_MS) {
        g_wsLastPushMs = now;
        if (buildWsMessage(g_wsBuf, sizeof(g_wsBuf))) wsBroadcast(g_wsBuf);
    }
}

bool        wifiConnected()   { return api().networkConnected(); }
int8_t      wifiRssi()        { return api().networkRssi(); }
const char* wifiIp()          { return api().networkIp(); }
const char* wifiHostname()    { return g_host; }
bool        wifiScanInProgress() {
    return g_scanRequested || g_scanState == SCAN_RUNNING;
}
bool        fsMounted()       { return g_fsMounted; }
#if TH_RELIABLE_OTA
bool otaUiIdentity(uint8_t digest[32], bool& present) {
    const port::OtaLock lock(g_updateMutex, true);
    if (!lock) return false;
    present = g_ui.identity(digest);
    return true;
}
bool otaVerifyRunningUi() {
    const port::OtaLock lock(g_updateMutex);
    return g_fsMounted.load() && g_ui.verifyActive();
}
bool otaHttpStarted() { return g_serverStarted.load(); }
void otaSetBootStatus(const char* phase, bool allowUpdates) {
    g_trialStatus.store(phase);
    g_otaAllowed.store(allowUpdates);
}
void otaReportHealth(uint32_t minHeap, uint32_t maxGap, uint32_t bootExit) {
    g_trialMinHeap.store(minHeap);
    g_trialMaxGap.store(maxGap);
    g_trialBootExit.store(bootExit);
}
#endif
uint16_t    wsClients()       { return g_ws.clientCount(); }

} // namespace web
} // namespace th





