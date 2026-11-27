/**
 * ws.cpp — реализация port/ws.h.
 *
 * Файл разделён на две ветки, и они не смешиваются:
 *
 *   1) ESP8266 — собственный RFC 6455 (прежний src/web/websocket.cpp, перенесён
 *      без изменения поведения). Причина, по которой он вообще остался:
 *      шаг 2 плана порта признал ESP8266 + ESPAsyncWebServer NO-GO по
 *      памяти, поэтому на этой платформе второй сетевой стек не помещается.
 *
 *   2) ESP32 — AsyncWebSocket. Здесь исчезают sha1/base64, разбор рукопожатия,
 *      карта сокетов и собственная нюансировка частичной записи: всё это
 *      делает библиотека, а решение о том, сколько клиент успевает забрать,
 *      принимает её очередь отправки.
 *
 * ЧТО ОСТАЛОСЬ ОБЩИМ. Наружу уходит ровно то, чем пользуется web.cpp: число
 * клиентов, предел в 8, признак «новый клиент ждёт снимок» и рассылка кадра.
 * Различия платформ (окно сокета против очереди, отказ 503 против закрытия
 * лишнего клиента) намеренно НЕ выровнены: они не сводятся к одному смыслу,
 * а прятать их за флагом значило бы вернуть ту же молчаливую ложь, ради
 * которой шов и выделен.
 */
#include "ws.h"
#include "target.h"
#include "config.h"
#include "log.h"
#include "net_headers.h"
#include "sys.h"        // port::heapLow() — [AUD-030] политика «куче плохо»
#include "http.h"       // port::otaBusy() — [BUG-064] молчание WS во время OTA

#include <string.h>
#include <stdio.h>

#if defined(TH_PLATFORM_ESP8266)
#  include "crypto.h"        // sha1() и base64Encode() для рукопожатия
#else
#  include <ESPAsyncWebServer.h>
#endif

namespace port {

#if defined(TH_PLATFORM_ESP8266)

// ===========================================================================
//  1) ESP8266 — собственный RFC 6455
//
//  Перенесено из src/web/websocket.cpp как есть. Логика, числа и журнал не
//  менялись: ESP8266 — эталонная плата, и любая правка здесь без стенда была
//  бы регрессией, а не портом.
// ===========================================================================

// "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
//
// [BUG-014] Объявлен МАССИВОМ, а не указателем. Раньше это был const char*,
// из-за чего sizeof(WS_GUID) давал размер указателя (4 байта на ESP8266)
// вместо длины строки — компилятор ловил это как -Wsizeof-pointer-memaccess.
// С массивом sizeof корректен по определению.
static const char WS_GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
static const size_t WS_GUID_LEN = sizeof(WS_GUID) - 1;   // без '\0'

enum WsOpcode : uint8_t {
    OP_CONT   = 0x0,
    OP_TEXT   = 0x1,
    OP_BINARY = 0x2,
    OP_CLOSE  = 0x8,
    OP_PING   = 0x9,
    OP_PONG   = 0xA
};

// Сколько ждём завершения заголовков рукопожатия, мс. Клиент, который
// не дослал запрос за это время, отключается (см. service()).
static const uint32_t HANDSHAKE_TIMEOUT_MS = 300;

// Максимальная длина Sec-WebSocket-Key по RFC 6455 (база64 от 16 байт).
static const int      WS_MAX_KEY_LEN = 32;

// [P0-2] Разделение буферов чтения.
//
// ЗАЧЕМ. Прежний Client::rx[768] жил в 4 слотах ПОСТОЯННО, то есть 3072 байта
// DRAM были заняты всегда — при том что они нужны только на рукопожатие
// (миллисекунды на соединение), а постоянная нужда — во входящих ping/close,
// которые заведомо меньше. Именно этот постоянный резерв входил в разницу с
// Tasmota (mem:tasmota_differential_audit): у Tasmota WebSocket'а нет вовсе.
//
// КАК. Рукопожатие читается во временный буфер из кучи, который берётся при
// приёме соединения и освобождается при завершении рукопожатия или при
// отключении клиента. Постоянный буфер каждого клиента сжат до ТОЧНОГО
// максимума входящего кадра: клиент шлёт только ping/close, а управляющий
// кадр по RFC 6455 ограничен 125 байтами payload и обязан быть замаскирован,
// то есть заголовок 2 + 4 = 6 байт, итого 131 байт в пределе. 132 — этот
// предел плюс один байт. Прежние 256 стоили 4 x 124 = 496 Б DRAM впустую;
// переполнение всё равно безопасно — service() сбрасывает rxLen.
//
// Почему malloc, а не new: на ESP8266 operator new при нехватке кучи делает
// abort (ребут), а malloc честно возвращает NULL — и приём соединения можно
// корректно отклонить 503, не уронив термостат.
static const uint16_t WS_HS_BUF = 768;   // рукопожатие: Chrome = 478 Б по замеру
static const uint16_t WS_RX_BUF = 132;   // макс. управляющий кадр 131 + 1 Б

struct Client {
    WiFiClient sock;
    bool       handshaked = false;
    uint32_t   lastMs     = 0;

    // uint16_t, а не uint8_t: длина буфера 512 не представима в одном байте.
    // При uint8_t счётчик физически не мог достичь размера буфера, и проверка
    // «заголовки не поместились» становилась недостижимой — компилятор это
    // показывал как «comparison is always true/false».
    uint16_t   rxLen      = 0;

