/**
 * command_queue.cpp — кольцо команд между сетевым обработчиком и loop().
 *
 * Реализация намеренно предельно простая: кольцо (command_ring.h) плюс ОДИН
 * std::mutex вокруг post/pop/pending. Всё, что сложнее, здесь было бы враньём.
 *
 * ЗАЧЕМ МЬЮТЕКС. До интеграции MQTT писатель был один (задача AsyncTCP на
 * ESP32), и кольцо было SPSC: два индекса, каждый пишет только своя сторона.
 * С MQTT писателей стало два — задача AsyncTCP (HTTP) и сам loop() (MQTT-колбэк
 * из mqtt().tick()). На ESP32 это разные потоки, и оба зовут post*(). Мьютекс
 * делает post/pop/pending атомарными; слот payload остаётся один, поэтому
 * «два писателя» не превращаются в «два слота».
 *
 * На ESP8266 std::mutex — пустышка (тулчейн без gthreads): там писатель и
 * читатель один поток, и это ровно то поведение, что было раньше. #ifdef по
 * платформе не нужен и запрещён (scripts/platform_guard.py).
 */
#include "command_queue.h"
#include "port/sys.h"

namespace th {
namespace web {

namespace {

// Восемь команд — более чем достаточно: сеть обслуживается в том же проходе
// петли, что и разбор очереди, поэтому единственный способ переполнить очередь
// на ESP8266 — это клиент, шлющий заведомо много заведомо быстрых запросов подряд.
// Восемь заведомо переживает любой обрыв: если очередь полна, обработчик
// получает false и отвечает клиенту 503, то есть ситуация видна, а не теряется.
CommandRing<8> s_ring;

} // namespace

// Мьютекс — в порте: на ESP8266 это пустышка (один поток), на ESP32 настоящий
// std::mutex. См. port/sys.h (lockAcquire/lockRelease) и command_queue.h.
bool postCommand(const Command& c) {
    port::LockGuard g;
    return s_ring.post(c);
}

bool postCommandWithPayload(const Command& c, const Payload& p) {
    port::LockGuard g;
    return s_ring.post(c, p);
}

bool popCommand(Command& out, Payload& outPayload) {
    port::LockGuard g;
    return s_ring.pop(out, outPayload);
}

uint8_t pendingCommands() {
    port::LockGuard g;
    return s_ring.pending();
}

} // namespace web
} // namespace th
