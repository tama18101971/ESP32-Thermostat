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

// Слот полезной нагрузки — один на всю очередь. Занятость обозначается тем, что
// команда с данными в s_ring ещё не вынута: отдельный флаг не нужен иначе,
// что опаснее: команда в кольце и флаг занятости могли бы разойтись, и слот
// остался бы помеченным занятым навсегда.
//
// s_payloadCmd обязателен и не является избыточным. Кольцо допускает команды
// БЕЗ данных впереди команды с данными (перезагрузка, затем уставка), и тогда
// первая забрала бы чужое тело: без этого поля kReboot получил бы настройки, а
// kApplySettings пришёл бы к loop() с пустым телом. На ESP8266 такой порядок
// невозможен (за проход петли обслуживается ровно один запрос), а на ESP32
// задача AsyncTCP ставит команды без всякой очереди - то есть ровно там,
// где это и ломается.
Payload s_payload;
Cmd     s_payloadCmd   = Cmd::kNone;
bool    s_payloadUsed  = false;

} // namespace

bool postCommand(const Command& c) {
    return postCommandWithPayload(c, Payload());
}

bool postCommandWithPayload(const Command& c, const Payload& p) {
    if (c.kind == Cmd::kNone) return true;

    const bool carriesPayload =
        (c.kind == Cmd::kApplySettings || c.kind == Cmd::kApplySchedule ||
         c.kind == Cmd::kApplyNetwork);

    if (carriesPayload) {
        if (s_payloadUsed) return false;
        // Тело слота пишется ДО публикации команды в кольце: потребитель
        // увидит команду и после этого прочитает уже готовое тело.
        s_payload    = p;
        s_payloadCmd = c.kind;
        s_payloadUsed = true;
    }

    const uint8_t head = s_head;
    const uint8_t next = (uint8_t)((head + 1) % kRingSize);
    // Один слот оставляется свободным намеренно: иначе «голова == хвост» означало
    // бы и пустую, и полную очередь, и требовало бы отдельного счётчика.
    if (next == s_tail) {
        if (carriesPayload) {                      // команда не встала — тело тоже нет
            s_payloadUsed = false;
            s_payloadCmd  = Cmd::kNone;
        }
        return false;
    }

    s_ring[head] = c;
    s_head = next;              // публикация: тело видно потребителю после этого
    return true;
}

bool popCommand(Command& out, Payload& outPayload) {
    if (s_tail == s_head) return false;

    out = s_ring[s_tail];
    s_tail = (uint8_t)((s_tail + 1) % kRingSize);

    // Тело отдаётся ТОЛЬКО той команде, для которой оно предназначено.
    if (s_payloadUsed && s_payloadCmd == out.kind) {
        outPayload = s_payload;
        s_payloadUsed = false;
        s_payloadCmd  = Cmd::kNone;
    } else {
        outPayload = Payload();
    }
    return true;
}

uint8_t pendingCommands() {
    const uint8_t head = s_head;
    const uint8_t tail = s_tail;
    return (uint8_t)((head + kRingSize - tail) % kRingSize);
}

} // namespace web
} // namespace th