    // [P0-2] Буфер чтения РУКОПОЖАТИЯ. Размер задан по ЗАМЕРУ реального
    // запроса, а не «на глаз»: Chrome шлёт User-Agent, Accept, Accept-Encoding,
    // Accept-Language и Sec-WebSocket-Extensions: permessage-deflate — вместе
    // это измерено 478 байт. При 512 байтах запас был всего 34, и мобильный
    // браузер с длинным списком языков мог не поместиться — 768 давали запас
    // примерно 60 %.
    //
    // Буфер существует только на время рукопожатия: NULL вне его. История при
    // недостаточном размере прежняя: при 128 байтах заголовки не помещались
    // вовсе, handshake() доходил до «буфер полон» и возвращал false, клиент
    // отваливался по таймауту, а браузер показывал ERR_CONNECTION_RESET и
    // повторял попытку бесконечно.
    uint8_t*   hsBuf      = nullptr;
    // Реальная ёмкость hsBuf: одинакова для всех соединений, но хранится в
    // клиенте, чтобы шаг чтения и журналы не зависели от глобали.
    uint16_t   hsCap      = 0;

    // [P0-2] Постоянный буфер входящих кадров (ping/close). Клиент отправляет
    // только их, максимум 139 байт на кадр; переполнение обрабатывается сбросом
    // rxLen, как и раньше. НА ESP32 ЭТИХ БУФЕРОВ НЕТ: рукопожатие разбирает
    // библиотека, и весь этот класс граблей к ней не относится.
    uint8_t    rx[WS_RX_BUF];

