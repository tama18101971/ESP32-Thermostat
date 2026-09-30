/**
 * web.cpp — Уровень 2: Wi-Fi + mDNS + REST API + WebSocket + Web UI.
 */
#include "web.h"
#include "config.h"
#include "log.h"
#include "thermostat/api.h"
#include "settings/settings.h"
#include "history/history.h"
#include "safety/safety.h"
#include "thermostat/thermostat.h"
#include "temperature/temperature.h"

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <Updater.h>
#include <LittleFS.h>

#include "auth/auth.h"
#include "websocket.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace th {
namespace web {

// ===========================================================================
//  Объекты
// ===========================================================================
static ESP8266WebServer  g_server(TH_MDNS_DEFAULT_PORT);
static WebSocketServer   g_ws;
static bool     g_fsMounted   = false;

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
static bool g_otaActive   = false;   // идёт прошивка
static bool g_otaRelayOff = false;   // реле принудительно отключено на время OTA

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

// Гистерезис точки доступа. Без него при слабом сигнале роутера устройство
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
static bool      g_mdnsStarted = false;

// --- Servers HTTP i WebSocket: pri smene rezhima Wi-Fi setevoy stek
// pere sozdaetsya, i slushayushchie sokety starogo vida perestayut
// prinimat' soedineniya. Nuzhno pere sozdat' ih zanovo.
static uint8_t g_serverMode = 0xFF;

// ===========================================================================
//  Мини-конструктор JSON
// ===========================================================================
class Json {
public:
    void begin(char* buf, size_t cap) {
        buf_ = buf; cap_ = cap; len_ = 0; ovf_ = false;
        buf_[0] = '\0';
    }
    void reset() { len_ = 0; ovf_ = false; if (cap_) buf_[0] = '\0'; }

    void raw(const char* s) { if (s) add("%s", s); }

    void add(const char* fmt, ...) {
        if (ovf_ || !buf_) return;
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(buf_ + len_, cap_ - len_, fmt, ap);
        va_end(ap);
        if (n < 0 || (size_t)n >= cap_ - len_) { ovf_ = true; return; }
        len_ += (size_t)n;
    }
    void addF(float v, int prec) { add("%.*f", prec, (double)v); }

    // Ставит запятую-разделитель, только если она действительно нужна:
    // в начале объекта/массива и после уже выведенной запятой — лишняя.
    // Именно из-за ручного чередования «запятая после значения» и
    // «запятая перед именем» в вывод попадали пропущенные и двойные
    // запятые, и JSON переставал разбираться.
    void sep() {
        if (len_ == 0) return;
        const char c = buf_[len_ - 1];
        if (c == '{' || c == '[' || c == ',') return;
        ch(',');
    }

    // --- именованные поля ---
    void key(const char* k) { sep(); add("\"%s\":", k); }
    void kv(const char* k, float v, int prec) { key(k); addF(v, prec); }
    void kv(const char* k, int v)             { key(k); add("%d", v); }
    void kvU(const char* k, unsigned v)       { key(k); add("%u", (unsigned)v); }
    void kvB(const char* k, bool v)           { key(k); add("%s", v ? "true" : "false"); }
    void kvS(const char* k, const char* v)    { key(k); str(v); }

    void str(const char* v) {
        add("\"");
        if (v) {
            for (const char* p = v; *p && len_ + 8 < cap_; p++) {
                char c = *p;
                if (c == '"' || c == '\\') { add("\\%c", c); }
                else if ((unsigned char)c < 0x20) { add("\\u%04x", (unsigned)(unsigned char)c); }
                else add("%c", c);
            }
        }
        add("\"");
    }
    void ch(char c) { add("%c", c); }

    // Убирает завершающую запятую и закрывает объект/массив.
    void endObj() { if (len_ && buf_[len_ - 1] == ',') len_--; if (len_ + 1 < cap_) { buf_[len_] = '}'; buf_[len_ + 1] = '\0'; len_++; } }
    void endArr() { if (len_ && buf_[len_ - 1] == ',') len_--; if (len_ + 1 < cap_) { buf_[len_] = ']'; buf_[len_ + 1] = '\0'; len_++; } }

    const char* c_str()  const { return buf_; }
    size_t      size()   const { return len_; }
    bool        overflow() const { return ovf_; }
    char*       buffer() const { return buf_; }
    size_t      capacity() const { return cap_; }

private:
    char*   buf_ = nullptr;
    size_t  cap_ = 0;
    size_t  len_ = 0;
    bool    ovf_ = false;
};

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
    WiFiClient& cl = g_server.client();
    if (!cl.connected()) return false;
    if (cl.printf("%zx\r\n", len) <= 0) return false;
    // WiFiClient::write() сам крутится до полной записи или таймаута;
    // неполный результат = клиент перестал забирать данные.
    if (cl.write(reinterpret_cast<const uint8_t*>(data), len) != len) return false;
    return cl.write("\r\n", 2) == 2;
}

// ---------------------------------------------------------------------------
//  Потоковая отправка больших JSON-массивов  [BUG-015]
// ---------------------------------------------------------------------------
//
// /api/graph и /api/graph/history возвращают массивы, которые НЕ помещаются
// в g_jsonBuf[2048]: 288 точек графика — это около 7.9 КБ, 144 часовых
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
class ChunkedJson {
public:
    /** Начать поток: отправить заголовок ответа с уже собранным началом. */
    void begin(const char* head) {
        g_server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
        g_server.setContentLength(CONTENT_LENGTH_UNKNOWN);
        g_server.send(200, "application/json; charset=utf-8", head);
        len_ = 0;
        ovf_ = false;
        stalled_ = false;
    }

    /** Добавить один элемент. Форматная строка рассчитана на одну порцию. */
    void add(const char* fmt, ...) {
        if (ovf_ || stalled_) return;

        char line[96];              // одна точка/агрегат всегда влезают
        va_list ap;
        va_start(ap, fmt);
        const int n = vsnprintf(line, sizeof(line), fmt, ap);
        va_end(ap);

        if (n < 0 || (size_t)n >= sizeof(line)) { ovf_ = true; return; }

        if (len_ + (size_t)n > sizeof(buf_) - 1) {
            flush();
            if ((size_t)n >= sizeof(buf_)) { ovf_ = true; return; }
        }
        memcpy(buf_ + len_, line, (size_t)n);
        len_ += (size_t)n;
        buf_[len_] = '\0';
    }

    void flush() {
        if (!len_) return;
        // [A-M7] Критерий обрыва — факт записи, а не пустое окно: см.
        // подробный комментарий у writeChunked(). Медленный клиент (телефон
        // на 2.4 ГГц в power-save) порцию допишет и поток продолжится;
        // обрывается только клиент, который за таймаут записи не забрал
        // ничего.
        if (!writeChunked(buf_, len_)) {
            logWarn(F("HTTP: client not draining (write timeout), response aborted"));
            stalled_ = true;
            len_ = 0;
            return;
        }
        len_ = 0;
    }

    /** Завершить chunked-ответ. */
    void end() {
        if (stalled_) { g_server.client().stop(); return; }
        flush();
        g_server.sendContent_P("", 0);
    }

    bool overflow() const { return ovf_; }
    /** [A-M7] Клиент перестал забирать ответ, поток прерван. */
    bool stalled()   const { return stalled_; }

private:
    // [A-M9] Буфер в статической памяти, а не на стеке. Бюджет стека здесь
    // около 1.5 КБ (см. storage.h), а 512 байт в самом глубоком месте
    // вызова (loop -> handleClient -> обработчик) — треть этого бюджета.
    // Потоковые ответы не пересекаются: HTTP-сервер обрабатывает запросы
    // последовательно, по одному за раз, поэтому один общий буфер безопасен.
    // Прецедент g_serveBuf[1400] уже обоснован в serveFile().
    static char   buf_[512];
    size_t len_ = 0;
    bool   ovf_ = false;
    bool   stalled_ = false;
};

char ChunkedJson::buf_[512] = {0};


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
        digitalWrite(TH_STATUS_LED_PIN, g_ledOn ? LOW : HIGH);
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
            digitalWrite(TH_STATUS_LED_PIN, HIGH);
        }
    } else {
        // Пауза до следующей вспышки.
        if (since >= period) {
            g_ledOn = true;
            g_ledMs = nowMs;
            digitalWrite(TH_STATUS_LED_PIN, LOW);
        }
    }
#else
    (void)nowMs;
#endif
}

static void onWifiDisconnected();
// Определение — рядом с ensureServers(), где сервер поднимается заново.
static void collectRequestHeaders();
// Точка доступа определяется ниже, а нужна здесь: при смене канала роутера
// удерживаемую пользователем точку приходится пересоздать.
static void startApFallback(const __FlashStringHelper* reason);

