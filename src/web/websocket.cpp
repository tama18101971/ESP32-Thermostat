/**
 * websocket.cpp — минимальный WebSocket-сервер (RFC 6455).
 */
#include "websocket.h"
#include "config.h"
#include "log.h"

#include "port/crypto.h"
#include "port/http.h"
#include "port/net_headers.h"
#include <string.h>

namespace th {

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

bool WebSocketServer::begin(uint16_t port) {
    // [FIX] Повторный begin() без stop() терял listening-сокет предыдущего
    // вызова: на ESP8266 server_.begin() создаёт новый сокет, старый
    // остаётся висеть, и соединения распределялись между двумя
    // экземплярами. В журнале это было видно как три строки
    // «WebSocket: listening on port 81» подряд при одной загрузке.
    // Остановка делает перезапуск идемпотентным.
    server_.stop();

    if (port == WS_PORT) {
        server_.begin();          // порт уже задан конструктором
    } else {
        server_ = WiFiServer(port);
        server_.begin();
    }
    server_.setNoDelay(true);
    count_ = 0;
    logPrint(tlog::LVL_INFO, "WebSocket: listening on port %u", (unsigned)port);
    return true;
}

void WebSocketServer::stop() {
    for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
        if (clients_[i].sock) drop(i);
    }
    server_.stop();
    count_ = 0;
}

// ---------------------------------------------------------------------------
//  Приём соединения и рукопожатие
// ---------------------------------------------------------------------------
void WebSocketServer::acceptNew() {
    // available(uint8_t*) помечен как deprecated в пользу accept().
    WiFiClient incoming = server_.accept();
    if (!incoming) return;

    uint8_t slot = 0xFF;
    for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
        if (!clients_[i].sock) { slot = i; break; }
    }
    if (slot == 0xFF) {
        // [BUG-034] Отказ логируем. Раньше здесь не было ни строки, и
        // причина «устройство живо, но вкладка показывает offline»
        // была невидима: для браузера отказ в рукопожатии неотличим от
        // обрыва сети, а в журнале не появлялось ничего.
        logPrint(tlog::LVL_WARN,
                 "WebSocket: no free slot (limit %u), rejecting client",
                 (unsigned)MAX_CLIENTS);
        incoming.print(F("HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\n"));
        incoming.stop();
        return;
    }

    clients_[slot].sock      = incoming;
    clients_[slot].sock.setNoDelay(true);
    clients_[slot].sock.setTimeout(200);
    clients_[slot].handshaked = false;
    clients_[slot].rxLen     = 0;
    // [FIX] hsLen обязан обнуляться здесь. Раньше сбрасывались только
    // handshaked и rxLen, а hsLen — нет, поэтому при повторном занятии
    // слота новый клиент дописывал свои заголовки поверх заголовков
    // предыдущего: hsComplete() находил чужой «\r\n\r\n», вычислялся
    // accept по чужому ключу, и браузер отвергал рукопожатие. После
    // первого же неудачного подключения ломались все последующие.
    clients_[slot].hsLen     = 0;
    clients_[slot].lastMs    = millis();
    if (count_ < MAX_CLIENTS) count_++;
}

bool WebSocketServer::hsComplete(const uint8_t* buf, uint16_t len) {
    // Ищем терминатор заголовков в буфере произвольного размера.
    if (len < 4) return false;
    for (uint16_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') return true;
    }
    return false;
}