    // [BUG-014] Накопление заголовков рукопожатия между проходами loop().
    // Раньше handshake() крутил delay(1) до 300 мс прямо в петле; теперь
    // функция возвращает управление сразу и продолжает на следующем проходе.
    // Счётчик хранится здесь, а не отдельно, чтобы состояние клиента оставалось
    // в одном месте.
    uint16_t   hsLen      = 0;
    // [BUG-033] С какого момента клиент перестал забирать отправленные данные.
    // Нужен, чтобы отличать микропровал буфера от клиента, который завис по-
    // настоящему.
    uint32_t   stallMs    = 0;
};

// [5.1] Признак «новый клиент ждёт полный снимок». Ставится сразу после
// рукопожатия: раньше клиент получал только живые кадры, которых ждал либо
// refreshAll() (гонка с открытием сокета), либо первый 30-секундный опрос.
// Снимок снимает гонку — reconnect становится самодостаточным.
volatile bool s_snapshotPending = false;

// [BUG-033] Сколько клиент может не забирать данные, прежде чем его
// признаем зависшим и отключим.
//
// Раньше клиент сбрасывался сразу на первом непоместившемся кадре. Это
// оказалось слишком резко: браузер в фоновой вкладке, сборщик мусора или
// короткая заминка в сети дают провал буфера отправки на доли секунды, после
// чего живое соединение рвалось и индикатор показывал «offline», хотя
// устройство работало. Замер на стенде: во вкладке на переднем плане
// соединение держится, в фоновой — отваливалось.
//
// Теперь непоместившийся кадр просто пропускается, а сброс происходит только
// если клиент не забирает данные дольше этого времени. Смысл защиты от
// зависания петли сохраняется: запись в сокет по-прежнему не блокируется.
static const uint32_t WS_DROP_AFTER_MS = 30000UL;

static WiFiServer s_server(WsServer::WS_PORT);
static Client     s_clients[WsServer::MAX_CLIENTS];
static uint8_t    s_count = 0;

/** Сколько байт сокет готов принять СЕЙЧАС — окно отправки.
 *
 *  Это бывший port::wsSendWindow() из http.h, и переехал он сюда по существу,
 *  а не по месту: после перевода WebSocket на библиотеку окно сокета нужно
 *  ТОЛЬКО этой реализации. Оставлять его в общем интерфейсе значило бы
 *  держать в http.h метод, который на ESP32 ничего не делает, — а такой
 *  метод выглядит как работающий (ровно та ошибка, ради которой сокет
 *  HTTP-сервера и не остался в общем интерфейсе).
 *
 *  НА ESP32 ЭТОГО ВОПРОСА НЕТ ВООБЩЕ, и это стоит понимать, а не принимать на
 *  веру: там у WiFiClient нет availableForWrite(), а унаследованный
 *  Print::availableForWrite() возвращает 0 ВСЕГДА. Проверка на его основе
 *  отбрасывала каждый кадр — панель «оживала» раз в 30 с вместо раза в
 *  секунду (измерено на стенде 04.10.2026). AsyncWebSocket такого вопроса не
 *  задаёт: у него очередь отправки с отбрасыванием кадра, когда она полна, и
 *  проверка готовности сокета внутри библиотеки. */
static int sendWindow(WiFiClient& sock) {
    return sock.availableForWrite();
}

static void drop(uint8_t i) {
    if (s_clients[i].sock) {
        s_clients[i].sock.stop();
        s_clients[i].sock = WiFiClient();
    }
    // [P0-2] Рукопожатие могло не завершиться: буфер чтения обязан уйти
    // вместе с клиентом, иначе утечка по 768 Б на каждый оборванный
    // handshake (клиент, подключившийся и не дославший заголовки).
    if (s_clients[i].hsBuf) {
        free(s_clients[i].hsBuf);
        s_clients[i].hsBuf = nullptr;
    }
    s_clients[i].handshaked = false;
    s_clients[i].rxLen = 0;
    s_clients[i].hsLen = 0;
    s_clients[i].stallMs = 0;   // [BUG-033] клиент отключён — счётчик простоя не нужен
    if (s_count) s_count--;
    LOG_D("WS", "client %u disconnected", (unsigned)i);
}

/** true, если в буфере накопился конец заголовков «\r\n\r\n». */
static bool hsComplete(const uint8_t* buf, uint16_t len) {
    // Ищем терминатор заголовков в буфере произвольного размера.
    if (len < 4) return false;
    for (uint16_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') return true;
    }
    return false;
}

/** Возвращает true, когда рукопожатие завершено (в этом же вызове). */
static bool handshake(uint8_t i) {
    Client& c = s_clients[i];
    if (!c.sock.connected()) return false;

    // [BUG-014] Раньше здесь был цикл с delay(1) на 300 мс, то есть
    // обработчик соединения блокировал ВЕСЬ основной цикл: до 300 мс на
    // клиента и до 1.2 с на четырёх клиентов. Для термостата это значило
    // пропущенные тики датчиков и регулятора.
    //
    // Теперь функция забирает доступные байты, накапливает их в c.rx и СРАЗУ
    // возвращает управление. Продолжение — на следующем проходе loop().
    // Таймаут отслеживается в service() через lastMs.
    if (c.hsLen == 0) c.lastMs = millis();

    // [P0-2] Читаем во временный буфер рукопожатия; постоянный rx занят
    // входящими кадрами и меньше заголовков втрое.
    const int avail = c.sock.available();
    for (int k = 0; k < avail && c.hsLen < c.hsCap; k++) {
        c.hsBuf[c.hsLen++] = (uint8_t)c.sock.read();
    }

    // Заголовки целиком не поместились (или клиент прислал мусор) — сбрасываем.
    if (c.hsLen >= c.hsCap) return false;
    if (!hsComplete(c.hsBuf, c.hsLen)) return false;

    // Заголовки получены: разбираем ключ без String, чтобы не фрагментировать
    // кучу на каждом соединении.
    static const char kKeyHeader[] = "Sec-WebSocket-Key:";
    const int kHeaderLen = (int)(sizeof(kKeyHeader) - 1);

    int kp = -1;
    for (uint16_t p = 0; p + (uint16_t)kHeaderLen < c.hsLen; p++) {
        bool match = true;
        for (int q = 0; q < kHeaderLen; q++) {
            // Регистронезависимое сравнение: браузеры присылают
            // «Sec-WebSocket-Key», но регистр заголовка не гарантирован.
            char a = c.hsBuf[p + q];
            char b = kKeyHeader[q];
            if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
            if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
            if (a != b) { match = false; break; }
        }
        if (match) { kp = p + kHeaderLen; break; }
    }
    if (kp < 0) return false;

    while (kp < c.hsLen && c.hsBuf[kp] == ' ') kp++;
    int ke = kp;
    while (ke < c.hsLen && c.hsBuf[ke] != '\r' && c.hsBuf[ke] != '\n') ke++;

    const int keyLen = ke - kp;
    if (keyLen <= 0 || keyLen > WS_MAX_KEY_LEN) return false;

    // Sec-WebSocket-Accept = base64(SHA1(key + GUID))
    //
    // WS_GUID — массив, поэтому sizeof(WS_GUID_LEN) корректно и означает длину
    // строки без завершающего нуля.
    char concat[WS_MAX_KEY_LEN + WS_GUID_LEN + 1];
    if ((size_t)keyLen + WS_GUID_LEN > sizeof(concat)) return false;
    memcpy(concat, c.hsBuf + kp, (size_t)keyLen);
    memcpy(concat + keyLen, WS_GUID, WS_GUID_LEN);

    uint8_t digest[20];
    sha1(concat, (size_t)keyLen + WS_GUID_LEN, digest);

    // base64 вручную, без переводов строк: рукопожатие требует одну строку.
    // Раньше здесь был base64::encode() из ядра ESP8266; своя реализация нужна
    // в любом случае, потому что ядерная умеет переводы строк. Размер:
    // 20 байт -> 28 символов.
    char accept[32];
    if (base64Encode(digest, sizeof(digest), accept, sizeof(accept)) == 0) {
        return false;
    }

    // [AUD-030] Ответ рукопожатия собирается в СТЕКОВЫЙ буфер, а не в String:
    // transient-аллокация ~160 Б в куче на каждом подключении фрагментирует
    // кучу ровно в те моменты, когда она и так под давлением. Длина
    // предсказуема: три фиксированных заголовка + accept (28 символов) +
    // терминатор — 192 байта с запасом.
    char resp[192];
    const int rn = snprintf(resp, sizeof(resp),
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    if (rn <= 0 || (size_t)rn >= sizeof(resp)) {
        return false;   // не влезло — клиент отвалится по таймауту рукопожатия
    }

    // [L-03] flush() здесь НЕ вызываем — ровно по той же причине, по которой
    // его нет в sendText(): flush() ждёт полной отправки буфера, то есть на
    // клиенте с узким окном приёмника цикл отопления встаёт на сотни
    // миллисекунд.
    //
    // Раньше это стояло только в рукопожатии, и заметить дефект было трудно:
    // рукопожатие одно на подключение, а рассылка кадров — каждый секунду, так
    // что в журнале это выглядело как единичная задержка в момент connect.
    //
    // Ответ уйдёт без участия кода: данные лежат в буфере lwip, и кроме того
    // сразу после рукопожатия ставится snapshotPending_, то есть в тот же
    // проход петли в этот же сокет пишется указание обновить снимок и
    // выталкивает буфер. Порядок байт lwip сохраняет сам.
    c.sock.write(reinterpret_cast<const uint8_t*>(resp), (size_t)rn);
    c.handshaked = true;
    c.lastMs = millis();
    s_snapshotPending = true;

    // [P0-2] Рукопожатие завершено — временный буфер больше не нужен и
    // возвращается системе немедленно; до конца жизни клиента читается
    // постоянный rx[WS_RX_BUF].
    free(c.hsBuf);
    c.hsBuf = nullptr;

    LOG_D("WS", "client %u connected", (unsigned)i);
    return true;
}

/** Отправить кадр клиенту i.
 *
 *  @param streamBroken если задан, сюда кладётся признак того, что кадр
 *         записан ЧАСТИЧНО. Это не «не поместился» (соединение цело, можно
 *         повторить), а испорченный поток байтов: клиент получит обрезанный
 *         кадр и не сможет восстановить границы сообщений. [L-01]
 *
 *  @return true, только если весь кадр записан. */
static bool sendFrame(uint8_t i, uint8_t opcode, const uint8_t* payload, size_t len,
                      bool* streamBroken = nullptr) {
    if (streamBroken) *streamBroken = false;

    Client& c = s_clients[i];
    if (!c.handshaked || !c.sock.connected()) return false;

    const size_t total = len + 10;   // заголовок кадра + полезная нагрузка
    const int writable = sendWindow(c.sock);
    if (writable < 0 || (size_t)writable < total) {
        return false;   // клиент не забирает — писать нельзя, это и есть зависание
    }

    uint8_t hdr[10];
    uint8_t n = 0;
    hdr[n++] = (uint8_t)(0x80 | (opcode & 0x0F));   // FIN + opcode

    if (len < 126) {
        hdr[n++] = (uint8_t)len;
    } else if (len < 65536) {
        hdr[n++] = 126;
        hdr[n++] = (uint8_t)(len >> 8);
        hdr[n++] = (uint8_t)(len & 0xFF);
    } else {
        return false;   // >64KB не используется
    }

    // [L-01] Каждая из двух записей проверяется на ПОЛНОТУ, и частичная запись
    // помечается: байты уже в потоке, откатить их нельзя.
    const int hdrDone = c.sock.write(hdr, n);
    if (hdrDone != n) {
        if (streamBroken) *streamBroken = true;
        return false;
    }
    if (len) {
        const int bodyDone = c.sock.write(payload, len);
        if (bodyDone != (int)len) {
            if (streamBroken) *streamBroken = true;
            return false;
        }
    }
    // flush() НЕ вызываем: он ждёт полной отправки буфера, то есть ровно то же
    // блокирование. Данные lwip отправит сам в фоне петли.
    return true;
}

/** Обслуживание клиента. */
static void service(uint8_t i) {
    Client& c = s_clients[i];

    if (!c.sock) { drop(i); return; }
    if (!c.sock.connected()) { drop(i); return; }

    if (!c.handshaked) {
        // [BUG-014] handshake() больше не блокирует: он накапливает заголовки
        // между проходами и возвращает false, пока они не пришли полностью.
        // Раньше «не завершилось за один вызов» означало «отключить клиента»,
        // что с блочирующей версией работало только потому, что та успевала
        // дочитать всё за один раз.
        //
        // Теперь отключаем по ТАЙМАУТУ, а не по факту неполноты.
        if (!handshake(i)) {
            if ((uint32_t)(millis() - c.lastMs) > HANDSHAKE_TIMEOUT_MS) {
                // [BUG-035] Логируем ПРИЧИНУ. Раньше здесь был безмолвный
                // drop(), и клиент, чьи заголовки не поместились в буфер,
                // выглядел снаружи так же, как клиент с обрывом сети: браузер
                // молча уходил в опрос, в журнале не было ничего. По счётчику
                // видно, что клиент подключался и сразу отвалился.
                if (c.hsLen >= c.hsCap) {
                    LOG_W("WS",
                          "client %u sent %u+ B of headers, buffer is %u B"
                          " - increase WS_HS_BUF in ws.cpp",
                          (unsigned)i, (unsigned)c.hsLen, (unsigned)c.hsCap);
                } else {
                    LOG_D("WS",
                          "client %u handshake incomplete (%u B), dropping",
                          (unsigned)i, (unsigned)c.hsLen);
                }
                drop(i);
            }
            return;
        }
        // Рукопожатие завершено в этом же вызове.
        return;
    }

    // --- читаем входящие байты (браузер шлёт только ping/close) ---
    const int avail = c.sock.available();
    if (avail > 0) {
        int space = (int)sizeof(c.rx) - (int)c.rxLen;
        if (space <= 0) c.rxLen = 0;   // переполнение -> сбрасываем буфер
        int toRead = (avail < space) ? avail : space;
        for (int k = 0; k < toRead; k++) c.rx[c.rxLen++] = (uint8_t)c.sock.read();

        if (c.rxLen >= 2) {
            const uint8_t opcode = c.rx[0] & 0x0F;
            if (opcode == OP_CLOSE) {
                sendFrame(i, OP_CLOSE, nullptr, 0);
                drop(i);
                return;
            }
            if (opcode == OP_PING) {
                // Собираем payload из заголовка и отвечаем pong.
                const uint8_t masked = c.rx[1] & 0x80;
                const uint8_t plen   = c.rx[1] & 0x7F;
                uint8_t hdrLen = 2;
                if (plen == 126)      hdrLen = 4;
                else if (plen == 127) hdrLen = 10;
                if (masked)           hdrLen += 4;
                if (c.rxLen >= hdrLen) {
                    const size_t payLen = (plen < 126) ? plen : (size_t)((c.rx[2] << 8) | c.rx[3]);
                    if (c.rxLen >= hdrLen + payLen) {
                        uint8_t pong[125];
                        const size_t n = (payLen < sizeof(pong)) ? payLen : sizeof(pong);
                        memcpy(pong, c.rx + hdrLen, n);
                        // [A-L10] Клиент обязан маскировать payload (RFC 6455),
                        // поэтому ответ должен содержать РАСКОДИРОВАННЫЕ
                        // данные. Раньше маска копировалась в pong как есть, и
                        // любой клиент, проверяющий содержимое ping/pong,
                        // получал мусор вместо своих же байт. Ключ — последние
                        // 4 байта заголовка кадра, то есть начинается за 4
                        // байта до конца hdrLen.
                        if (masked) {
                            const uint8_t* key = c.rx + hdrLen - 4;
                            for (size_t k = 0; k < n; k++) pong[k] ^= key[k & 3];
                        }
                        sendFrame(i, OP_PONG, pong, n);
                    }
                }
            }
        }
        // [A-L10] Ограничение «один входящий кадр на проход» сохранено
        // намеренно: браузер шлёт только ping/close, а читать кадр целиком на
        // этом размере выигрыша не даёт — зато остаётся предсказуемая
        // сложность обслуживания сокета в петле.
        c.rxLen = 0;   // содержимое входящих сообщений нам не нужно
    }
    // --- контроль мёртвого соединения ---
    c.lastMs = millis();
}

// ---------------------------------------------------------------------------
//  Приём соединения
// ---------------------------------------------------------------------------
static void acceptNew() {
    // available(uint8_t*) помечен как deprecated в пользу accept().
    WiFiClient incoming = s_server.accept();
    if (!incoming) return;

    uint8_t slot = 0xFF;
    for (uint8_t i = 0; i < WsServer::MAX_CLIENTS; i++) {
        if (!s_clients[i].sock) { slot = i; break; }
    }
    if (slot == 0xFF) {
        // [BUG-034] Отказ логируем. Раньше здесь не было ни строки, и причина
        // «устройство живо, но вкладка показывает offline» была невидима: для
        // браузера отказ в рукопожатии неотличим от обрыва сети, а в журнале
        // не появлялось ничего.
        LOG_W("WS", "no free slot (limit %u), rejecting client",
              (unsigned)WsServer::MAX_CLIENTS);
        incoming.print(F("HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\n"));
        incoming.stop();
        return;
    }

    // [P0-2] Временный буфер рукопожатия. Случай malloc(NULL) отрабатывается
    // честным 503: heap ниже этого порога означает и без того аварийную
    // обстановку, и ещё 768 Б из неё выдёргивать нельзя. Сюда мы вообще
    // попадаем редко: рукопожатие — одно на подключение.
    s_clients[slot].hsBuf = (uint8_t*)malloc(WS_HS_BUF);
    if (!s_clients[slot].hsBuf) {
        LOG_W("WS", "no heap for handshake buffer (%u B), rejecting client",
              (unsigned)WS_HS_BUF);
        incoming.print(F("HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\n"));
        incoming.stop();
        return;
    }
    s_clients[slot].hsCap    = WS_HS_BUF;

    s_clients[slot].sock      = incoming;
    s_clients[slot].sock.setNoDelay(true);
    s_clients[slot].sock.setTimeout(200);
    s_clients[slot].handshaked = false;
    s_clients[slot].rxLen     = 0;
    // [FIX] hsLen обязан обнуляться здесь. Раньше сбрасывались только
    // handshaked и rxLen, а hsLen — нет, поэтому при повторном занятии слота
    // новый клиент дописывал свои заголовки поверх заголовков предыдущего:
    // hsComplete() находил чужой «\r\n\r\n», вычислялся accept по чужому
    // ключу, и браузер отвергал рукопожатие. После первого же неудачного
    // подключения ломались все последующие.
    s_clients[slot].hsLen     = 0;
    s_clients[slot].lastMs    = millis();
    if (s_count < WsServer::MAX_CLIENTS) s_count++;
}

bool WsServer::begin(uint16_t port) {
    // [FIX] Повторный begin() без stop() терял listening-сокет предыдущего
    // вызова: на ESP8266 server_.begin() создаёт новый сокет, старый остаётся
    // висеть, и соединения распределялись между двумя экземплярами. В журнале
    // это было видно как три строки «WebSocket: listening on port 81» подряд
    // при одной загрузке. Остановка делает перезапуск идемпотентным.
    s_server.stop();

    if (port == WS_PORT) {
        s_server.begin();          // порт уже задан конструктором
    } else {
        s_server = WiFiServer(port);
        s_server.begin();
    }
    s_server.setNoDelay(true);
    s_count = 0;
    LOG_I("WS", "listening on port %u", (unsigned)port);
    return true;
}

void WsServer::stop() {
    for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
        if (s_clients[i].sock) drop(i);
    }
    s_server.stop();
    s_count = 0;
}

void WsServer::closeClients() {
    // [BUG-064] Только клиенты, прослушивание живо (см. ws.h). drop() сам
    // ведёт s_count и освобождает буфер рукопожатия.
    for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
        if (s_clients[i].sock) drop(i);
    }
}

