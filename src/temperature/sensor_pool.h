// ===========================================================================
//  sensor_pool.h — реестр известных датчиков и назначение каналов
// ===========================================================================
//
//  Слой датчиков не умеет ни освободить канал, ни принять новый датчик:
//  привязка «канал ↔ ROM-адрес» вечна и снимается только factory reset. Здесь
//  живут ПРАВИЛА, которые это меняют, без единой строки Arduino-кода.
//
//  Разделение на два понятия:
//
//    Реестр  (NVS, до SP_MAX_SLOTS записей) — «я знаю эти датчики», независимо
//                                                 от того, в каком канале они сейчас.
//    Канал   (ОЗУ, ровно SP_CHANNELS)         — «этот датчик я сейчас читаю
//                                                 и по нему регулирую».
//
//  Канал ссылается на слот реестра (slotOf[chan]), а не хранит адрес напрямую.
//  Отсюда и слова «освободить», «перепривязать», «вернуть старого».
//
//  ЧИСТОЕ ПРАВИЛО, А НЕ КОД ПРОШИВКИ. Файл включён в temperature.cpp и в
//  нативный тест — по прецеденту divergence.h, stuck.h, mode_debounce.h,
//  clamp.h. Если бы правило жило прямо в Arduino-коде, нативный тест
//  проверял бы его копию и расходился с прошивкой, а ошибка в нём стоила бы
//  простоя отопления или, наоборот, перегрева.
//
//  ГЛАВНОЕ ОГРАНИЧЕНИЕ, ЗАФИКСИРОВАННОЕ СОЗНАТЕЛЬНО. Каналов ровно два, и это
//  не настройка: SensorAddrsPayload исторически хранил два ROM-адреса. Три
//  датчика на шине — значит один останется без канала, и читать все три
//  одновременно нельзя. Реестр лишь ЗАПОМИНАЕТ лишние адреса, чтобы узнать их
//  при возврате, но не расширяет число каналов.
// ===========================================================================

#pragma once

#include <stdint.h>
#include <string.h>