static void onWifiConnected() {
    g_wifiState = WST_CONNECTED;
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
    if (g_mdnsStarted) {
        MDNS.end();
        g_mdnsStarted = false;
    }
    if (MDNS.begin(g_host)) {
        MDNS.addService("http", "tcp", TH_MDNS_DEFAULT_PORT);
        g_mdnsStarted = true;
        logPrint(tlog::LVL_INFO, "mDNS: http://%s.local", g_host);
    } else {
        logWarn(F("mDNS: begin failed"));
    }
    logPrint(tlog::LVL_INFO, "WiFi connected, IP: %s", g_ip);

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
        logPrint(tlog::LVL_INFO, "AP channel %u -> %u (match router)",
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
    // [BUG-024] Останавливаем mDNS при обрыве, чтобы состояние флага
    // g_mdnsStarted соответствовало реальности и следующий onWifiConnected()
    // корректно перерегистрировал имя (thermostat.local) заново.
    if (g_mdnsStarted) {
        MDNS.end();
        g_mdnsStarted = false;
    }
    api().setNetworkInfo(false, 0, "", "");
    logWarn(F("WiFi disconnected, thermostat keeps working"));
}

// ---------------------------------------------------------------------------
//  Самотест TCP-сервера
//
//  ВАЖНО: в режиме точки доступа такая проверка даёт ЛОЖНЫЙ ОТКАЗ.
//  ESP8266 не маршрутизирует локальное соединение к собственному IP
//  точки доступа, поэтому connect() к 192.168.4.1 изнутри всегда
//  провалится, даже если сервер полностью работоспособен.
//  Поэтому самотест запускается ТОЛЬКО при подключённой STA-сети, где
//  соединение с самим собой обрабатывается корректно.
//  В AP-режиме вместо самотеста достаточно смотреть журнал входящих
//  запросов (см. logRequest).
// ---------------------------------------------------------------------------
static WiFiClient g_selfClient;
static bool      g_selfTestDone  = false;
static bool      g_selfTestAsked = false;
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
    // Самотест осмыслен только в STA-режиме: в AP-режиме он всегда
    // «провалится» (см. комментарий выше) и только вводит в заблуждение.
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
        logPrint(tlog::LVL_INFO, "Self-test: TCP to self OK (mode=0x%02X)",
                 (unsigned)WiFi.getMode());
        g_selfClient.stop();
        g_selfTestDone = true;
        return;
    }
    if ((uint32_t)(nowMs - g_selfTestStartMs) > 4000) {
        logPrint(tlog::LVL_WARN, "Self-test: TCP to self FAILED (mode=0x%02X, ip=%s)",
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
static void collectRequestHeaders();

// ---------------------------------------------------------------------------
static void startApFallback(const __FlashStringHelper* reason) {
    if (g_apActive) return;

    // SSID строим из трёх последних октетов MAC-адреса без разделителей:
    // "02:00:00:01:02:03" -> "Thermostat-010203".
    // Двоеточия в SSID допустимы, но мешают вводить имя вручную с телефона.
    const String mac = WiFi.macAddress();
    const char*  p   = mac.c_str();
    const size_t n   = mac.length();
    const size_t from = (n >= 9) ? 9 : 0;      // пропускаем первые 3 октета

    char digits[8] = {0};
    size_t o = 0;
    for (size_t i = from; i < n && o + 1 < sizeof(digits); i++) {
        if (p[i] != ':' && p[i] != '-') digits[o++] = p[i];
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

    // ВАЖЕН ПОРЯДОК: softAPConfig() ДО softAP(). При обратном порядке
    // точка доступа поднимается со старым IP, а адрес меняется уже после,
    // из-за чего часть соединений (в т.ч. TCP) может не доходить.
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAPConfig(IPAddress(TH_WIFI_AP_IP), IPAddress(TH_WIFI_AP_IP),
                      IPAddress(TH_WIFI_AP_MASK));
    const bool ok = WiFi.softAP(g_apSsid, g_apPassword, g_apChannel);
    if (!ok) {
        logError(F("AP fallback: softAP failed"));
        WiFi.mode(WIFI_STA);        // возвращаемся в исходный режим
        return;
    }

    g_apActive = true;
    g_apOnSinceMs = millis();
    logPrint(tlog::LVL_WARN, "AP fallback ON: ssid=\"%s\" ip=192.168.4.1 (%s)",
             g_apSsid, reason ? reason : F(""));
    // [BUG-004] Пароль печатается в Serial: он уникален для
    // микросхемы, иначе пользователь не смог
    // подключиться к своему AP.
    logPrint(tlog::LVL_WARN, "AP password: %s", g_apPassword);
    logPrint(tlog::LVL_WARN, "API token REQUIRED for write ops (PUT/POST)");

    // ВАЖНО: пересоздаём серверы ПОСЛЕ подъёма точки доступа.
    // У ESP8266 listening-сокет, созданный до полной инициализации AP,
    // не привязывается к сетевому интерфейсу точки: устройство пингуется,
    // но ни один TCP-порт не отвечает. Смена режима Wi-Fi пересоздаёт
    // сетевой стек, поэтому серверы должны быть подняты заново.
    g_server.stop();
    g_server.begin();
    collectRequestHeaders();
    g_ws.stop();
    g_ws.begin(WebSocketServer::WS_PORT);
    g_serverMode = (uint8_t)WiFi.getMode();

    // mDNS в AP-режиме не рассчитываем: он работает в пределах одного
    // L2-сегмента, а AP — отдельный. В UI показываем IP явно.
}

// ---------------------------------------------------------------------------
//  Выключение точки доступа
//
//  Обратная операция к startApFallback(). Вызывается, когда термостат
//  устойчиво подключен к роутеру: держать точку доступа без надобности
//  незачем — она только маячит в списке сетей телефона.
//
//  softAPdisconnect(true) гасит точку, не трогая STA. Явный WiFi.mode(WIFI_STA)
//  нужен, чтобы WiFi.getMode() вернул реальное значение и ensureServers()
//  заметил смену режима. Порядок тот же, что при подъёме: сначала режим,
//  потом пересоздание серверов, потому что смена режима рвёт сетевой стек
//  и поднятые ранее сокеты перестают принимать соединения.
// ---------------------------------------------------------------------------
static void stopApFallback() {
    if (!g_apActive) return;
    g_apActive = false;

    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    logWarn(F("AP fallback OFF (connected to STA network)"));

    g_server.stop();
    g_server.begin();
    collectRequestHeaders();
    g_ws.stop();
    g_ws.begin(WebSocketServer::WS_PORT);
    g_serverMode = (uint8_t)WiFi.getMode();
}

// ---------------------------------------------------------------------------
static void wifiTick(uint32_t nowMs) {
    const wl_status_t st = WiFi.status();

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
            logWarn(F("AP: user-held access point released"));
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
    // Задержки на подъёме нет намеренно: TH_WIFI_AP_FAIL_AFTER_MS (200 с) уже
    // удаляли, потому что устройство на это время «пропадало».
    // Если точки ещё нет, поднимаем её немедленно — пауза на подъёме и есть
    // то «пропадание», которое уже удаляли. Задержка действует только на
    // ПЕРЕподъём: точка остаётся живой через кратковременный обрыв сети.
    if (g_apForced || !g_apActive ||
        (uint32_t)(nowMs - g_apOnSinceMs) >= TH_WIFI_AP_ON_GRACE_MS) {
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
            logPrint(tlog::LVL_WARN, "WiFi connect timeout #%u to \"%s\": %s (code %d)",
                     (unsigned)g_staFailCount, g_ssid,
                     wlStatusName(g_lastStatus), (int)g_lastStatus);
            WiFi.disconnect();
            g_wifiState = WST_IDLE;
        }
        ledTick(nowMs);
        return;
    }

    if ((uint32_t)(nowMs - g_wifiAttemptMs) < TH_WIFI_RETRY_MS) { ledTick(nowMs); return; }

    g_wifiAttemptMs     = nowMs;
    g_wifiConnectStartMs = nowMs;   // ОБЯЗАТЕЛЬНО: отсчёт таймаута идёт отсюда
    g_wifiState         = WST_CONNECTING;
    if (g_staFirstFailMs == 0) g_staFirstFailMs = nowMs;
    logPrint(tlog::LVL_INFO, "WiFi connecting to \"%s\" (known channel %u, not forced)...",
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
static char     g_wsBuf[384];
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
    j.add(",\"ph\":");   j.raw(s.backupHeatingPhase ? "\"H\"" : "\"C\"");
    j.add(",\"pd\":%u",  (unsigned)s.phaseDurationSeconds);
    j.add(",\"pe\":%u",  (unsigned)s.phaseElapsedSeconds);
    j.add(",\"pr\":%u",  (unsigned)s.phaseRemainingSeconds);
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
    // [A-L5] Причины принудительного выключения реле приходят в живом кадре.
    // Раньше forcedOff/otaLocked жили только в 30-секундном снимке, и при живом
    // WebSocket интерфейс до 30 секунд показывал «реле выключено» без причины
    // — а это ровно то состояние, в котором пользователь ищет ответ.
    j.add(",\"fo\":");    j.raw(s.forcedOff ? "true" : "false");
    j.add(",\"ol\":");    j.raw(safety::otaLocked() ? "true" : "false");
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
    j.add("}");

    // [A-L17] Переполнение g_wsBuf раньше не обнаруживалось: обрезанный
    // кадр уходил клиенту целиком и просто молча игнорировался в браузере —
    // выглядело бы как «устройство перестало обновлять интерфейс».
    // Теперь такой кадр не отправляется, а причина печатается в журнал.
    if (j.overflow()) {
        logError(F("WS: message overflow, frame skipped"));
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
// ---------------------------------------------------------------------------
enum ScanState : uint8_t { SCAN_IDLE = 0, SCAN_RUNNING, SCAN_DONE };
static ScanState g_scanState   = SCAN_IDLE;
static bool      g_scanRequested = false;   // ждёт старта в следующем loop()
static uint32_t   g_scanStartMs = 0;
static int        g_scanCount   = 0;
static bool       g_scanTimeout = false;
static bool       g_resultFresh = false;    // результат готов и ещё актуален
static uint32_t   g_resultMs    = 0;
static uint8_t    g_resultCh[16] = {0};     // каналы найденных сетей

#define TH_WIFI_SCAN_KEEP_MS  30000UL

static void wifiScanTick(uint32_t nowMs) {
    // Старт отложен на следующий проход цикла: ответ HTTP должен уйти
    // ДО того, как радио уйдёт на сканирование.
    if (g_scanRequested && g_scanState == SCAN_IDLE) {
        g_scanRequested = false;
        g_scanTimeout   = false;
        g_scanCount     = 0;
        g_resultFresh   = false;
        g_scanState     = SCAN_RUNNING;
        g_scanStartMs   = nowMs;
        WiFi.scanDelete();          // освобождаем память прошлого скана
        logPrint(tlog::LVL_INFO, "WiFi scan started (mode=0x%02X)", (unsigned)WiFi.getMode());
        WiFi.scanNetworks(/*async=*/true, /*show_hidden=*/false);
        return;
    }

    // Результат протухает — следующий запрос запустит новый скан.
    if (g_resultFresh && (uint32_t)(nowMs - g_resultMs) > TH_WIFI_SCAN_KEEP_MS) {
        g_resultFresh = false;
    }

    if (g_scanState != SCAN_RUNNING) return;

    const int done = WiFi.scanComplete();
    if (done >= 0) {
        g_scanCount = done;
        g_scanState = SCAN_DONE;
        g_resultFresh = true;
        g_resultMs    = nowMs;
        for (int i = 0; i < done && i < 16; i++) g_resultCh[i] = (uint8_t)WiFi.channel(i);
        logPrint(tlog::LVL_INFO, "WiFi scan done: %d network(s)", done);
        return;
    }
    // Скан может «зависнуть»: при активной точке доступа чип переключает
    // канал, и если STA не видит ни одной сети, скан не завершается.
    if ((uint32_t)(nowMs - g_scanStartMs) > TH_WIFI_SCAN_TIMEOUT_MS) {
        WiFi.scanDelete();
        g_scanCount   = 0;
        g_scanTimeout = true;
        g_scanState   = SCAN_DONE;
        g_resultFresh = true;
        g_resultMs    = nowMs;
        logWarn(F("WiFi scan timeout (AP may interfere)"));
    }
}

// ===========================================================================
//  REST API
// ===========================================================================
static char g_jsonBuf[2048];

static void sendJson(const char* json) {
    g_server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    g_server.sendHeader("Pragma", "no-cache");
    g_server.send(200, "application/json; charset=utf-8", json);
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
    const bool ok = auth::authorized(g_server.hasHeader(TH_AUTH_HEADER)
                                         ? g_server.header(TH_AUTH_HEADER).c_str()
                                         : nullptr,
                                     g_server.uri().c_str());
    if (!ok) {
        g_server.sendHeader("WWW-Authenticate", "Token realm=\"Thermostat\"");
        g_server.send(401, "application/json",
                      "{\"ok\":false,\"error\":\"unauthorized\","
                      "\"hint\":\"send X-Auth-Token header, see Serial log\"}");
        return false;
    }

    if (!auth::csrfOk(g_server.hasHeader("Origin")
                          ? g_server.header("Origin").c_str() : nullptr,
                      g_server.hasHeader("Host")
                          ? g_server.header("Host").c_str() : nullptr)) {
        logPrint(tlog::LVL_WARN, "CSRF: rejected %s from Origin=%s",
                 g_server.uri().c_str(),
                 g_server.hasHeader("Origin") ? g_server.header("Origin").c_str() : "");
        g_server.send(403, "application/json",
                      "{\"ok\":false,\"error\":\"forbidden origin\"}");
        return false;
    }
    return true;
}

static void handleWifiScan() {
    logRequest(g_server.uri().c_str());

    // Нет свежего результата и скан не идёт -> ставим ЗАПРОС на запуск.
    // Сам запуск выполнит wifiScanTick() на следующем проходе loop(),
    // то есть уже ПОСЛЕ того, как этот ответ уйдёт клиенту.
    if (g_scanState == SCAN_IDLE && !g_resultFresh) {
        g_scanRequested = true;

        Json j;
        j.begin(g_jsonBuf, sizeof(g_jsonBuf));
        j.add("{\"scanning\":true,\"started\":true}");
        g_server.send(202, "application/json", j.c_str());
        return;
    }

    if (g_scanState == SCAN_RUNNING) {
        Json j;
        j.begin(g_jsonBuf, sizeof(g_jsonBuf));
        j.add("{\"scanning\":true,\"started\":false}");
        g_server.send(202, "application/json", j.c_str());
        return;
    }

    // Готов результат -> отдаём его. Результат остаётся в кэше на 30 с,
    // поэтому повторный запрос тоже получит данные, даже если первый
    // ответ потерялся из-за помех от сканирования.
    const int  n       = g_scanTimeout ? 0 : g_scanCount;
    const bool timeout = g_scanTimeout;

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"scanning\":false,\"count\":%d", n);
    if (timeout) j.add(",\"error\":\"scan timeout\"");
    j.add(",\"networks\":[");
    for (int i = 0; i < n; i++) {
        if (i) j.ch(',');
        j.add("{\"ssid\":");
        j.str(WiFi.SSID(i).c_str());
        j.add(",\"rssi\":%d,\"secure\":%d,\"channel\":%d}", (int)WiFi.RSSI(i),
              (WiFi.encryptionType(i) != ENC_TYPE_NONE) ? 1 : 0,
              (i < 16) ? (int)g_resultCh[i] : (int)WiFi.channel(i));
    }
    j.add("]}");
    g_resultFresh = false;
    g_scanState   = SCAN_IDLE;
    sendJson(j.c_str());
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
    logPrint(tlog::LVL_INFO, "HTTP %s from %s (mode=0x%02X)", uri,
             g_server.client().remoteIP().toString().c_str(),
             (unsigned)WiFi.getMode());
}

// --- GET /api/ping: простейшая проверка доступности сервера ---
static void handlePing() {
    logRequest(g_server.uri().c_str());
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"pong\":true,\"uptime\":%u,\"mode\":%u,\"ip\":\"%s\"}",
          (unsigned)(millis() / 1000UL), (unsigned)WiFi.getMode(),
          WiFi.getMode() == WIFI_AP_STA ? "192.168.4.1"
              : WiFi.localIP().toString().c_str());
    sendJson(j.c_str());
}

// Сборка полного снимка состояния для GET /api/status.
//
// Раньше тот же документ планировалось отдавать и по WebSocket сразу после
// рукопожатия, но кадр в 1675 байт не проходит через окно отправки сокета
// ESP8266 (измерено: 778..1072 байта) — см. комментарий у kWsRefreshHint.
// Теперь устройство просит клиента обновиться, и снимок приходит обычным
// GET, который потоковая отдача разбивает на порции.
//
// Возвращает false при переполнении буфера — молча отдавать обрезанный
// JSON нельзя, клиент его просто не разберёт.
static bool buildStatusJson(char* out, size_t cap) {
    StatusSnapshot s;
    api().snapshot(s);

    char t0[20], t1[20], cs[20], lh[20], lc[20];
    char dur[20], pd[20], pe[20], pr[20], eh[20], ec[20];
    fmtRom(t0, sizeof(t0), s.rom0);
    fmtRom(t1, sizeof(t1), s.rom1);
    fmtDuration(cs, sizeof(cs), s.currentCycleSeconds);
    fmtDuration(lh, sizeof(lh), s.lastHeatingSeconds);
    fmtDuration(lc, sizeof(lc), s.lastCoolingSeconds);
    fmtDuration(pd, sizeof(pd), s.phaseDurationSeconds);
    fmtDuration(pe, sizeof(pe), s.phaseElapsedSeconds);
    fmtDuration(pr, sizeof(pr), s.phaseRemainingSeconds);
    fmtDuration(eh, sizeof(eh), s.estimatedHeatingSeconds);
    fmtDuration(ec, sizeof(ec), s.estimatedCoolingSeconds);
    fmtDuration(dur, sizeof(dur), s.interruptedCycleSeconds);

    Json j;
    j.begin(out, cap);
    j.add("{\"mode\":");            j.str(s.modeName);
    j.add(",\"modeCode\":%u", (unsigned)s.mode);
    // [8.3 п.5] Причина перехода. Без неё интерфейс выбирал текст тоста по
    // самому режиму, и ложный трип stuck-детектора был неотличим от отказа
    // шины: оба показывали «оба датчика недоступны». Именно это скрыло
    // причину сбоя до 30.09.2026.
    j.add(",\"lastReason\":%u", (unsigned)s.lastReason);
    j.add(",\"temperature\":");     j.addF(s.temperature, 2);
    j.add(",\"temperatureValid\":");j.raw(s.temperatureValid ? "true" : "false");
    j.add(",\"filteredTemperature\":"); j.addF(s.filteredTemperature, 2);
    j.add(",\"setpoint\":");        j.addF(s.setpoint, 2);
    j.add(",\"hysteresis\":");      j.addF(s.hysteresis, 2);
    j.add(",\"k\":");               j.addF(s.k, 2);
    j.add(",\"relay\":");           j.raw(s.relay ? "true" : "false");
    j.add(",\"relayForcedOff\":");  j.raw(s.forcedOff ? "true" : "false");
    // [BUG-016] Без этого поля интерфейс не видел причину выключенного
    // реле при открытой странице обновления: safety::locked() включает и
    // блокировку OTA, но наружу отдавался только forcedOff (watchdog).
    j.add(",\"otaLocked\":");       j.raw(safety::otaLocked() ? "true" : "false");
    j.add(",\"autoMode\":");        j.raw(s.autoMode ? "true" : "false");
    j.add(",\"sensor0\":");         j.raw(s.sensor0Valid ? "true" : "false");
    j.add(",\"sensor1\":");         j.raw(s.sensor1Valid ? "true" : "false");
    j.add(",\"currentCycleSeconds\":%u", (unsigned)s.currentCycleSeconds);
    j.add(",\"lastHeatingSeconds\":%u",  (unsigned)s.lastHeatingSeconds);
    j.add(",\"lastCoolingSeconds\":%u",   (unsigned)s.lastCoolingSeconds);
    // [A-L2] recoverySamples и recovering продублированы на верхнем уровне.
    // Раньше значения жили только внутри sensors{}, а интерфейс читал именно
    // верхний уровень, из-за чего строка восстановления не появлялась ни при
    // живом WebSocket, ни при загрузке страницы из кэша. Внутри sensors{}
    // оставлены: там они часть описания датчиков.
    j.add(",\"recoverySamples\":%u", (unsigned)s.recoverySamples);
    j.add(",\"recovering\":");  j.raw(s.recovering ? "true" : "false");
    // [A-H1] Расхождение датчиков. outlierChannel — номер исключённого канала,
    // -1 означает, что усредняются оба.
    j.add(",\"divergenceSeconds\":%u", (unsigned)s.divergenceSeconds);
    j.add(",\"outlierChannel\":%d", (int)((int8_t)s.outlierChannel));

    // --- расширенная часть ---
    j.add(",\"currentCycle\":");    j.str(cs);
    j.add(",\"lastHeating\":");     j.str(lh);
    j.add(",\"lastCooling\":");     j.str(lc);
    j.add(",\"interruptedCycleSeconds\":%u", (unsigned)s.interruptedCycleSeconds);
    j.add(",\"interruptedCycle\":"); j.str(dur);
    // [8.3 п.6] Время, потерянное на аварийных переходах. Отдельная величина:
    // interruptedCycleSeconds относится к прошлой сессии (из NVS), а это —
    // к текущей, и в историю циклов оно не попадает.
    j.add(",\"lostCycleSeconds\":%u", (unsigned)s.lostCycleSeconds);
    // [8.3 п.7] Диагностика stuck-детектора: ложные срабатывания и
    // подтверждённые залипания видны по отдельности.
    j.add(",\"stuckTrips\":%u", (unsigned)s.stuckTrips);
    j.add(",\"stuckFalseAlarms\":%u", (unsigned)s.stuckFalseAlarms);
    j.add(",\"stuckVerifying\":"); j.raw(s.stuckVerifying ? "true" : "false");
    // [8.3 п.2] Текущая длина серии тиков без измерений.
    j.add(",\"noReadingTicks\":%u", (unsigned)s.noReadingTicks);
    // [8.3 п.4] Перезапуски датчика — третья неисправность, ранее невидимая.
    j.add(",\"powerOnResets\":%u", (unsigned)s.powerOnResets);

    j.add(",\"sensors\":{");
    j.kvS("rom0", s.sensor0HasAddr ? t0 : "");
    j.kvB("online0", s.sensor0Online);
    j.kvB("valid0",  s.sensor0Valid);
    j.kv("raw0", s.sensor0Temperature, 2);
    j.kv("filtered0", s.sensor0Filtered, 2);
    j.kv("failures0", (int)s.sensor0Failures, 0);
    j.kvS("rom1", s.sensor1HasAddr ? t1 : "");
    j.kvB("online1", s.sensor1Online);
    j.kvB("valid1",  s.sensor1Valid);
    j.kv("raw1", s.sensor1Temperature, 2);
    j.kv("filtered1", s.sensor1Filtered, 2);
    j.kv("failures1", (int)s.sensor1Failures, 0);
    j.kv("onlineCount", (int)s.onlineCount, 0);
    j.kvU("recoverySamples", s.recoverySamples);
    j.kvB("recovering", s.recovering);
    j.kvB("skipFilters", s.skipFilters);
    j.kvU("crcErrors", s.crcErrors);
    // [A-L12] Обрыв шины отделён от повреждения данных.
    j.kvU("busErrors", s.busErrors);
    j.add("}");

    // --- резервный режим ---
    j.add(",\"backup\":{");
    j.kvB("available", s.backupAvailable);
    j.kvS("phase", s.backupHeatingPhase ? "HEATING" : "COOLING");
    j.kvS("phaseDuration", pd);
    j.kvS("phaseElapsed", pe);
    j.kvS("phaseRemaining", pr);
    j.kvS("estimatedHeating", eh);
    j.kvS("estimatedCooling", ec);
    j.kvU("estimatedHeatingSeconds", s.estimatedHeatingSeconds);
    j.kvU("estimatedCoolingSeconds",  s.estimatedCoolingSeconds);
    j.add("}");

    // --- система ---
    j.add(",\"system\":{");
    j.kvS("firmware", TH_FIRMWARE_VERSION);
    // [DEBUG] Время компиляции прошивки. Нужно на время отладки, чтобы
    // по интерфейсу было видно, какая прошивка реально стоит: вкладка,
    // открытая до прошивки, продолжает работать со старым интерфейсом и
    // выглядит как «правка не помогла».
    j.kvS("buildTime", TH_BUILD_TIME);
    j.kvS("device", TH_DEVICE_MODEL);
    j.kvS("mdns", g_host);
    j.kvU("uptimeSeconds", s.uptimeSeconds);
    j.kvU("freeHeap", s.freeHeap);
    // [BUG-034] Занятость слотов WebSocket. При нехватке вкладка молча
    // уходит в опрос, и по одному индикатору «polling» нельзя понять:
    // устройство занято или с ним что-то не так. Число снимает вопрос.
    j.kvU("wsClients", g_ws.clientCount());
    j.kvU("wsSlots", WebSocketServer::MAX_CLIENTS);
    j.kvU("relayChanges", s.relayChanges);
    j.kvB("nvsHealthy", s.nvsHealthy);
    j.kvU("nvsDropped", s.nvsDropped);
    j.kvU("nvsWrites", s.nvsWrites);
    j.kvU("nvsErases", s.nvsErases);
    j.kvU("nvsRotations", s.nvsRotations);
    j.kvB("settingsDirty", s.settingsDirty);
    j.kvU("settingsSaves", s.settingsSaveCount);
    j.kvU("cycleSaves", s.cycleSaveCount);
    // [8.3 п.4, п.7] Диагностика датчиков и stuck-детектора. Считается из
    // полного снимка раз в 30 с, а не в живом кадре: это материал для разбора
    // на стенде, а не для показа в реальном времени, и в кадре 384 байта.
    //
    // powerOnResets выделен отдельно от crcErrors и busErrors: по
    // OPEN_ISSUES §8.4 это третья, самостоятельная неисправность (датчик
    // перезапустился из-за просадки питания), а раньше она не учитывалась
    // ни в одном счётчике и была невидима.
    j.add(",\"diagnostics\":{");
    j.kvU("crcErrors", s.crcErrors);
    j.kvU("busErrors", s.busErrors);
    j.kvU("powerOnResets", s.powerOnResets);
    j.kvU("stuckTrips", s.stuckTrips);
    j.kvU("stuckFalseAlarms", s.stuckFalseAlarms);
    j.add("}");
    j.add("}");   // закрывает "system" — без этой скобки объект не
                  // закрывался, и весь /api/status уезжал битым: wifi
                  // оказывался вложен в system, а корень не закрывался.
                  // Буфер не переполнялся (1893 < 2048), поэтому защита
                  // Json::overflow() молчала, и клиент получал невалидный
                  // JSON вместо внятной ошибки.

    j.add(",\"wifi\":{");
    j.kvB("connected", api().networkConnected());
    j.kv("rssi", (int)api().networkRssi(), 0);
    j.kvS("ip", api().networkIp());
    j.kvS("mac", api().networkMac());
    j.kvS("ssid", g_ssid);
    // [BUG-004] Имя mDNS нужно и здесь: карточка «Система» в интерфейсе
    // заполняется из блока wifi ответа /api/status, а не из /api/wifi. Без
    // этого поля UI рисовал «http://undefined.local».
    j.kvS("mdns", g_host);
    j.kvB("apActive", g_apActive);
    j.kvS("apSsid", g_apSsid);
    j.kvS("apIp", "192.168.4.1");
    // [A-L13] Пароля точки доступа здесь больше нет. Раньше он отдавался
    // открытым GET при включённой AP, то есть ЛЮБОЙ клиент в сети мог его
    // прочитать и подключиться к аварийной точке. Раньше это считалось
    // допустимым («если точки нет, пароля и не существует»), но сама точка
    // существует постоянно: сначала поднимается как аварийный вход, а потом
    // может удерживаться кнопкой «Изменить сеть».
    //
    // Пароль остаётся там, где клиент уже доказал право им распоряжаться:
    // POST /api/ap/enable (с токеном) и Serial при подъёме точки.
    j.kvS("wlStatus", wlStatusName(g_lastStatus));
    j.kvU("fails", g_staFailCount);
    j.add("}");

    j.add("}");

    // [A-L18] Переполнение буфера раньше проглатывалось молча: клиент
    // получал обрезанный JSON, не мог его разобрать и решал, что устройство
    // «сломалось». Возвращаем false — вызывающий отдаст явную ошибку, и по
    // журналу сразу видно, что документ не помещается.
    if (j.overflow()) {
        logPrint(tlog::LVL_ERROR, "status: JSON overflow (%u of %u bytes)",
                 (unsigned)j.size(), (unsigned)j.capacity());
        return false;
    }
    return true;
}

// --- GET /api/status ---
static void handleStatus() {
    if (!buildStatusJson(g_jsonBuf, sizeof(g_jsonBuf))) {
        g_server.send(503, "application/json",
                      "{\"ok\":false,\"error\":\"buffer\"}");
        return;
    }
    sendJson(g_jsonBuf);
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
// [A-M8] ТЕЛО БУФЕРИЗУЕТСЯ ЯДРОМ ДО ВЫЗОВА ОБРАБОТЧИКА.
//
// Проверено по исходникам ядра 3.1.2 (ESP8266WebServer/src/Parsing-impl.h,
// _parseRequest): для POST/PUT тело целиком читается в кучевую String
// (readBytesWithTimeout -> sendSize) ВНУТРИ разбора запроса, а обработчик
// маршрута вызывается после. Значит проверка «длина > 1024 -> 413» ниже
// срабатывает после того, как память уже израсходована, и не защищает heap.
//
// Ранний отказ по Content-Length средствами этого модуля НЕВОЗМОЖЕН:
//   * хук addHook() вызывается ДО разбора заголовков, поэтому длину тела он
//     не видит вовсе;
//   * переопределить разбор запроса нельзя, не патча ядро;
//   * собственный обработчик тоже бесполезен — тело к нему уже пришло.
//
// Что всё же сделано в доступных границах:
//   * объявленный Content-Length читается (добавлен в collectRequestHeaders())
//     и попадает в журнал вместе с реально принятым размером — то есть
//     факт попытки крупной выгрузки виден сразу;
//   * при превышении лимита клиент получает 413, а тело не разбирается;
//   * HTTP_MAX_POST_WAIT ядра (5000 мс) ограничивает время чтения тела, то
//     есть клиент не может держать петлю дольше этого времени.
//
// Остаточный риск: тело до 1 МБ (предел _maxUriLength/памяти) может исчерпать
// heap. Устранение требует правки ядра ESP8266WebServer, то есть патча
// платформы. Способ проверки на стенде: curl -X PUT --data-binary @10mb.bin
// http://<ip>/api/settings — ожидаемый результат теперь «устройство перезагружается
// (abort при нехватке памяти)», а не «устройство отвечает 413».
static void handlePutSettings() {
    // [BUG-003] Авторизация ДО logRequest и разбора тела:
    // неауторизованный запрос не должен ни доходить
    // до парсера, ни попадать в лог как обычный.
    if (!requireAuth()) return;
    logRequest(g_server.uri().c_str());
    if (!g_server.hasArg("plain")) {
        // [BUG-012] Раньше здесь стояли ДВА ответа: sendJson() уже
        // отправил 200 с телом, а следом g_server.send(400, ...) сал
        // второй статус и второе тело: клиент получал
        // испорченный HTTP-ответ. Теперь ответ ровно один.
        g_server.send(400, "application/json",
                      "{\"ok\":false,\"error\":\"empty body\"}");
        return;
    }

    // [A-L14] Ссылка, а не копия. arg() возвращает const String&, но
    // `const String body` создавал ПОЛНУЮ копию тела в куче на каждый PUT —
    // то есть до 1 КБ временной памяти, которой на ESP8266 и так мало.
    // Тело разбирается ниже синхронно, аргумент живёт до конца обработчика.
    const String& body = g_server.arg("plain");
    logPrint(tlog::LVL_DEBUG, "PUT /api/settings: declared %d, received %u bytes",
             g_server.hasHeader("Content-Length")
                 ? g_server.header("Content-Length").toInt() : -1,
             (unsigned)body.length());
    if (body.length() > TH_HTTP_MAX_BODY) {
        logPrint(tlog::LVL_WARN, "PUT /api/settings: body %u bytes > %u, rejected",
                 (unsigned)body.length(), (unsigned)TH_HTTP_MAX_BODY);
        g_server.send(413, "application/json", "{\"ok\":false,\"error\":\"body too large\"}");
        return;
    }

    ParsedSettings p;
    char err[64] = {0};
    if (!ThermostatApi::parseSettingsJson(body.c_str(), body.length(), p, err, sizeof(err))) {
        Json j;
        j.begin(g_jsonBuf, sizeof(g_jsonBuf));
        j.add("{\"ok\":false,\"error\":"); j.str(err[0] ? err : "parse error"); j.add("}");
        g_server.send(400, "application/json", j.c_str());
        return;
    }

    // Всё изменение идёт ЧЕРЕЗ Thermostat API. Прямого доступа к
    // внутренним переменным регулятора у Web-слоя нет.
    if (p.hasSetpoint)   api().setSetpoint(p.setpoint);
    if (p.hasHysteresis) api().setHysteresis(p.hysteresis);
    if (p.hasK)         api().setK(p.k);
    if (p.hasAutoMode)   api().setAutoMode(p.autoMode);
    // Ключ "password" в теле запроса означает «пароль задаём заново».
    // Его отсутствие — «оставить прежний»: UI не показывает сохранённый
    // пароль, иначе пустое поле затирало бы рабочий пароль в NVS.
    if (p.hasWifi) {
        api().setWifi(p.ssid, p.hasPassword ? p.password : nullptr,
                      p.hostname, p.staChannel);
    }

    // [BUG-004] Ответ отправляем ДО переподключения. Раньше WiFi.disconnect()
    // стоял выше по тексту, то есть соединение рвалось раньше, чем уходил
    // ответ: клиент получал сетевую ошибку (таймаут), хотя настройки уже
    // были применены. В UI это выглядело как «Ошибка сохранения» при
    // фактически успешном сохранении.
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"ok\":true,\"settings\":{");
    j.kv("setpoint", settings().setpoint(), 2);
    j.kv("hysteresis", settings().hysteresis(), 2);
    j.kv("k", settings().k(), 2);
    j.kvB("autoMode", settings().autoMode());
    j.add("},\"note\":\"saved to flash after 5 s of idle\"}");
    sendJson(j.c_str());

    // Если изменились сетевые настройки — перечитать и переподключиться.
    if (p.hasWifi) {
        // Даём ответу уйти в сеть до разрыва. Тот же приём, что в коде
        // успешной прошивки: без паузы браузер показывает ошибку при заведомо
        // успешной операции. Здесь пауза меньше, потому что ответ уже мал.
        g_server.client().flush();
        delay(50);

        settings().getNetwork(g_ssid, sizeof(g_ssid), g_pass, sizeof(g_pass), g_host, sizeof(g_host));
        g_wifiState      = WST_IDLE;
        g_wifiAttemptMs  = 0;
        g_staFirstFailMs = 0;
        g_staFailCount   = 0;
        g_lastStatus     = WL_IDLE_STATUS;

        // Сбрасываем и публичное состояние сети. Раньше здесь менялся только
        // внутренний g_wifiState, а api().setNetworkInfo(false) не вызывался,
        // поэтому UI и heartbeat продолжали показывать «подключено»,
        // хотя STA не подключался вовсе. Термостат при этом работал верно —
        // врали только показания.
        api().setNetworkInfo(false, 0, "", "");
        g_ip[0] = '\0';

        // Канал из UI сохраняем только как справочное значение для отчёта
        // и подсказки. Принудительно переводить на него точку доступа нельзя:
        // если значение устарело, AP уйдёт не на тот канал и связь с
        // роутером будет рваться. Реальный канал выравнивается по факту
        // подключения в onWifiConnected().
        g_staChannel = (p.staChannel >= 1 && p.staChannel <= 13) ? p.staChannel : 1;

        WiFi.disconnect();
    }
}

// --- GET /api/sensors ---
static void handleSensors() {
    logRequest(g_server.uri().c_str());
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
        j.add("}");
    }
    j.add("],\"recoverySamples\":%u", (unsigned)thermostat().recoverySamples());
    j.kvB("recovering", thermostat().recoveryInProgress());
    j.kvB("skipFilters", sensors().skipFilters());
    j.kvU("crcErrors", sensors().crcErrors());
    // [A-L12] Обрыв шины отделён от повреждения данных.
    j.kvU("busErrors", sensors().busErrors());
    // [8.3 п.4] Перезапуски датчика (85 °C вне стартового окна).
    j.kvU("powerOnResets", sensors().powerOnResets());
    // [8.3 п.7] Счётчики stuck-детектора: falseAlarms против trips.
    j.kvU("stuckTrips", thermostat().stuckTrips());
    j.kvU("stuckFalseAlarms", thermostat().stuckFalseAlarms());
    j.kvB("stuckVerifying", thermostat().stuckVerifying());
    j.add("}");
    sendJson(j.c_str());
}

// --- GET /api/history ---
static void handleHistory() {
    logRequest(g_server.uri().c_str());
    const CycleHistory& h = cycleHistory();
    char lh[20], lc[20], eh[20], ec[20];
    fmtDuration(lh, sizeof(lh), thermostat().lastHeatingSeconds());
    fmtDuration(lc, sizeof(lc), thermostat().lastCoolingSeconds());
    fmtDuration(eh, sizeof(eh), h.estimatedHeating());
    fmtDuration(ec, sizeof(ec), h.estimatedCooling());

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"heating\":[");
    for (uint8_t i = 0; i < h.heatingCount(); i++) {
        if (i) j.ch(',');
        j.add("{\"index\":%u,\"seconds\":%u,\"duration\":\"%u min\"}",
              (unsigned)i, (unsigned)h.heating()[i], (unsigned)(h.heating()[i] / 60));
    }
    j.add("],\"cooling\":[");
    for (uint8_t i = 0; i < h.coolingCount(); i++) {
        if (i) j.ch(',');
        j.add("{\"index\":%u,\"seconds\":%u,\"duration\":\"%u min\"}",
              (unsigned)i, (unsigned)h.cooling()[i], (unsigned)(h.cooling()[i] / 60));
    }
    j.add("],\"counts\":{\"heating\":%u,\"cooling\":%u},",
          (unsigned)h.heatingCount(), (unsigned)h.coolingCount());
    j.add("\"lastHeating\":");   j.str(lh);
    j.add(",\"lastCooling\":"); j.str(lc);
    j.add(",\"estimatedHeating\":"); j.str(eh);
    j.add(",\"estimatedCooling\":"); j.str(ec);
    j.add(",\"estimatedHeatingSeconds\":%u", (unsigned)h.estimatedHeating());
    j.add(",\"estimatedCoolingSeconds\":%u",  (unsigned)h.estimatedCooling());
    j.add(",\"backupAvailable\":"); j.raw(h.hasEnoughForBackup() ? "true" : "false");
    j.add(",\"minCyclesForBackup\":%u", (unsigned)TH_MIN_CYCLES_FOR_BACKUP);
    j.add(",\"weights\":[");
    for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE; i++) {
        if (i) j.ch(',');
        j.add("%u", (unsigned)TH_BACKUP_WEIGHTS[i]);
    }
    j.add("],\"currentCycleSeconds\":%u", (unsigned)thermostat().currentCycleSeconds());
    j.add(",\"interruptedCycleSeconds\":%u", (unsigned)thermostat().interruptedSeconds());
    j.add(",\"rejected\":%u", (unsigned)h.rejected());
    j.add("}");
    sendJson(j.c_str());
}