bool WebSocketServer::handshake(uint8_t i) {
    Client& c = clients_[i];
    if (!c.sock.connected()) return false;

    // [BUG-014] Раньше здесь был цикл с delay(1) на 300 мс, то есть
    // обработчик соединения блокировал ВЕСЬ основной цикл: до 300 мс на
    // клиента и до 1.2 с на четырёх клиентов. Для термостата это значило
    // пропущенные тики датчиков и регулятора.
    //
    // Теперь функция забирает доступные байты, накапливает их в c.rx и
    // СРАЗУ возвращает управление. Продолжение — на следующем проходе
    // loop(). Таймаут отслеживается в service() через lastMs.
    if (c.hsLen == 0) c.lastMs = millis();

    const int avail = c.sock.available();
    for (int k = 0; k < avail && c.hsLen < sizeof(c.rx); k++) {
        c.rx[c.hsLen++] = (uint8_t)c.sock.read();
    }

    // Заголовки целиком не поместились (или клиент прислал мусор) — сбрасываем.
    if (c.hsLen >= sizeof(c.rx)) return false;
    if (!hsComplete(c.rx, c.hsLen)) return false;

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
            char a = c.rx[p + q];
            char b = kKeyHeader[q];
            if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
            if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
            if (a != b) { match = false; break; }
        }
        if (match) { kp = p + kHeaderLen; break; }
    }
    if (kp < 0) return false;

    while (kp < c.hsLen && c.rx[kp] == ' ') kp++;
    int ke = kp;
    while (ke < c.hsLen && c.rx[ke] != '\r' && c.rx[ke] != '\n') ke++;

    const int keyLen = ke - kp;
    if (keyLen <= 0 || keyLen > WS_MAX_KEY_LEN) return false;

    // Sec-WebSocket-Accept = base64(SHA1(key + GUID))
    //
    // WS_GUID — массив, поэтому sizeof(WS_GUID_LEN) корректно и означает
    // длину строки без завершающего нуля.
    char concat[WS_MAX_KEY_LEN + WS_GUID_LEN + 1];
    if ((size_t)keyLen + WS_GUID_LEN > sizeof(concat)) return false;
    memcpy(concat, c.rx + kp, (size_t)keyLen);
    memcpy(concat + keyLen, WS_GUID, WS_GUID_LEN);

    uint8_t digest[20];
    port::sha1(concat, (size_t)keyLen + WS_GUID_LEN, digest);

    // base64 вручную, без переводов строк: рукопожатие требует одну строку.
    // Раньше здесь был base64::encode() из ядра ESP8266, которого на ESP32
    // нет; своя реализация нужна в любом случае, потому что ядерная умеет
    // переводы строк. Размер: 20 байт -> 28 символов.
    char accept[32];
    if (port::base64Encode(digest, sizeof(digest), accept, sizeof(accept)) == 0) {
        return false;
    }

    String resp;
    resp.reserve(160);
    resp += F("HTTP/1.1 101 Switching Protocols\r\n");
    resp += F("Upgrade: websocket\r\n");
    resp += F("Connection: Upgrade\r\n");
    resp += F("Sec-WebSocket-Accept: ");
    resp += accept;
    resp += F("\r\n\r\n");

    // [L-03] flush() здесь НЕ вызываем — ровно по той же причине, по которой его
    // нет в sendText(): flush() ждёт полной отправки буфера, то есть на клиенте
    // с узким окном приёмника цикл отопления встаёт на сотни миллисекунд.
    //
    // Раньше это стояло только в рукопожатии, и заметить дефект было трудно:
    // рукопожатие одно на подключение, а рассылка кадров — каждый секунду, так
    // что в журнале это выглядело как единичная задержка в момент connect.
    //
    // Ответ уйдёт без участия кода: данные лежат в буфере lwip, и кроме того
    // сразу после рукопожатия ставится snapshotPending_, то есть в тот же
    // проход петли в этот же сокет пишется полный снимок и выталкивает
    // буфер. Порядок байт lwip сохраняет сам.
    c.sock.print(resp);
    c.handshaked = true;
    c.lastMs = millis();

    // [5.1] Просим web::loop() отдать новому клиенту полный снимок.
    // Раньше клиент после рукопожатия получал только живые кадры, которых
    // ждал либо refreshAll() (гонка с открытием сокета), либо первый
    // 30-секундный опрос. Снимок снимает гонку: reconnect становится
    // самодостаточным, а интерфейс не показывает пустое состояние.
    snapshotPending_ = true;

    logPrint(tlog::LVL_DEBUG, "WebSocket: client %u connected", (unsigned)i);
    return true;
}