void WsServer::poll() {
    acceptNew();
    for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
        if (s_clients[i].sock) service(i);
    }
}

uint16_t WsServer::clientCount() const { return s_count; }

bool WsServer::snapshotPending() const { return s_snapshotPending; }

void WsServer::clearSnapshotRequest() { s_snapshotPending = false; }

bool WsServer::broadcastText(const char* text) {
    if (!text || s_count == 0) return false;
    const size_t len = strlen(text);
    if (len == 0 || len >= 65536) return false;

    // [BUG-064] Во время приёма OTA (прошивки или образа FS) WS молчит
    // совсем — ни полных кадров, ни keepalive [L-02]. Приём ~443 КБ самый
    // голодный по куче процесс на плате (буферы TCP RX + страницы
    // Updater'а), и любой pbuf в эти секунды — возврат к доказанному крэшу
    // blob'а. Клиент, который льёт файл, ждёт ответа /api/update, а не WS;
    // интерфейс в это время сам подавляет сторож молчания (state.otaUploading
    // в app.js), так что молчание не выльется в опросы и переподключения.
    // После успеха устройство и так перезагружается.
    if (port::otaBusy()) return false;

    const uint32_t now = millis();

    // [AUD-030] При придавленной куче (port::heapLow()) новый кадр в очередь
    // отправки НЕ ставится: запись в сокет аллоцирует pbuf'ы lwIP и наливает
    // TCP TX-очередь — ровно тот потребитель, из-за которого крэш blob'а
    // доказан (см. mem:esp8266_slow_client_crash). Кадр пропускается: панель
    // замирает на секунду — осознанная деградация, живущее ребута.
    //
    // [L-02] ...но не молчит. Панель ведёт сторож молчания WS: если кадров нет
    // дольше 10 с, она решает, что сокет мёртв, рвёт его САМА и включает опрос
    // /api/status раз в 5 с. Каждый такой ответ — новый поток через тот же
    // единственный слот обслуживания, который снова придавливает кучу и снова
    // гасит кадры: круг замыкается. Замер на стенде 08.10.2026:
    // «broadcast skipped (low heap...)» и «client gone before response headers
    // (status)» чередовались в одном кадре журнала устройство за устройством.
    //
    // Поэтому при обычном (не аварийном) провале вместо полного кадра уходит
    // мини-кадр на ~10 байт: очередь отправки он не наливает, но для сторожа
    // это признак жизни, WS остаётся установленным, и опрос по HTTP не
    // включается. При аварийном провале мини-кадров нет — там куча уже отдала
    // резерв, и лишний pbuf может оказаться тем самым NULL'ом для blob'а.
    //
    // Застоявшийся клиент (stallMs != 0) при этом отключается БЫСТРЕЕ обычного:
    // он держит полную очередь TCP TX (~1–2 КБ) именно в те минуты, когда куча
    // нужна blob'у. Здоровых клиентов это не касается — у них stallMs == 0.
    // [AUD-09] Гистерезис режима «придавленная куча». Вход — немедленный
    // (port::heapLow()); выход — только когда куча ПРОДЕРЖАЛАСЬ выше
    // RESUME не меньше TH_WS_HEAP_PAUSE_MIN_MS подряд. Без временного пола
    // режим мигал на границе: кадр/keepalive/молчание чередовались
    // посекундно (стенд 15.10, .109, steal=4300 — см. config.h). Пару
    // FLOOR/RESUME сознательно не расширяем: при двух WS-клиентах рабочая
    // куча 3952 Б, широкий зазор усадил бы панель в keepalive навсегда.
    //
    // Состояние статическое в функции: рассылка одна на процесс, а
    // «мигает» именно решение этой точки, а не состояние клиента.
    static bool     s_lowMode   = false;
    static uint32_t s_recoverMs = 0;
    if (s_lowMode) {
        if (ESP.getFreeHeap() >= TH_HTTP_STREAM_HEAP_RESUME &&
            port::sysMaxFreeBlock() >= TH_HEAP_MIN_BLOCK) {
            if (s_recoverMs == 0) {
                s_recoverMs = now;
            } else if ((uint32_t)(now - s_recoverMs) >=
                       TH_WS_HEAP_PAUSE_MIN_MS) {
                s_lowMode   = false;
                s_recoverMs = 0;
            }
        } else {
            s_recoverMs = 0;
        }
    } else if (port::heapLow()) {
        s_lowMode   = true;
        s_recoverMs = 0;
    }

    if (s_lowMode) {
        static uint32_t s_skipLogMs = 0;
        if ((uint32_t)(now - s_skipLogMs) >= 5000u) {
            s_skipLogMs = now;
            LOG_W("WS", "broadcast skipped (low heap, free=%u B)",
                  (unsigned)ESP.getFreeHeap());
        }
        // [AUD-030] При АВАРИЙНОМ провале (heapCritical — резерв уже отдан)
        // застоявшийся клиент отключается НЕМЕДЛЕННО: его полная очередь
        // TCP TX — килобайты, которые blob'у нужны прямо сейчас. Стенд
        // steal-4288 (07.10) доказал, что ждать здесь некогда.
        const uint32_t dropAfter = port::heapCritical() ? 0UL : TH_WS_DROP_LOWHEAP_MS;
        for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
            Client& c = s_clients[i];
            if (!c.handshaked || c.stallMs == 0) continue;
            if ((uint32_t)(now - c.stallMs) >= dropAfter) {
                LOG_W("WS",
                      "client %u not draining (%s), dropping",
                      (unsigned)i, port::heapCritical() ? "heap critical" : "low heap");
                drop(i);
            }
        }
        if (port::heapCritical()) return false;

        // [L-02] Мини-кадр вместо полного молчания, см. комментарий выше.
        // Форма «ka» — не пустой объект намеренно: пустой дошёл бы до
        // mergeLive() и оборвал все поля последнего кадра в undefined, то есть
        // гнал бы панель в состояние «нет данных». Поле ka панель ловит в
        // ws.onmessage ПЕРВЫМ делом и молча выходит — кадр остаётся признаком
        // жизни и ничего больше. Так же устроен уже существующий kWsRefreshHint
        // («snap»): это и есть место, где определяется протокол кадра.
        //
        // Без F() и без PROGMEM сознательно, и причина та же, что у
        // kWsRefreshHint: strlen() в broadcastText() не умеет читать flash как
        // обычные байты. В .rodata строка читается обычной загрузкой.
        static const char kKeepalive[] = "{\"ka\":1}";

        static uint32_t s_keepaliveMs = 0;
        if ((uint32_t)(now - s_keepaliveMs) < TH_WS_KEEPALIVE_MS) return false;
        s_keepaliveMs = now;
        bool any = false;
        for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
            if (!s_clients[i].handshaked) continue;
            if (s_clients[i].stallMs != 0) continue;
            if (sendFrame(i, OP_TEXT,
                          reinterpret_cast<const uint8_t*>(kKeepalive),
                          sizeof(kKeepalive) - 1, nullptr)) {
                s_clients[i].stallMs = 0;
                any = true;
            }
        }
        return any;
    }

    bool sent = false;
    for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
        if (!s_clients[i].handshaked) continue;

        bool broken = false;
        if (sendFrame(i, OP_TEXT, reinterpret_cast<const uint8_t*>(text), len, &broken)) {
            s_clients[i].stallMs = 0;
            sent = true;
            continue;
        }

        // [L-01] Кадр записан частично: поток байтов испорчен, клиент больше не
        // сошлётся на границы сообщений. Рвём сразу. Ждать тут нечего: счётчик
        // простоя ниже рассчитан на «окно не освободилось», а это другая
        // причина, и промедление на 30 с только добавит мусорных кадров.
        if (broken) {
            LOG_W("WS", "client %u truncated the frame, dropping at once",
                  (unsigned)i);
            drop(i);
            continue;
        }

        // [BUG-033] Кадр не поместился. Это НЕ повод рвать соединение: короткий
        // провал буфера отправки бывает у любого браузера, особенно в
        // фоновой вкладке. Считаем, сколько клиент не забирает данные, и
        // отключаем только при настоящем зависании.
        //
        // [5.1] Первая неудача печатается: по ней видно реальный размер окна
        // отправки, то есть сколько байт кадр обязан укладывать в принципе.
        Client& c = s_clients[i];
        if (c.stallMs == 0) {
            c.stallMs = now;
            LOG_I("WS",
                  "frame of %u bytes does not fit %u B of send window",
                  (unsigned)(len + 10), (unsigned)sendWindow(c.sock));
        } else if ((uint32_t)(now - c.stallMs) >= WS_DROP_AFTER_MS) {
            LOG_W("WS",
                  "client %u not draining for %u s, dropping",
                  (unsigned)i, (unsigned)(WS_DROP_AFTER_MS / 1000));
            drop(i);
        }
    }
    return sent;
}