// --- GET /api/graph ---
static void handleGraph() {
    logRequest(g_server.uri().c_str());
    GraphHistory& g = graphHistory();
    // Точки отдаются компактными массивами: [uptime, raw*100, filt*100, setp*100, relay, mode]
    // Целочисленные сотые градуса экономят ~40% трафика.
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"intervalSec\":%u,\"count\":%u,\"capacity\":%u,\"points\":[",
          (unsigned)(TH_GRAPH_SAMPLE_MS / 1000UL), (unsigned)g.count(), (unsigned)g.capacity());
    // ВАЖНО: счётчик uint16_t, а не uint8_t. Ёмкость кольца 288 > 255,
    // и при uint8_t индекс переполнялся бы на 256 и цикл не закончился бы.
    //
    // [BUG-015] Массив точек отдаётся ПОТОКОМ: на 288 точках документ
    // составляет около 7.9 КБ, что вдвое больше g_jsonBuf[2048]. Раньше
    // переполнение проглатывалось молча и клиент получал обрезанный JSON.
    ChunkedJson out;
    out.begin(j.c_str());
    for (uint16_t i = 0; i < g.count(); i++) {
        GraphPoint p;
        if (!g.get(i, p)) break;
        out.add(i ? ",[%u,%d,%d,%d,%u,%u]" : "[%u,%d,%d,%d,%u,%u]",
                (unsigned)p.ts, (int)p.raw, (int)p.filt,
                (int)p.setp, (unsigned)p.relay, (unsigned)p.mode);
    }
    out.add("]}");
    if (out.overflow()) logError(F("graph: point stream overflow"));
    out.end();          // завершает chunked-ответ
}

