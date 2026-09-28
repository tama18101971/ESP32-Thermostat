/**
 * websocket.cpp — минимальный WebSocket-сервер (RFC 6455).
 */
#include "websocket.h"
#include "config.h"
#include "log.h"

#include <base64.h>
#include <Hash.h>
#include <string.h>

namespace th {

// "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
static const char* WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

enum WsOpcode : uint8_t {
    OP_CONT   = 0x0,
    OP_TEXT   = 0x1,
    OP_BINARY = 0x2,
    OP_CLOSE  = 0x8,
    OP_PING   = 0x9,
    OP_PONG   = 0xA
};

bool WebSocketServer::begin(uint16_t port) {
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
        // Все слоты заняты — вежливо закрываем.
        incoming.print(F("HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\n"));
        incoming.stop();
        return;
    }

    clients_[slot].sock      = incoming;
    clients_[slot].sock.setNoDelay(true);
    clients_[slot].sock.setTimeout(200);
    clients_[slot].handshaked = false;
    clients_[slot].rxLen     = 0;
    clients_[slot].lastMs    = millis();
    if (count_ < MAX_CLIENTS) count_++;
}

bool WebSocketServer::handshake(uint8_t i) {
    Client& c = clients_[i];
    if (!c.sock.connected()) return false;

    // Ждём заголовки запроса (не дольше 200 мс — задано setTimeout).
    uint32_t start = millis();
    String   req;
    while (!req.endsWith(F("\r\n\r\n")) && (millis() - start) < 300) {
        if (!c.sock.available()) { delay(1); continue; }
        req += c.sock.readStringUntil('\n');
    }
    if (!req.endsWith(F("\r\n\r\n"))) return false;

    // Извлекаем Sec-WebSocket-Key
    int  kp = req.indexOf(F("Sec-WebSocket-Key:"));
    if (kp < 0) return false;
    kp += 18;
    while (kp < (int)req.length() && req[kp] == ' ') kp++;
    int ke = req.indexOf('\r', kp);
    if (ke < 0) ke = req.length();

    String key = req.substring(kp, ke);
    key.trim();
    if (key.length() == 0) return false;

    // Sec-WebSocket-Accept = base64(SHA1(key + GUID))
    String concat = key + WS_GUID;
    uint8_t digest[20];
    sha1(reinterpret_cast<const uint8_t*>(concat.c_str()), concat.length(), digest);
    const String accept = base64::encode(digest, 20, false);

    String resp;
    resp.reserve(160);
    resp += F("HTTP/1.1 101 Switching Protocols\r\n");
    resp += F("Upgrade: websocket\r\n");
    resp += F("Connection: Upgrade\r\n");
    resp += F("Sec-WebSocket-Accept: ");
    resp += accept;
    resp += F("\r\n\r\n");

    c.sock.print(resp);
    c.sock.flush();
    c.handshaked = true;
    c.lastMs = millis();

    logPrint(tlog::LVL_DEBUG, "WebSocket: client %u connected", (unsigned)i);
    return true;
}

// ---------------------------------------------------------------------------
//  Отправка кадра
// ---------------------------------------------------------------------------
bool WebSocketServer::sendFrame(uint8_t i, uint8_t opcode, const uint8_t* payload, size_t len) {
    Client& c = clients_[i];
    if (!c.handshaked || !c.sock.connected()) return false;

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

    if (c.sock.write(hdr, n) != n) return false;
    if (len && c.sock.write(payload, len) != len) return false;
    c.sock.flush();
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
        if (!handshake(i)) drop(i);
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
                        sendFrame(i, OP_PONG, pong, n);
                    }
                }
            }
        }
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

void WebSocketServer::broadcastText(const char* text) {
    if (!text || count_ == 0) return;
    const size_t len = strlen(text);
    if (len == 0 || len >= 65536) return;
    for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
        if (clients_[i].handshaked) {
            sendFrame(i, OP_TEXT, reinterpret_cast<const uint8_t*>(text), len);
        }
    }
}

} // namespace th
