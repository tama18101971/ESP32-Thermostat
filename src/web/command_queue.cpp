/**
 * command_queue.cpp — кольцо команд между сетевым обработчиком и loop().
 *
 * Реализация намеренно предельно простая: два индекса и массив. Всё, что
 * сложнее, здесь было бы враньём — на ESP8266 писатель и читатель это один и
 * тот же поток, и никакой синхронизации не требуется вовсе, а на ESP32
 * единственная разделяемая величина — индексы, каждый из которых пишет только
 * своя сторона.
 *
 * Порядок публикации данных команды: сначала пишется тело слота, потом
 * публикуется хвост (volatile). Покупатель читает голову, читает тело, и только
 * потом двигает голову. Это даёт нужный порядок без критических секций.
 */
#include "command_queue.h"

namespace th {
namespace web {

namespace {

// Восемь команд — более чем достаточно: сеть обслуживается в том же проходе
// петли, что и разбор очереди, поэтому единственный способ переполнить очередь
// на ESP8266 — это клиент, шлющий заведомо много заведомо быстрых запросов подряд.
// Восемь заведомо переживает любой обрыв: если очередь полна, обработчик
// получает false и отвечает клиенту 503, то есть ситуация видна, а не теряется.
constexpr uint8_t kRingSize = 8;

Command s_ring[kRingSize];
volatile uint8_t s_head = 0;   ///< следующий слот для записи — пишет только продюсер
volatile uint8_t s_tail = 0;   ///< следующий слот для чтения — пишет только потребитель

} // namespace

bool postCommand(const Command& c) {
    if (c.kind == Cmd::kNone) return true;

    const uint8_t head = s_head;
    const uint8_t next = (uint8_t)((head + 1) % kRingSize);
    // Один слот оставляется свободным намеренно: иначе «голова == хвост» означало
    // бы и пустую, и полную очередь, и требовало бы отдельного счётчика.
    if (next == s_tail) return false;

    s_ring[head] = c;
    s_head = next;              // публикация: тело видно потребителю после этого
    return true;
}

bool popCommand(Command& out) {
    if (s_tail == s_head) return false;

    out = s_ring[s_tail];
    s_tail = (uint8_t)((s_tail + 1) % kRingSize);
    return true;
}

uint8_t pendingCommands() {
    const uint8_t head = s_head;
    const uint8_t tail = s_tail;
    return (uint8_t)((head + kRingSize - tail) % kRingSize);
}

} // namespace web
} // namespace th