// ---------------------------------------------------------------------------
//  Отправка кадра
// ---------------------------------------------------------------------------

// [BUG-026] Запись в сокет ограничена по готовности принять данные.
//
// Наблюдение: при живом WebSocket петля вставала на десятки секунд,
// watchdog срабатывал и гасил реле. Причина здесь. send() у ESP8266
// БЛОКИРУЮЩИЙ: если клиент не читает (вкладка браузера в фоне, телефон с
// выключенным экраном, ноутбук уснул), окно TCP заполняется, и write()
// ждёт — столько, сколько клиент молчит. Раньше это не проявлялось
// только потому, что кадры не отправлялись вовсе: до починки рукопожатия
// клиент не подключался, и ветка broadcastText не выполнялась ни разу.
//
// Решение: не писать в сокет, который не готов принять кадр. Клиент,
// не читающий данные, отключается вместо того, чтобы держать петлю.
//
// [L-01] Проверка availableForWrite() снимает «не поместился», но не снимает
// ЧАСТИЧНУЮ запись. write() возвращает фактически записанное число байт, и оно
// может оказаться меньше длины даже тогда, когда окно на проверке было достаточным
// (окно двигается, lwip отдаёт место под retransmit и т.п.). Кадр при этом уже
// лежит в потоке частично, то есть границы сообщений у клиента разъехались, и
// дальнейшие кадры он прочитает как продолжение обрезанного.
//
// Поэтому частичная запись — не «не поместился», а испорченный поток:
// она помечается отдельно, и вызывающий рвёт соединение сразу, а не через
// WS_DROP_AFTER_MS. Молча ждать 30 с, отправляя в испорченный поток, — это ровно
// тот случай, когда интерфейс выглядит «устройство перестало обновляться».
bool WebSocketServer::sendFrame(uint8_t i, uint8_t opcode, const uint8_t* payload, size_t len,
                                bool* streamBroken) {
    if (streamBroken) *streamBroken = false;

    Client& c = clients_[i];
    if (!c.handshaked || !c.sock.connected()) return false;

    const size_t total = len + 10;   // заголовок кадра + полезная нагрузка
    const int writable = port::wsSendWindow(c.sock);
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

    // [L-01] Каждая из двух записей проверяется на ПОЛНОТУ, и частичная
    // запись помечается: байты уже в потоке, откатить их нельзя.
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
    // flush() НЕ вызываем: он ждёт полной отправки буфера, то есть ровно то
    // же блокирование. Данные lwip отправит сам в фоне петли.
    return true;
}