// ===========================================================================
//  2) ESP32 — AsyncWebSocket
// ===========================================================================
#else

namespace {

// Экземпляры живут всё время программы и создаются ОДИН раз. Второй
// new AsyncWebServer(81) + begin() дал бы «bind error: -8» (в lwIP это
// ERR_USE, «порт занят»), и освобождать порт было бы уже некому — ровно та
// причина, по которой HTTP на ESP32 не перезапускается при смене режима
// Wi-Fi (см. port::serverRestartOnModeChange).
AsyncWebSocket* s_ws    = nullptr;
AsyncWebServer* s_wsHttp = nullptr;
bool             s_listening = false;

// Признак «новый клиент ждёт снимок». Один писатель — обработчик
// WS_EVT_CONNECT в задаче AsyncTCP, один читатель — web::loop().
// [5.1] Новый клиент после рукопожатия получал только живые кадры, которых
// ждал либо refreshAll() (гонка с открытием сокета), либо первый
// 30-секундный опрос. Снимок снимает гонку: reconnect становится
// самодостаточным, а интерфейс не показывает пустое состояние.
volatile bool s_snapshotPending = false;

// Печаталась ли уже жалоба на переполненную очередь отправки. Пока очередь
// полна, жалоба повторялась бы раз в секунду и засоряла журнал, а по делу
// сказать больше нечего: кадры отбрасываются, пока клиент не заберёт данные.
bool s_queueFullLogged = false;

void onWsEvent(AsyncWebSocket* server, AsyncWebSocketClient* client,
               AwsEventType type, void* arg, uint8_t* data, size_t len) {
    (void)server;

    // ЛОК, КОТОРЫЙ НЕЛЬЗЯ ТРОГАТЬ. Событие WS_EVT_CONNECT библиотека шлёт из
    // _newClient(), и тот держит _ws_clients_lock на всё время вызова. То есть
    // внутри этого обработчика нельзя звать НИЧЕГО, что берёт тот же замок:
    // count(), textAll(), client(id), availableForWriteAll(). Замок не
    // рекурсивный, и такой вызов — висящая задача AsyncTCP, то есть панель
    // перестаёт обновляться НАВСЕГДА, без записи в журнале. Поэтому всё, что
    // нужно от соединения, делается здесь (поставить признак, напечатать), а
    // решение о числе клиентов принимается в poll(), уже из петли.
    switch (type) {
        case WS_EVT_CONNECT:
            s_snapshotPending = true;
            LOG_D("WS", "client %u connected",
                  (unsigned)client->id());
            break;

        case WS_EVT_DISCONNECT:
            LOG_D("WS", "client %u disconnected",
                  (unsigned)client->id());
            break;

        case WS_EVT_ERROR:
            // Библиотека шлёт это событие, когда клиент прислал close с кодом
            // больше 1001, то есть «закрылся по своей воле с отказом». Код
            // приходит указателем в arg, причина — в data/len.
            // [5.1] Причина видна в журнале, а не только на экране: без неё
            // «вкладка offline» неотличима от «устройство выключено».
LOG_W("WS", "client %u closed, code %u, reason \"%s\"",
              (unsigned)client->id(),
              (unsigned)(arg ? *(const uint16_t*)arg : 0),
              (data && len) ? (const char*)data : "");
            break;

        default:
            // Входящие сообщения серверу не нужны: панель только слушает, а
            // ping/close библиотека обрабатывает сама (включая ответный pong,
            // который на ESP8266 приходилось собирать вручную с размаской ключа).
            break;
    }
}

} // namespace