// --- GET /api/wifi ---
static void handleWifi() {
    logRequest(g_server.uri().c_str());

    char mdnsUrl[64];
    snprintf(mdnsUrl, sizeof(mdnsUrl), "http://%s.local", g_host);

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
    j.kvB("hasPassword", settings().networkHasPassword());
    j.kvU("fails", g_staFailCount);
    j.kv("staChannel", (int)g_staChannel);
    j.kv("apChannel", (int)g_apChannel);
    j.add("}");
    sendJson(j.c_str());
}

// --- GET /api/graph/history — часовые агрегаты, переживающие перезагрузку
//
// Отдельный маршрут, а не продолжение /api/graph: там лежат 5-минутные
// точки за 24 часа (из ОЗУ), здесь — агрегаты по часам из Flash с
// глубиной до TH_GRAPH_PERSIST_HOURS. Клиент сам решает, какой ряд
// показать, и может переключать период без потери уже загруженного.
static void handleGraphHistory() {
    logRequest(g_server.uri().c_str());
    GraphHistory& g = graphHistory();

    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"intervalSec\":3600,\"count\":%u,\"capacity\":%u,\"saves\":%u,",
          (unsigned)g.persistedCount(), (unsigned)TH_GRAPH_PERSIST_HOURS,
          (unsigned)g.persistCount());
    j.add("\"hours\":[");

    // [A-M2] Порядок ответа перестал совпадать со временем.
    //
    // Страницы пишутся кольцом (writePage_ = (p+1) % 8), а persistedGet()
    // обходит типы записей REC_GRAPH_P0..P7. После первого оборота
    // (8 * 18 ч ≈ 6 суток) и после любой перезагрузки массив выдавался НЕ по
    // времени, а интерфейс соединяет точки линией в порядке массива — то
    // есть рисовал зигзаг через всю историю.
    //
    // Сортируем ИНДЕКСЫ, а не данные: самих агрегатов в ОЗУ нет (они читаются
    // из Flash по запросу), и копия 144 * 10 байт здесь означала бы 1.4 КБ
    // DRAM при бюджете стека ~1.5 КБ. Два статических массива по 288 байт
    // — это всё, что нужно.
    //
    // Агрегат, лежащий в ОЗУ (последний закрытый час), попадает в общий
    // порядок сам: его hourIdx считывается тем же persistedGet().
    static uint16_t s_hourIdx[TH_GRAPH_PERSIST_HOURS];
    static uint16_t s_order[TH_GRAPH_PERSIST_HOURS];

    uint16_t n = g.persistedCount();
    if (n > (uint16_t)TH_GRAPH_PERSIST_HOURS) n = (uint16_t)TH_GRAPH_PERSIST_HOURS;

    bool complete = true;
    uint16_t got  = 0;
    for (; got < n; got++) {
        GraphHour h;
        if (!g.persistedGet(got, h)) { complete = false; break; }
        s_hourIdx[got] = h.hourIdx;
        s_order[got]   = got;
    }
    if (complete) got = n;
    n = got;

    // Сортировка вставками: 144 элемента ≈ 10 тыс. операций, дешевле любого
    // выделения памяти. Устойчивая, порядок одинаковых hourIdx сохраняется.
    gagg::sortByKey(s_order, s_hourIdx, n);

    // [BUG-015] Массив агрегатов (~5.2 КБ на 144 штуки) не помещается
    // в g_jsonBuf[2048], поэтому отдаётся потоком, как уже сделано
    // в handleExport(). Заголовок документа к этому моменту собран в j.
    ChunkedJson out;
    out.begin(j.c_str());
    for (uint16_t i = 0; i < n; i++) {
        GraphHour h;
        if (!g.persistedGet(s_order[i], h)) break;
        const bool noData = (h.avgCenti == INT16_MIN);
        out.add(i ? ",[%u,%d,%d,%d,%u,%u]" : "[%u,%d,%d,%d,%u,%u]",
                (unsigned)h.hourIdx,
                (int)(noData ? 0    : h.avgCenti),
                (int)(noData ? 0    : h.minCenti),
                (int)(noData ? 0    : h.maxCenti),
                (unsigned)h.relaySec,
                noData ? 0u : 1u);
    }
    out.add("]}");
    if (out.overflow()) logError(F("graph/history: point stream overflow"));
    out.end();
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
    // [A-H2] Сверяемся с safety, а не только со своим флагом. Блокировка
    // могла быть уже снята по таймауту, и прежняя проверка `if
    // (g_otaRelayOff) return;` навсегда оставила бы второе открытие
    // /update без блокировки: страница открыта, а реле управляется.
    if (g_otaRelayOff && safety::otaLocked()) return;
    g_otaRelayOff = true;

    // [BUG-002] Ставим блокировку OTA в safety, а не только «гасим реле».
    //
    // Раньше здесь был только safety::relayOff(), то есть watchdog-
    // блокировка. Её снимает rearm(), а он вызывался из handleSensorTick
    // КАЖДУЮ секунду при наличии достоверной температуры — то есть
    // практически сразу. Нагрев возобновлялся прямо во время записи во
    // Flash, несмотря на все обещания в комментариях ниже.
    //
    // safety::otaLock() держится, пока её явно не снимут через
    // POST /api/update/confirm, не истечёт TH_OTA_LOCK_TIMEOUT_MS
    // и не будет успешно прошита прошивка.
    safety::otaLock(true);
    settings().flush();          // не потерять правки, ждущие debounce
    logWarn(F("OTA: relay LOCKED until user confirms (firmware update)"));
}