namespace th {
namespace sp {

// Сколько адресов помним. При обмене датчиков на 4 хватает с запасом;
// переполнение обрабатывается явно (реестр полон → лишний игнорируется).
static const uint8_t SP_MAX_SLOTS = 4;

// Каналов РОВНО ДВА. См. ограничение выше.
static const uint8_t SP_CHANNELS = 2;

enum Action : uint8_t {
    ACT_NONE = 0,       // ничего не изменилось
    ACT_RELEASE,         // канал отпущен: датчик подтверждённо отсутствует
    ACT_ASSIGN_KNOWN,    // канал занял адрес, уже известный по реестру
    ACT_ASSIGN_NEW,      // канал занял новый адрес, добавленный в реестр
};

/**
 * Состояние реестра в ОЗУ. Соответствует SensorAddrsPayload в NVS, но без
 * полей хранения — здесь только то, что нужно для решения.
 */
struct State {
    uint8_t rom[SP_MAX_SLOTS][8];  // известные адреса
    bool    known[SP_MAX_SLOTS];   // 1 = слот валиден
    int8_t  slotOf[SP_CHANNELS];   // слот реестра канала, -1 = канал свободен
    uint8_t absentScans[SP_CHANNELS];  // ресканов подряд без присутствия
    // [R7] Сколько ресканов подряд каждый слот отсутствует на шине. Именно по
    // этому счётчику выбирается, кого забыть при нехватке места: устройство,
    // которого нет неделями, забывается первым, а вернувшийся вчера — нет.
    uint8_t slotAbsentScans[SP_MAX_SLOTS];
    // Слот, вытесненный последним вызовом registerRom(), либо -1, и АДРЕС,
    // который в нём лежал ДО вытеснения. Адрес нужен отдельно: слот после
    // вытеснения немедленно занимает новый датчик, и чтение rom[evictedSlot]
    // дало бы адрес нового — то есть лог сообщал бы, что вытеснили того, кого
    // как раз и подключили.
    int8_t  evictedSlot;
    uint8_t evictedRom[8];
};

/** Свежее состояние: пустой реестр, оба канала свободны. */
inline void reset(State& s) {
    memset(s.rom, 0, sizeof(s.rom));
    memset(s.known, 0, sizeof(s.known));
    memset(s.slotAbsentScans, 0, sizeof(s.slotAbsentScans));
    s.evictedSlot = -1;
    memset(s.evictedRom, 0, sizeof(s.evictedRom));
    for (uint8_t i = 0; i < SP_CHANNELS; i++) {
        s.slotOf[i]      = -1;
        s.absentScans[i] = 0;
    }
}

inline bool romEq(const uint8_t* a, const uint8_t* b) {
    return memcmp(a, b, 8) == 0;
}

/** Слот реестра с этим адресом, либо -1. */
inline int8_t findSlot(const State& s, const uint8_t* rom) {
    for (uint8_t k = 0; k < SP_MAX_SLOTS; k++) {
        if (s.known[k] && romEq(s.rom[k], rom)) return (int8_t)k;
    }
    return -1;
}

/** Какой канал занимает этот адрес, либо -1. */
inline int8_t channelOfRom(const State& s, const uint8_t* rom) {
    for (uint8_t i = 0; i < SP_CHANNELS; i++) {
        if (s.slotOf[i] >= 0 && romEq(s.rom[s.slotOf[i]], rom)) return (int8_t)i;
    }
    return -1;
}

/** Первый свободный слот реестра, либо -1. */
inline int8_t freeSlot(const State& s) {
    for (uint8_t k = 0; k < SP_MAX_SLOTS; k++) {
        if (!s.known[k]) return (int8_t)k;
    }
    return -1;
}

/** Есть ли этот адрес среди найденных на шине. */
inline bool isPresent(const uint8_t* found, uint8_t foundCount, const uint8_t* rom) {
    for (uint8_t f = 0; f < foundCount && f < 8; f++) {
        if (romEq(found + (size_t)f * 8, rom)) return true;
    }
    return false;
}

/** Освободить канал. Адрес остаётся в реестре — это и есть «вернуть старого». */
inline void releaseChannel(State& s, uint8_t channel) {
    if (channel >= SP_CHANNELS) return;
    s.slotOf[channel]      = -1;
    s.absentScans[channel] = 0;
}

/**
 * [R7] Кого забыть, если реестр полон, а пришёл новый датчик.
 *
 * Кандидат — слот, который НЕ ЗАНЯТ каналом и отсутствует на шине дольше
 * всех. Занятый каналом слот вытеснять нельзя: это датчик, который прямо
 * сейчас читается или подтверждённо отсутствует и вот-вот освободит канал.
 *
 * Срока жизни у слотов нет намеренно. «Забыть через неделю» означало бы
 * потерять возможность вернуть старый датчик, даже если он вернётся через
 * месяц. Место освобождается только тогда, когда оно реально понадобилось,
 * и только за устройство, которого и так уже нет.
 *
 * При SP_MAX_SLOTS > SP_CHANNELS кандидат существует всегда: каналов два,
 * значит минимум два слота не заняты.
 */
inline int8_t evictionCandidate(const State& s) {
    int8_t best = -1;
    uint8_t bestAbsent = 0;
    for (uint8_t k = 0; k < SP_MAX_SLOTS; k++) {
        if (!s.known[k]) continue;
        if (channelOfRom(s, s.rom[k]) >= 0) continue;   // занят каналом
        if (best < 0 || s.slotAbsentScans[k] > bestAbsent) {
            best = (int8_t)k;
            bestAbsent = s.slotAbsentScans[k];
        }
    }
    return best;
}

/**
 * [R7] Явно забыть адрес: освободить слот и снять его с канала, если он там
 * числится. Возвращает false, если адрес не был известен.
 */
inline bool forgetRom(State& s, const uint8_t* rom) {
    const int8_t slot = findSlot(s, rom);
    if (slot < 0) return false;
    const int8_t chan = channelOfRom(s, rom);
    if (chan >= 0) releaseChannel(s, (uint8_t)chan);
    s.known[slot] = false;
    s.slotAbsentScans[slot] = 0;
    return true;
}

/** Отметить присутствие ВСЕХ известных адресов на шине. Раз за рескан. */
inline void markBusPresence(State& s, const uint8_t* found, uint8_t foundCount) {
    for (uint8_t k = 0; k < SP_MAX_SLOTS; k++) {
        if (!s.known[k]) continue;
        if (isPresent(found, foundCount, s.rom[k])) {
            s.slotAbsentScans[k] = 0;
            continue;
        }
        if (s.slotAbsentScans[k] < 0xFF) s.slotAbsentScans[k]++;
    }
}

/**
 * Занять канал слотом реестра. ЗАПРЕЩЕНО назначать один адрес двум каналам
 * (R2) — проверка идёт по ВСЕМУ реестру, а не только по занятым каналам:
 * адрес, который канал только что освободил, уже не защищён, и без проверки
 * по реестру он достался бы второму каналу.
 */
inline bool assignChannel(State& s, uint8_t channel, int8_t slot) {
    if (channel >= SP_CHANNELS) return false;
    if (slot < 0 || slot >= (int8_t)SP_MAX_SLOTS || !s.known[slot]) return false;
    if (channelOfRom(s, s.rom[slot]) >= 0) return false;   // R2: адрес уже занят
    s.slotOf[channel]      = slot;
    s.absentScans[channel] = 0;
    return true;
}

/**
 * Добавить адрес в реестр. Возвращает новый слот либо -1.
 *
 * [R7] Если свободных слотов нет, место освобождается вытеснением: слот,
 * который не занят каналом и отсутствует на шине дольше всех. В evictedSlot
 * кладётся номер вытесненного слота, чтобы вызывающий сказал об этом в журнал.
 */
inline int8_t registerRom(State& s, const uint8_t* rom) {
    const int8_t exist = findSlot(s, rom);
    if (exist >= 0) return exist;
    int8_t k = freeSlot(s);
    if (k < 0) {
        k = evictionCandidate(s);
        if (k < 0) return -1;                 // все слоты заняты каналами
        // Адрес вытесняемого снимаем ДО перезаписи: иначе вызывающий прочтёт
        // в слоте уже новый адрес и напишет в журнал, что вытеснили нового.
        memcpy(s.evictedRom, s.rom[k], 8);
        s.known[k] = false;                    // слот освобождён под новый
        s.evictedSlot = k;
    }
    memcpy(s.rom[k], rom, 8);
    s.known[k] = true;
    s.slotAbsentScans[k] = 0;
    return k;
}

/**
 * Один рескан для одного канала.
 *
 * @param s          состояние реестра (меняется по месту)
 * @param channel    0 или 1
 * @param found      адреса, найденные на шине, по 8 байт, без пропусков
 * @param foundCount сколько их (не больше 8)
 * @param threshold  сколько ресканов подряд нужно для освобождения
 * @return что сделать вызывающему
 */
inline Action step(State& s, uint8_t channel, const uint8_t* found,
                   uint8_t foundCount, uint8_t threshold) {
    if (channel >= SP_CHANNELS) return ACT_NONE;
    if (threshold == 0) threshold = 1;

    // --- канал занят: считаем отсутствие -----------------------------------
    if (s.slotOf[channel] >= 0) {
        if (isPresent(found, foundCount, s.rom[s.slotOf[channel]])) {
            s.absentScans[channel] = 0;   // появился — счётчик сброшен
            return ACT_NONE;
        }
        // [R1] Отсутствие подтверждается НЕСКОЛЬКИМИ ресканами. Один рескан —
        // это ещё не пропажа: так выглядит и наводка от реле, и просадка
        // питания при коммутации. Без подтверждения канал освободился бы от
        // одной наводки, и его занял бы чужой адрес.
        if (s.absentScans[channel] < 0xFF) s.absentScans[channel]++;
        if (s.absentScans[channel] < threshold) return ACT_NONE;
        releaseChannel(s, channel);
        return ACT_RELEASE;
    }

    // --- канал свободен: ищем, кого в него посадить ------------------------
    // Приоритет: сначала ИЗВЕСТНЫЙ датчик, потом новый. Это и есть ответ на
    // исходный вопрос — и вернувшийся старый, и новый будут узнаны, но
    // читать одновременно можно только два.
    for (uint8_t k = 0; k < SP_MAX_SLOTS; k++) {
        if (!s.known[k]) continue;
        if (!isPresent(found, foundCount, s.rom[k])) continue;
        if (channelOfRom(s, s.rom[k]) >= 0) continue;   // R2: уже в другом канале
        assignChannel(s, channel, (int8_t)k);
        return ACT_ASSIGN_KNOWN;
    }
    for (uint8_t f = 0; f < foundCount && f < 8; f++) {
        const uint8_t* rom = found + (size_t)f * 8;
        if (channelOfRom(s, rom) >= 0) continue;         // R2: адрес уже занят
        const int8_t k = registerRom(s, rom);
        if (k < 0) break;                                 // реестр полон
        assignChannel(s, channel, k);
        return ACT_ASSIGN_NEW;
    }
    return ACT_NONE;
}

}  // namespace sp
}  // namespace th