bool WsServer::begin(uint16_t port) {
    // Идемпотентность здесь не косметика: begin() зовётся и при старте, и из
    // startServers(), а повторный begin() на занятом порту на ESP32 навечно
    // оставляет порт занятым (ERR_USE).
    if (!s_ws) {
        // Путь ДОЛЖЕН быть ровно "/": canHandle() сравнивает request->url() с
        // этой строкой, и панель ходит на ws://<хост>:81/ (data/app.js).
        s_ws = new AsyncWebSocket("/");
        s_ws->onEvent(onWsEvent);
        s_wsHttp = new AsyncWebServer(port);
        s_wsHttp->addHandler(s_ws);
    }
    if (!s_listening) {
        s_wsHttp->begin();
        s_listening = true;
    }
    LOG_I("WS", "listening on port %u (AsyncWebSocket)",
          (unsigned)port);
    return true;
}

void WsServer::stop() {
    // Только клиенты. Прослушивание НЕ трогаем: снос listening-сокета на ESP32
    // закрывает pcb на разобранном интерфейсе, порт остаётся занятым, и все
    // последующие begin() дают «bind error: -8» навсегда. Смена режима Wi-Fi
    // переживает сервер и сама (см. port::serverRestartOnModeChange), а на
    // ESP32 stop() из stopServers() и не вызывается.
    if (s_ws) s_ws->closeAll();
}