// [A-H2] Продление срока OTA-блокировки во время загрузки файла.
//
// Вызывается из обработчика потока загрузки на каждой порции. Пока файл
// идёт, снять блокировку нельзя: loop() на устройстве занят записью во
// Flash, и возврат управления нагревателем пришёлся бы именно на этот
// момент. Если связь оборвётся, port upload прекратится, продление
// прекратится тоже, и блокировка снимется по таймауту.
void otaUploadProgress() {
    safety::otaTouch();
}

static void handleUpdatePage() {
    logRequest(g_server.uri().c_str());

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
    String page;
    page.reserve(1900);
    page += F("<!doctype html><html lang=ru><meta charset=utf-8>"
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
              "</style><body><div class=ota><h1>Обновление прошивки</h1>");

    page += F("<div class='box warn'><b>Внимание.</b> Пока открыто это окно, "
              "реле отключено принудительно, чтобы устройство не осталось "
              "с включённым нагревателем без контроля. Закрытие окна "
              "возвращает отопление в обычный режим. При успешной "
              "установке прошивки устройство перезагрузится и управление "
              "возобновится само.</div>");
    page += F("<div class='box'>Текущая прошивка: <b>");
    page += TH_FIRMWARE_VERSION;
    page += F("</b>, устройство: ");
    page += TH_DEVICE_MODEL;
    page += F("</div>");
    page += F("<div class='box'><form method='POST' action='/api/update' "
              "enctype='multipart/form-data'>"
              "<b>Файл прошивки</b> (.bin из .pio/build/esp8266/firmware.bin)"
              "<input type='file' name='firmware' accept='.bin,.bin.gz' required>"
              "<button type='submit'>Установить и перезагрузить</button></form></div>");
    // [BUG-016] Ссылка «Вернуться к термостату» удалена. В модальном окне
    // она делала обычную навигацию, то есть перезагружала всю страницу
    // ради того же, что уже делает кнопка «Закрыть», и не снимала
    // блокировку реле — то есть выглядела безопасным выходом, оставляя
    // отопление выключенным. Закрыть окно теперь снимает блокировку.
    page += F("</div></body></html>");

    g_server.send(200, "text/html; charset=utf-8", page);
}