// ---------------------------------------------------------------------------
//  Обслуживание клиента
// ---------------------------------------------------------------------------
void WebSocketServer::service(uint8_t i) {
    Client& c = clients_[i];

    if (!c.sock) { drop(i); return; }
    if (!c.sock.connected()) { drop(i); return; }

    if (!c.handshaked) {
        // [BUG-014] handshake() больше не блокирует: он накапливает
        // заголовки между проходами и возвращает false, пока они не
        // пришли полностью. Раньше «не завершилось за один вызов» означало
        // «отключить клиента», что с блочирующей версией работало только
        // потому, что та успевала дочитать всё за один раз.
        //
        // Теперь отключаем по ТАЙМАУТУ, а не по факту неполноты.
        if (!handshake(i)) {
            if ((uint32_t)(millis() - c.lastMs) > HANDSHAKE_TIMEOUT_MS) {
                // [BUG-035] Логируем ПРИЧИНУ. Раньше здесь был безмолвный
                // drop(), и клиент, чьи заголовки не поместились в буфер,
                // выглядел снаружи так же, как клиент с обрывом сети:
                // браузер молча уходил в опрос, в журнале не было ничего.
                // По счётчику видно, что клиент подключался и сразу отвалился.
                if (c.hsLen >= sizeof(c.rx)) {
                    logPrint(tlog::LVL_WARN,
                             "WebSocket: client %u sent %u+ B of headers, buffer is %u B"
                             " - increase rx[] in websocket.h",
                             (unsigned)i, (unsigned)c.hsLen, (unsigned)sizeof(c.rx));
                } else {
                    logPrint(tlog::LVL_DEBUG,
                             "WebSocket: client %u handshake incomplete (%u B), dropping",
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
                        // [A-L10] Клиент обязан маскировать payload
                        // (RFC 6455), поэтому ответ должен содержать
                        // РАСКОДИРОВАННЫЕ данные. Раньше маска копировалась
                        // в pong как есть, и любой клиент, проверяющий
                        // содержимое ping/pong, получал мусор вместо своих
                        // же байт. Ключ — последние 4 байта заголовка кадра,
                        // то есть начинается за 4 байта до конца hdrLen.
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
        // намеренно: браузер шлёт только ping/close, а читать кадр целиком
        // на этом размере выигрыша не даёт — зато остаётся предсказуемая
        // сложность обслуживания сокета в петле.
        c.rxLen = 0;   // содержимое входящих сообщений нам не нужно
    }
    // --- контроль мёртвого соединения ---
    c.lastMs = millis();
}

void WebSocketServer::drop(uint8_t i) {
    if (clients_[i].sock) {
        clients_[i].sock.stop();
        clients_[i].sock = WiFiClient();
    }
    clients_[i].handshaked = false;
    clients_[i].rxLen = 0;
    clients_[i].hsLen = 0;
    clients_[i].stallMs = 0;   // [BUG-033] клиент отключён — счётчик простоя не нужен
    if (count_) count_--;
    logPrint(tlog::LVL_DEBUG, "WebSocket: client %u disconnected", (unsigned)i);
}

// ---------------------------------------------------------------------------
//  Публичный цикл
// ---------------------------------------------------------------------------
void WebSocketServer::loop() {
    acceptNew();
    for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
        if (clients_[i].sock) service(i);
    }
}

bool WebSocketServer::broadcastText(const char* text) {
    if (!text || count_ == 0) return false;
    const size_t len = strlen(text);
    if (len == 0 || len >= 65536) return false;

    const uint32_t now = millis();
    bool sent = false;
    for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
        if (!clients_[i].handshaked) continue;

        bool broken = false;
        if (sendFrame(i, OP_TEXT, reinterpret_cast<const uint8_t*>(text), len, &broken)) {
            clients_[i].stallMs = 0;
            sent = true;
            continue;
        }

        // [L-01] Кадр записан частично: поток байтов испорчен, клиент больше не
        // сошлётся на границы сообщений. Рвём сразу. Ждать тут нечего: счётчик
        // простоя ниже рассчитан на «окно не освободилось», а это другая
        // причина, и промедление на 30 с только добавит мусорных кадров.
        if (broken) {
            logPrint(tlog::LVL_WARN,
                     "WebSocket: client %u truncated the frame, dropping at once", (unsigned)i);
            drop(i);
            continue;
        }

        // [BUG-033] Кадр не поместился. Это НЕ повод рвать соединение:
        // короткий провал буфера отправки бывает у любого браузера,
        // особенно в фоновой вкладке. Считаем, сколько клиент не
        // забирает данные, и отключаем только при настоящем зависании.
        //
        // [5.1] Первая неудача печатается: по ней видно реальный размер окна
        // отправки, то есть сколько байт кадр обязан укладывать в принципе.
        Client& c = clients_[i];
        if (c.stallMs == 0) {
            c.stallMs = now;
            logPrint(tlog::LVL_INFO,
                     "WebSocket: frame of %u bytes does not fit %u B of send window",
                     (unsigned)(len + 10), (unsigned)port::wsSendWindow(c.sock));
        } else if ((uint32_t)(now - c.stallMs) >= WS_DROP_AFTER_MS) {
            logPrint(tlog::LVL_WARN,
                     "WebSocket: client %u not draining for %u s, dropping",
                     (unsigned)i, (unsigned)(WS_DROP_AFTER_MS / 1000));
            drop(i);
        }
    }
    return sent;
}

} // namespace th