void WsServer::closeClients() {
    // [BUG-064] На ESP32 это то же самое, что stop(): тот закрывает только
    // клиентов. Метод вынесен в общий интерфейс ради ESP8266, где stop() сносит
    // и прослушивание, а при приёме образа оно обязано остаться.
    if (s_ws) s_ws->closeAll();
}

void WsServer::poll() {
    if (!s_ws) return;

    // [BUG-034] Предел в MAX_CLIENTS клиентов (= 4, см. ws.h: там же история
    // числа 4 → 8 → 4 и цена решения). На ESP8266 ПЯТЫЙ клиент получает
    // «503 Service Unavailable», и это видно в журнале и в браузере. Здесь
    // библиотека соединение не отказывает, поэтому лишнего закрываем мы — и
    // закрываем САМОГО СТАРОГО (cleanupClients() берёт первого в списке, а
    // список упорядочен по подключению): вкладка, которую забыли закрыть,
    // обычно именно она.
    //
    // Проверка здесь, а не в WS_EVT_CONNECT, по причине из onWsEvent(): там
    // взят замок списка клиентов, и count() в нём — висящая задача.
    const size_t live = s_ws->count();
    if (live > MAX_CLIENTS) {
        LOG_W("WS",
              "%u clients over limit %u, dropping the oldest",
              (unsigned)live, (unsigned)MAX_CLIENTS);
        s_ws->cleanupClients(MAX_CLIENTS);
    }
}