static void handleUpdatePost() {
    logRequest(g_server.uri().c_str());

    // [BUG-005] Условие успеха — результат Update.end(), а не отсутствие
    // ошибок в обработчике загрузки. Раньше здесь стояло
    // «bool ok = !Update.hasError();», что проверяло не то: обработчик
    // загрузки мог завершиться успешно, ничего не записав (например,
    // из-за отклонённого размера), и устройство всё равно перезагружалось
    // с сообщением «прошивка установлена».
    //
    // Теперь единственный источник истины — Update.getError()/isFinished(),
    // доступные после завершения записи.
    const bool ok = g_otaActive && !Update.hasError() && Update.isFinished();

    if (ok) {
        logWarn(F("OTA: update finished, restarting"));
        // Страница ответа собирается вручную: send() ждёт одну строку, а
        // макрос F() не допускает запятых внутри аргумента.
        g_server.sendHeader("Connection", "close");
        g_server.setContentLength(CONTENT_LENGTH_UNKNOWN);
        g_server.send(200, "text/html; charset=utf-8", "");
        // [A-M7] Клиент мог перестать забирать предыдущие данные. Ждать
        // отправки бессмысленно: устройство всё равно перезагружается, и
        // браузер получит ответ самой страницы. Порог — «не забирает ничего».
        if (g_server.client().availableForWrite() > 0) {
            g_server.sendContent(F("<meta http-equiv=refresh content=8;url=/>"
                                   "<h3>Прошивка установлена. Перезагрузка...</h3>"
                                   "<p>Устройство перезагружается. Блокировка реле "
                                   "снимется при старте, отопление вернётся в "
                                   "обычный режим.</p>"));
            g_server.sendContent_P("", 0);
        } else {
            logWarn(F("OTA: client stalled on result page"));
        }
        // Отключаем клиент и перезагружаемся. delay(100) — единственное
        // исключение из правила «без delay»: без него ответ не успевает
        // уйти в сеть, и браузер покажет ошибку при успешной прошивке.
        g_server.client().stop();
        delay(200);
        ESP.restart();
    }

    // [BUG-016] При отказе устройство НЕ перезагружается, значит блокировка
    // OTA оставалась бы до перезагрузки питания, а снять её из интерфейса
    // было нечем: страница обновления так и не открылась повторно. Раньше
    // это был прямой путь к «отопление выключено навсегда».
    // При успехе снимать не нужно — ESP.restart() обнуляет флаг в
    // safety::begin().
    g_otaRelayOff = false;
    g_otaActive   = false;
    safety::otaLock(false);
    logWarn(F("OTA: relay lock released after failed update"));

    logError(F("OTA: update failed"));
    const String err = Update.getErrorString();
    g_server.send(200, "text/html; charset=utf-8",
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
    logRequest(g_server.uri().c_str());

    g_otaRelayOff = false;
    g_otaActive   = false;

    // [BUG-002] Снимаем ИМЕННО блокировку OTA в safety.
    //
    // Раньше здесь стоял только safety::rearm(), который снимает
    // watchdog-блокировку, но НЕ OTA-блокировку — той просто не
    // существовало. А rearm() в handleSensorTick и так вызывался каждые
    // 1 секунду при наличии достоверной температуры, то есть блокировка
    // «на время прошивки» слетала сама, и нагрев возобновлялся прямо во
    // время записи во Flash.
    //
    // Теперь снять блокировку OTA может только это явное действие
    // пользователя — точно так же, как её ставит только явное открытие
    // страницы обновления.
    safety::otaLock(false);

    logWarn(F("OTA: relay control restored by user"));
    sendJson("{\"ok\":true,\"relayRestored\":true}");
}

// --- GET /api/export — выгрузка настроек и статистики в JSON
//
// Файл скачивается браузером целиком: это самый надёжный способ забрать
// данные перед.factory reset или для архива. Отдаём потоком, не собирая
// весь документ в ОЗУ.
static void handleExport() {
    logRequest(g_server.uri().c_str());

    StatusSnapshot s;
    api().snapshot(s);
    const Settings st = settings().get();
    const CycleHistory& h = cycleHistory();

    g_server.sendHeader("Content-Disposition",
                        "attachment; filename=thermostat-export.json");
    g_server.sendHeader("Cache-Control", "no-store");
    g_server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    g_server.send(200, "application/json; charset=utf-8", "");

    // [A-M9] Буфер в статической памяти: 600 байт на стеке в самом глубоком
    // месте вызова (loop -> handleClient -> обработчик) съедали бы почти
    // половину документированного бюджета стека ~1.5 КБ. Обработчики
    // выполняются последовательно, поэтому общий буфер безопасен.
    static char buf[600];
    bool stalled = false;
    auto emit = [&](const char* fmt, ...) {
        if (stalled) return;
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (n <= 0 || (size_t)n >= sizeof(buf)) return;
        // [A-M7] Обрыв по факту записи, а не по пустому окну — см.
        // подробный комментарий у writeChunked().
        if (!writeChunked(buf, (size_t)n)) {
            logWarn(F("HTTP: export client not draining (write timeout), response aborted"));
            stalled = true;
            g_server.client().stop();
            return;
        }
    };

    emit("{\"firmware\":\"%s\",\"device\":\"%s\",\"uptimeSeconds\":%u,",
         TH_FIRMWARE_VERSION, TH_DEVICE_MODEL, (unsigned)s.uptimeSeconds);

    // --- настройки ---
    emit("\"settings\":{\"setpoint\":%.2f,\"hysteresis\":%.2f,\"k\":%.2f,\"autoMode\":%s,",
         (double)st.setpoint, (double)st.hysteresis, (double)st.k,
         st.autoMode ? "true" : "false");
    emit("\"limits\":{\"setpoint\":[%.2f,%.2f],\"hysteresis\":[%.2f,%.2f],\"k\":[%.2f,%.2f]}},",
         (double)TH_SETPOINT_MIN, (double)TH_SETPOINT_MAX,
         (double)TH_HYSTERESIS_MIN, (double)TH_HYSTERESIS_MAX,
         (double)TH_K_MIN, (double)TH_K_MAX);

    // --- датчики ---
    char rom0[20], rom1[20];
    fmtRom(rom0, sizeof(rom0), s.rom0);
    fmtRom(rom1, sizeof(rom1), s.rom1);
    emit("\"sensors\":[{\"index\":0,\"rom\":\"%s\",\"online\":%s,\"valid\":%s,\"raw\":%.2f,"
         "\"failures\":%u},{\"index\":1,\"rom\":\"%s\",\"online\":%s,\"valid\":%s,\"raw\":%.2f,"
         "\"failures\":%u}],",
         s.sensor0HasAddr ? rom0 : "", s.sensor0Online ? "true" : "false",
         s.sensor0Valid ? "true" : "false", (double)s.sensor0Temperature,
         (unsigned)s.sensor0Failures,
         s.sensor1HasAddr ? rom1 : "", s.sensor1Online ? "true" : "false",
         s.sensor1Valid ? "true" : "false", (double)s.sensor1Temperature,
         (unsigned)s.sensor1Failures);

    // --- история циклов ---
    emit("\"cycles\":{\"heating\":[");
    for (uint8_t i = 0; i < h.heatingCount(); i++) {
        emit("%s%u", i ? "," : "", (unsigned)h.heating()[i]);
    }
    emit("],\"cooling\":[");
    for (uint8_t i = 0; i < h.coolingCount(); i++) {
        emit("%s%u", i ? "," : "", (unsigned)h.cooling()[i]);
    }
    emit("],\"weights\":[");
    for (uint8_t i = 0; i < CYCLE_HISTORY_SIZE; i++) {
        emit("%s%u", i ? "," : "", (unsigned)TH_BACKUP_WEIGHTS[i]);
    }
    emit("],\"estimatedHeating\":%u,\"estimatedCooling\":%u},",
         (unsigned)h.estimatedHeating(), (unsigned)h.estimatedCooling());

    // --- система: счётчики износа Flash ---
    emit("\"system\":{\"nvsWrites\":%u,\"nvsErases\":%u,\"nvsRotations\":%u,"
         "\"settingsSaves\":%u,\"cycleSaves\":%u,\"graphSaves\":%u,"
         "\"crcErrors\":%u,\"busErrors\":%u,\"freeHeap\":%u},",
         (unsigned)s.nvsWrites, (unsigned)s.nvsErases, (unsigned)s.nvsRotations,
         (unsigned)s.settingsSaveCount, (unsigned)s.cycleSaveCount,
         (unsigned)graphHistory().persistCount(), (unsigned)s.crcErrors,
         (unsigned)s.busErrors, (unsigned)s.freeHeap);
    // [5.3] Состояние, которого в выгрузке не было: расхождение датчиков
    // ([A-H1]) и признак OTA-блокировки ([A-H2]). Обе вещи объясняют, почему
    // реле выключено, а выгрузка — это ровно то, что смотрят при разборе.
    // Запятая в конце обязательна: следующий блок начинается с `"mode"`.
    // Впереди запятой НЕ ставится — предыдущий блок `system` уже заканчивается
    // ею, и лишняя даёт `,,`, из-за чего документ перестаёт быть JSON.
    emit("\"sensorsDiverged\":{\"seconds\":%u,\"outlierChannel\":%d},"
         "\"otaLocked\":%s,",
         (unsigned)s.divergenceSeconds, (int)((int8_t)s.outlierChannel),
         safety::otaLocked() ? "true" : "false");
    emit("\"mode\":\"%s\",\"relay\":%s}\n",
         s.modeName, s.relay ? "true" : "false");

    if (!stalled) g_server.sendContent_P("", 0);
}

// --- POST /api/reboot ---
static void handleReboot() {
    // [BUG-003] Перезапуск унаследованся в сети вовсе
    // из любого клиента лани. Без токена удаление
    // отопленным серийом в радиусы, который до этого
    // мог идти по локальной сети.
    if (!requireAuth()) return;
    logRequest(g_server.uri().c_str());
    api().requestReboot();
    g_server.send(202, "application/json", "{\"ok\":true,\"action\":\"reboot\",\"pending\":true}");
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
    logRequest(g_server.uri().c_str());

    g_apForced = true;
    g_apForcedSinceMs = millis();
    startApFallback(F("requested by user to change network"));

    // Показываем адрес и пароль: без них к точке доступа не подключиться.
    // [A-L6] Раньше здесь стояло j.add(g_apSsid) — значение передавалось
    // ФОРМАТНОЙ СТРОКОЙ, то есть любой «%» в значении исказил ответ, а
    // кавычки и обратные слэши не экранировались. Собираем через str(),
    // который экранирует всё корректно.
    Json j;
    j.begin(g_jsonBuf, sizeof(g_jsonBuf));
    j.add("{\"ok\":true,\"apActive\":");
    j.raw(g_apActive ? "true" : "false");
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
    logRequest(g_server.uri().c_str());
    api().requestFactoryReset();
    g_server.send(202, "application/json", "{\"ok\":true,\"action\":\"factory-reset\",\"pending\":true}");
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
// serveFile() не реентерабельна: HTTP-сервер обрабатывает запросы
// последовательно, один за раз, поэтому общий статический буфер безопасен.
static uint8_t g_serveBuf[1400];

static void serveFile(const char* path, const char* contentType) {
    // --- gzip-вариант файла ---
    //
    // Pre-build скрипт scripts/gzip_data.py кладёт рядом с каждым файлом UI
    // его сжатую копию (app.js.gz и т.п.). app.js — 97 КБ в обычном виде и
    // ~26 КБ в gzip: на канале 2.4 ГГц с окном отправки ~1 КБ это разница
    // между «страница грузится раза с двадцатого» и «грузится всегда».
    // Отдаём сжатый вариант только клиенту, который объявил gzip в
    // Accept-Encoding (заголовок собирается в collectRequestHeaders()).
    char realPath[32];
    strncpy(realPath, path, sizeof(realPath) - 1);
    realPath[sizeof(realPath) - 1] = '\0';

    bool gzip = false;
    if (g_server.hasHeader("Accept-Encoding") &&
        strstr(g_server.header("Accept-Encoding").c_str(), "gzip")) {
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
        g_server.send(404, "text/plain", "not found");
        return;
    }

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
    if (g_server.hasArg("v")) {
        g_server.sendHeader("Cache-Control", "public, max-age=31536000, immutable");
    } else {
        g_server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
        g_server.sendHeader("Pragma", "no-cache");
        g_server.sendHeader("Expires", "0");
    }
    if (gzip) {
        g_server.sendHeader("Content-Encoding", "gzip");
        // Иначе кэш браузера/прокси может выдать сжатый вариант клиенту,
        // который gzip не просил, и наоборот.
        g_server.sendHeader("Vary", "Accept-Encoding");
    }

    g_server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    g_server.send(200, contentType, "");

    // [A-M7] Защита от клиента, который перестал забирать ответ.
    //
    // Запись порции ждёт готовности сокета до таймаута клиента — 5 с на
    // порцию. /app.js отдаётся примерно 43 порциями (19 в gzip), так что без
    // обрыва петля могла встать надолго, а петля обслуживает тики регулятора
    // и watchdog. Мёртвый клиент обрывается на первой же недоставленной
    // порции (writeChunked вернёт false), медленный — дописывает порции и
    // получает ответ целиком. См. подробный комментарий у writeChunked().
    size_t n;
    bool   stalled = false;
    while ((n = f.read(g_serveBuf, sizeof(g_serveBuf))) > 0) {
        if (!writeChunked((const char*)g_serveBuf, n)) {
            logPrint(tlog::LVL_WARN,
                     "HTTP: %s client not draining (write timeout), response aborted", path);
            stalled = true;
            break;
        }
    }
    f.close();
    if (stalled) { g_server.client().stop(); return; }
    g_server.sendContent_P("", 0);   // завершение chunked-ответа
}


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
// Вызывается из collectRequestHeaders() при каждом пересоздании сервера.
static void collectRequestHeaders() {
    // Content-Length добавлен для [A-M8]: без него объявленный размер тела
    // неизвестен, и в журнале видно только фактически принятый объём.
    // Accept-Encoding нужен serveFile(): по нему решается, можно ли отдать
    // gzip-вариант статики (app.js.gz и т.п.).
    static const char* keys[] = {TH_AUTH_HEADER, "Origin", "Host", "Content-Length",
                                 "Accept-Encoding"};
    g_server.collectHeaders(keys, sizeof(keys) / sizeof(keys[0]));
}

static void ensureServers() {
    const uint8_t mode = (uint8_t)WiFi.getMode();
    if (mode == g_serverMode) return;

    g_server.stop();
    g_ws.stop();
    g_server.begin();
    collectRequestHeaders();
    g_ws.begin(WebSocketServer::WS_PORT);
    g_serverMode = mode;

    logPrint(tlog::LVL_WARN, "Servers restarted for WiFi mode 0x%02X", (unsigned)mode);
}

// ===========================================================================
//  Инициализация
// ===========================================================================
bool begin() {
    // --- файловая система с Web UI ---
    g_fsMounted = LittleFS.begin();
    if (g_fsMounted) {
        logInfo(F("LittleFS mounted"));
        if (!LittleFS.exists("/index.html")) {
            logWarn(F("LittleFS: /index.html missing - upload with: pio run -t uploadfs"));
        }
    } else {
        logError(F("LittleFS mount failed - Web UI unavailable"));
    }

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
    //   * наружу не торчит ничего, кроме трёх файлов интерфейса.
    if (g_fsMounted) {
        g_server.on("/",           HTTP_GET, []() { serveFile("/index.html", "text/html; charset=utf-8"); });
        g_server.on("/index.html", HTTP_GET, []() { serveFile("/index.html", "text/html; charset=utf-8"); });
        g_server.on("/style.css",   HTTP_GET, []() { serveFile("/style.css",  "text/css; charset=utf-8"); });
        g_server.on("/app.js",      HTTP_GET, []() { serveFile("/app.js",     "application/javascript; charset=utf-8"); });
    } else {
        // Файловой системы нет — отдаём минимальную страницу, чтобы
        // устройство было видно в сети и не выглядело «мёртвым».
        g_server.on("/", HTTP_GET, []() {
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
            g_server.send(200, "text/html; charset=utf-8", page);
        });
    }

    // --- REST API ---
    g_server.on("/api/ping",    HTTP_GET,  handlePing);
    g_server.on("/api/status",   HTTP_GET,  handleStatus);
    g_server.on("/api/settings", HTTP_GET,  handleGetSettings);
    g_server.on("/api/settings", HTTP_PUT,  handlePutSettings);
    g_server.on("/api/settings", HTTP_POST, handlePutSettings);
    g_server.on("/api/sensors",  HTTP_GET,  handleSensors);
    g_server.on("/api/history",  HTTP_GET,  handleHistory);
    g_server.on("/api/graph",    HTTP_GET,  handleGraph);
    g_server.on("/api/graph/history", HTTP_GET, handleGraphHistory);
    g_server.on("/api/export",   HTTP_GET,  handleExport);
    g_server.on("/api/wifi",     HTTP_GET,  handleWifi);
    g_server.on("/api/wifi/scan", HTTP_GET, handleWifiScan);
    g_server.on("/api/wifi/scan", HTTP_POST, handleWifiScan);
    g_server.on("/api/reboot",        HTTP_POST, handleReboot);
    g_server.on("/api/ap/enable",     HTTP_POST, handleApEnable);
    g_server.on("/api/factory-reset", HTTP_POST, handleFactoryReset);

    // --- OTA [SPEC §25] ---
    // GET /update открывает форму и СРАЗУ гасит реле: пока пользователь
    // выбирает файл, отопление уже выключено, а не во время самой записи.
    g_server.on("/update", HTTP_GET, []() {
        // [A-H2] Сначала токен, потом блокировка. Обратный порядок позволял
        // отключить отопление без токена: requireAuth() отвечал 401, но
        // otaPrepare() уже успевал заблокировать реле. Появление срока
        // TH_OTA_LOCK_TIMEOUT_MS ограничило ущерб пятью минутами, но идти
        // по сети без пароля не должно быть достаточно для блокировки
        // нагревателя.
        if (!requireAuth()) return;
        otaPrepare();
        handleUpdatePage();
    });
    // Потоковая загрузка: файл не хранится в ОЗУ целиком, что важно —
    // прошивка занимает ~400 КБ, а свободной кучи после HTTP-сервера
    // столько может не быть.
    g_server.on("/api/update", HTTP_POST,
        []() {
            HTTPUpload& up = g_server.upload();

            // [BUG-005] Приём файла разрешён только после проверки токена.
            // Проверка стоит на первой же ветке: поток загрузки вызывается
            // обработчиком по мере поступления данных, и без проверки
            // злоумышленник успевает начать запись в Flash до того, как
            // основной обработчик что-то проверит.
            if (up.status == UPLOAD_FILE_START) {
                if (!auth::authorized(g_server.hasHeader(TH_AUTH_HEADER)
                                         ? g_server.header(TH_AUTH_HEADER).c_str()
                                         : nullptr,
                                     g_server.uri().c_str())) {
                    logError(F("OTA: unauthorized upload attempt"));
                    // Ничего не начинаем: Update.begin() не вызывается,
                    // значит ни один байт не будет записан.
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
                if (up.totalSize < TH_OTA_MIN_SIZE || up.totalSize > TH_OTA_MAX_SIZE) {
                    logPrint(tlog::LVL_ERROR,
                             "OTA: rejected size %u bytes (expected %u..%u)",
                             (unsigned)up.totalSize,
                             (unsigned)TH_OTA_MIN_SIZE,
                             (unsigned)TH_OTA_MAX_SIZE);
                    return;
                }

                otaPrepare();
                g_otaActive = true;
                otaUploadProgress();   // [A-H2] старт передачи — продлеваем срок

                if (!Update.begin((size_t)up.totalSize)) {
                    // [BUG-005] Раньше здесь был только logError без return.
                    // Запись при неудачном begin() идёт «в никуда», а
                    // Update.end(true) рапортует об успехе.
                    logPrint(tlog::LVL_ERROR, "OTA: Update.begin failed: %s",
                             Update.getErrorString().c_str());
                    g_otaActive = false;
                    return;
                }

                logPrint(tlog::LVL_WARN, "OTA: receiving %s (%u bytes)",
                         up.name.c_str(), (unsigned)up.totalSize);
            } else if (up.status == UPLOAD_FILE_WRITE) {
                // [A-H2] Продлеваем срок блокировки: идёт загрузка, значит
                // пользователь на месте и снимать её рано.
                otaUploadProgress();
                // Запись только если begin() прошёл и клиент авторизован.
                if (!g_otaActive) return;
                if (Update.write(up.buf, up.currentSize) != up.currentSize) {
                    logPrint(tlog::LVL_ERROR, "OTA: write failed: %s",
                             Update.getErrorString().c_str());
                    Update.end();
                    g_otaActive = false;
                }
            } else if (up.status == UPLOAD_FILE_END) {
                if (!g_otaActive) return;
                // [BUG-005] evenIfRemaining = false: не даём завершить
                // запись, если файл пришёл не полностью. Именно этот флаг
                // раньше превращал обрыв загрузки в «успешную» прошивку.
                if (Update.end(false)) {
                    logPrint(tlog::LVL_WARN, "OTA: %u bytes written",
                             (unsigned)Update.size());
                } else {
                    logPrint(tlog::LVL_ERROR, "OTA: Update.end failed: %s",
                             Update.getErrorString().c_str());
                    g_otaActive = false;
                }
            }
        },
        handleUpdatePost);
    g_server.on("/api/update/confirm", HTTP_POST, handleUpdateConfirm);

    // Перечень маршрутов — это диагностика при разборе лога, поэтому он
    // должен совпадать с реально зарегистрированными: забытый здесь маршрут
    // выглядит так, будто его нет вовсе.
    //
    // ВАЖНО: tlog::printf собирает строку в буфере 192 байта и обрезает по
    // vsnprintf. Более длинный список молча упирался в «update(PO» — то
    // есть диагностика врёт, а ошибки не видно. Отсюда короткая запись без
    // методов у второстепенных маршрутов.
    logPrint(tlog::LVL_INFO,
             "API routes: ping, status, settings(GET/PUT/POST), sensors, history, "
             "graph, graph/history, export, wifi, wifi/scan, reboot, "
             "ap/enable, factory-reset, update, update/confirm");

    g_server.onNotFound([]() {
        // Очень полезно для диагностики: сразу видно, КАКОЙ именно запрос
        // не совпал ни с одним маршрутом (метод, путь, откуда).
        logPrint(tlog::LVL_WARN, "404 no route: %s %s from %s",
                 g_server.method() == HTTP_GET ? "GET" :
                 g_server.method() == HTTP_POST ? "POST" :
                 g_server.method() == HTTP_PUT ? "PUT" : "?",
                 g_server.uri().c_str(),
                 g_server.client().remoteIP().toString().c_str());
        g_server.send(404, "application/json", "{\"ok\":false,\"error\":\"not found\"}");
    });

    // --- Wi-Fi ---
    // Порядок ВАЖЕН: сначала поднимаем точку доступа (если она нужна),
    // и только потом стартуем серверы. Смена режима Wi-Fi пересоздаёт
    // сетевой стек, поэтому сервер, поднятый ДО переключения, перестаёт
    // принимать соединения (устройство пингуется, но HTTP не отвечает).
    settings().getNetwork(g_ssid, sizeof(g_ssid), g_pass, sizeof(g_pass), g_host, sizeof(g_host));

    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.hostname(g_host);
    WiFi.setSleep(false);          // не спим: термостат должен отвечать в сети
    g_wifiAttemptMs = 0;           // первая попытка — сразу, но НЕ блокируя

    if (g_ssid[0] == '\0') {
        logWarn(F("WiFi: no SSID configured, starting setup access point"));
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
        logPrint(tlog::LVL_INFO, "WiFi: saved SSID \"%s\" on channel %u",
                 g_ssid, (unsigned)g_staChannel);
    }

    g_server.begin();
    collectRequestHeaders();
    g_ws.begin(WebSocketServer::WS_PORT);
    g_serverMode = (uint8_t)WiFi.getMode();

    logPrint(tlog::LVL_INFO, "Web: HTTP on port %d, WebSocket on port 81, mode 0x%02X",
             TH_MDNS_DEFAULT_PORT, (unsigned)g_serverMode);
    return true;
}

// ===========================================================================
//  Обслуживание
// ===========================================================================
void loop() {
    const uint32_t now = millis();

    wifiTick(now);
    wifiScanTick(now);
    ensureServers();
    selfTestTick(now);

    if (api().networkConnected()) MDNS.update();

    g_server.handleClient();
    g_ws.loop();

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
bool        fsMounted()       { return g_fsMounted; }
uint16_t    wsClients()       { return g_ws.clientCount(); }

} // namespace web
} // namespace th