uint16_t WsServer::clientCount() const {
    return s_ws ? (uint16_t)s_ws->count() : 0;
}

bool WsServer::snapshotPending() const { return s_snapshotPending; }

void WsServer::clearSnapshotRequest() { s_snapshotPending = false; }

bool WsServer::broadcastText(const char* text) {
    if (!s_ws || !text) return false;
    const size_t len = strlen(text);
    if (len == 0 || len >= 65536) return false;

    // AsyncWebSocket callbacks and the OTA handler can run on different
    // tasks. Suppress new frames as soon as OTA preparation starts.
    if (port::otaBusy()) return false;

    // Возвращаемое значение — единственный честный признак доставки:
    // DISCARDED означает «не клиенту», и тогда вызывающий знает, что кадр не
    // ушёл. Никакой проверки «окна отправки» здесь нет и не нужно: библиотека
    // сама кладёт кадр в очередь, отбрасывает его при полной очереди и
    // проверяет canSend() сокета перед записью.
    //
    // Число клиентов берётся ДО отправки, потому что «кадр не доставлен» и
    // «клиентов не осталось» — разные события, и второе не повод писать в
    // журнал про переполненную очередь: последний клиент мог отвалиться как
    // раз между проверкой в web::loop() и этой отправкой.
    const bool anyClient = s_ws->count() > 0;
    const bool sent = s_ws->textAll(text, len) != AsyncWebSocket::DISCARDED;

    // Первая неудача печатается — по ней видно, что именно помешало: клиент
    // не забирает данные. Дальше молчим, пока очередь не освободится,
    // иначе журнал забьётся одинаковыми строками раз в секунду.
    if (!sent && anyClient) {
        if (!s_queueFullLogged) {
            s_queueFullLogged = true;
            LOG_W("WS",
                  "frame of %u bytes dropped, send queue is full"
                  " (client is not draining)",
                  (unsigned)(len + 10));
        }
    } else {
        s_queueFullLogged = false;
    }
    return sent;
}

#endif // TH_PLATFORM_ESP8266

} // namespace port
