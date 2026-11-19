/**
 * storage.cpp — журнал записей с wear leveling (см. подробное описание в storage.h).
 */
#include "storage.h"
// [M-02] Чистое правило выбора самой свежей записи в слоте. Вынесено, чтобы
// нативный тест проверял то же решение, что работает здесь: на стенде проверить
// выбор записи нечем (некешируемый путь — только страницы графика, а график
// накапливается по часу).
#include "record_pick.h"
#include "log.h"
// Доступ к области флеша, в которой живёт журнал. Раньше здесь стоял
// #include <flash_hal.h> (ради FS_end) и прямые вызовы ESP.flash* —
// то есть платформа была вплетена в алгоритм журнала. Теперь всё платформенное
// живёт в src/port/flash.cpp, а здесь остаётся только арифметика слотов.
#include "port/flash.h"

namespace th {

// --- Константы формата -----------------------------------------------------
static const uint32_t REC_MAGIC    = 0x31434552UL;  // 'REC1'
static const uint32_t SLOT_MAGIC   = 0x314C4C53UL;  // 'SLS1'
static const uint32_t COMMIT_MARK  = 0xC0DEC0DEUL;

// --- Коды ошибок -----------------------------------------------------------
enum : uint32_t {
    ERR_NONE          = 0,
    ERR_BAD_RANGE     = 1,
    ERR_FLASH_READ    = 2,
    ERR_FLASH_WRITE   = 3,
    ERR_FLASH_ERASE   = 4,
    ERR_NO_SLOT       = 5,
    ERR_SLOT_HEADER   = 6,
    ERR_BAD_ARGUMENT  = 7,
    ERR_NO_SPACE      = 8
};

// ---------------------------------------------------------------------------
//  CRC-32/IEEE  (полином 0xEDB88320)
//  Таблица не используется: записи пишутся редко, а размер данных мал
//  (максимум 192 байта). Экономим 1 КБ Flash.
// ---------------------------------------------------------------------------
static inline uint32_t crcBegin() { return 0xFFFFFFFFUL; }

static uint32_t crcFeed(uint32_t crc, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    while (len--) {
        crc ^= *p++;
        for (uint8_t i = 0; i < 8; i++) {
            crc = (crc >> 1) ^ (0xEDB88320UL & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return crc;
}

static inline uint32_t crcEnd(uint32_t crc) { return crc ^ 0xFFFFFFFFUL; }

static inline uint32_t align4(uint32_t v) { return (v + 3u) & ~3u; }

uint32_t Storage::crc32(const void* data, size_t len) {
    return crcEnd(crcFeed(crcBegin(), data, len));
}

// ---------------------------------------------------------------------------
//  Низкий уровень: SPI Flash
//
//  Смещения здесь — от начала области журнала (не физические адреса).
//  Где область физически, решает port::FlashJournal; снабжено проверкой
//  границ, чтобы сбой в slotAddr() не оказался записью поверх файловой
//  системы или чужого раздела.
// ---------------------------------------------------------------------------
bool Storage::flashRead(uint32_t off, void* dst, size_t len) const {
    return port::flashJournal().read(off, dst, len);
}

bool Storage::flashWrite(uint32_t off, const void* src, size_t len) {
    if (len == 0) return true;
    return port::flashJournal().write(off, src, len);
}

bool Storage::flashEraseSlot(uint32_t slot) {
    // Стирается блок по индексу от начала области, а не сектор по адресу.
    const uint32_t t0 = millis();
    const bool ok = port::flashJournal().eraseBlock(slot);
    const uint32_t ms = (uint32_t)(millis() - t0);
    statEraseMsLast_ = ms;
    if (statEraseMsMax_ < ms) statEraseMsMax_ = ms;
    return ok;
}

// ---------------------------------------------------------------------------
//  Проверка диапазона NVS
//
//  ВАЖНО: смысл проверки сохранён — не дать журналу выйти за пределы своей
//  области, — но выражена она через границу самой области (inRange), а не
//  сравнением с TH_NVS_FORBIDDEN_FROM и размером микросхемы.
//
//  Почему так. Те сравнения с адресами были проверкой «не залезть в rfcal/wifi»,
//  то есть привязкой к адресному пространству ESP8266. На ESP32 такого
//  пространства нет: там есть раздел, и записать за его пределы нельзя в
//  принципе. Оставив проверку, мы потеряли бы возможность указать в коде
//  TH_FLASH_ERASE_BLOCK как единственный размер, который реально нужно знать
//  алгоритму.
//
//  begin() у FlashJournal дополнительно проверяет, что область найдена и что
//  её хватает на все слоты; здесь проверяется, что слоты не выходят за её
//  границы, что даёт то же самое для ESP8266 (область начинается там же и
//  кончается до запрещённых секторов).
// ---------------------------------------------------------------------------
bool Storage::validateRange() const {
    port::FlashJournal& fj = port::flashJournal();
    if (!fj.ready()) return false;

    const uint32_t blockSize = fj.blockSize();
    if (blockSize == 0) return false;

    // Слот обязан целиком помещаться в область.
    const uint32_t need = TH_NVS_SLOT_COUNT * TH_NVS_SECTOR_SIZE;
    if (TH_NVS_SECTOR_SIZE != blockSize) {
        // Алгоритм разметки завязан на TH_NVS_SECTOR_SIZE, а бэкенд стирает
        // блоками по blockSize(). Расхождение означало бы, что эрэйз одного
        // слота задевает соседний, — это порча данных, а не ошибка сборки.
        return false;
    }
    return need <= fj.capacityBytes();
}

// ---------------------------------------------------------------------------
//  Проверка, что хвост слота свободен для записи
// ---------------------------------------------------------------------------
bool Storage::tailIsErased(uint32_t slot, uint32_t fromOffset) const {
    if (fromOffset >= TH_NVS_SECTOR_SIZE) return false;

    alignas(4) static uint8_t buf[128];
    const uint32_t addr  = slotAddr(slot) + fromOffset;
    uint32_t       left  = TH_NVS_SECTOR_SIZE - fromOffset;

    while (left > 0) {
        uint32_t chunk = (left > sizeof(buf)) ? (uint32_t)sizeof(buf) : left;
        if (!flashRead(addr + (TH_NVS_SECTOR_SIZE - fromOffset - left), buf, chunk)) return false;
        for (uint32_t i = 0; i < chunk; i++) {
            if (buf[i] != 0xFF) return false;
        }
        left -= chunk;
    }
    return true;
}

// ---------------------------------------------------------------------------
//  Сканирование слота
// ---------------------------------------------------------------------------
bool Storage::scanSlot(uint32_t slot, SlotInfo& info) {
    info = SlotInfo();

    SlotHeader sh;
    if (!flashRead(slotAddr(slot), &sh, sizeof(sh))) return false;
    if (sh.magic != SLOT_MAGIC) return false;

    uint32_t c = crcBegin();
    c = crcFeed(c, &sh.magic,    4);
    c = crcFeed(c, &sh.baseSeq,  4);
    c = crcFeed(c, &sh.reserved, 4);
    if (crcEnd(c) != sh.crc) return false;

    info.headerValid = true;
    info.baseSeq     = sh.baseSeq;
    info.maxSeq      = 0;
    info.endOffset   = STORAGE_SLOT_HDR_SIZE;
    info.recordCount = 0;

    uint32_t off = STORAGE_SLOT_HDR_SIZE;

    while (off + sizeof(RecordHeader) <= TH_NVS_SECTOR_SIZE) {
        RecordHeader rh;
        if (!flashRead(slotAddr(slot) + off, &rh, sizeof(rh))) break;
        if (rh.magic != REC_MAGIC) break;
        if (rh.type == REC_INVALID || rh.type > REC_TYPE_MAX) break;
        if (rh.commit != (COMMIT_MARK ^ rh.sequence)) break;
        if (rh.length > STORAGE_MAX_PAYLOAD) break;

        const uint32_t recSize = sizeof(RecordHeader) + align4(rh.length);
        if (off + recSize > TH_NVS_SECTOR_SIZE) break;

        // Проверка CRC по содержимому записи.
        uint32_t cc = crcBegin();
        cc = crcFeed(cc, &rh.type,   2);
        cc = crcFeed(cc, &rh.length, 2);
        if (rh.length) {
            // payload читается блоками, чтобы не класть в стек 192 байта
            alignas(4) uint8_t chunk[64];
            uint32_t left = rh.length;
            uint32_t p    = 0;
            while (left) {
                uint32_t take = (left > sizeof(chunk)) ? (uint32_t)sizeof(chunk) : left;
                if (!flashRead(slotAddr(slot) + off + sizeof(RecordHeader) + p, chunk, take)) { left = 0; break; }
                cc = crcFeed(cc, chunk, take);
                p    += take;
                left -= take;
            }
            if (left) break;
        }
        if (crcEnd(cc) != rh.crc) break;

        // --- запись валидна ---
        if (rh.sequence > info.maxSeq) info.maxSeq = rh.sequence;
        info.recordCount++;
        info.endOffset = off + recSize;

        // Обновляем кэш значений, если эта запись новее уже известной.
        // Страницы графика (REC_GRAPH_P0..) НЕ кэшируются: на 8 типов
        // это ещё 1.6 КБ ОЗУ, которых не хватает стеку. Их значения
        // читаются из Flash напрямую в Storage::read().
        if (rh.length && rh.type <= REC_TYPE_MAX && cacheable(rh.type)) {
            Cache& cache = cache_[cacheIndex(rh.type)];
            if (!cache.valid || rh.sequence > cache.seq) {
                if (!flashRead(slotAddr(slot) + off + sizeof(RecordHeader), cache.data, rh.length)) break;
                cache.len   = rh.length;
                cache.seq   = rh.sequence;
                cache.valid = true;
            }
        }

        off = info.endOffset;
    }

    info.appendable = tailIsErased(slot, info.endOffset);
    return info.headerValid;
}

// ---------------------------------------------------------------------------
//  Запись заголовка слота
// ---------------------------------------------------------------------------
bool Storage::writeSlotHeader(uint32_t slot, uint32_t baseSeq) {
    SlotHeader sh;
    sh.magic    = SLOT_MAGIC;
    sh.baseSeq  = baseSeq;
    sh.reserved = 0;

    uint32_t c = crcBegin();
    c = crcFeed(c, &sh.magic,    4);
    c = crcFeed(c, &sh.baseSeq,  4);
    c = crcFeed(c, &sh.reserved, 4);
    sh.crc = crcEnd(c);

    return flashWrite(slotAddr(slot), &sh, sizeof(sh));
}

// ---------------------------------------------------------------------------
//  Добавление одной записи в активный слот
//  Порядок: сначала payload, потом header. См. storage.h.
// ---------------------------------------------------------------------------
bool Storage::appendRecord(uint16_t type, const void* data, size_t len) {
    if (active_ < 0) return false;

    const uint32_t off    = slots_[active_].endOffset;
    const uint32_t padded = align4((uint32_t)len);
    const uint32_t recLen = sizeof(RecordHeader) + padded;

    if (off + recLen > TH_NVS_SECTOR_SIZE) return false;

    const uint32_t base = slotAddr(active_) + off;

    // 1) payload
    if (padded > 0) {
        bool ok;
        if (padded == len) {
            ok = flashWrite(base + sizeof(RecordHeader), data, padded);
        } else {
            alignas(4) static uint8_t tmp[STORAGE_MAX_PAYLOAD + 4];
            memset(tmp, 0, padded);
            memcpy(tmp, data, len);
            ok = flashWrite(base + sizeof(RecordHeader), tmp, padded);
        }
        if (!ok) {
            slots_[active_].appendable = false;
            lastError_ = ERR_FLASH_WRITE;
            return false;
        }
    }

    // 2) header (содержит CRC и commit marker)
    RecordHeader rh;
    rh.magic    = REC_MAGIC;
    rh.sequence = nextSeq_;
    rh.type     = type;
    rh.length   = (uint16_t)len;

    uint32_t c = crcBegin();
    c = crcFeed(c, &rh.type,   2);
    c = crcFeed(c, &rh.length, 2);
    c = crcFeed(c, data, len);
    rh.crc    = crcEnd(c);
    rh.commit = COMMIT_MARK ^ rh.sequence;

    if (!flashWrite(base, &rh, sizeof(rh))) {
        slots_[active_].appendable = false;
        lastError_ = ERR_FLASH_WRITE;
        return false;
    }

    // 3) обновляем состояние только после успешной записи в Flash
    slots_[active_].endOffset = off + recLen;
    slots_[active_].recordCount++;
    if (nextSeq_ > slots_[active_].maxSeq) slots_[active_].maxSeq = nextSeq_;

    // В кэш попадают только базовые типы: страницы графика (REC_GRAPH_P0..)
    // не кэшируются, иначе на 8 типах ушло бы лишних ~1.6 КБ ОЗУ.
    if (type <= REC_TYPE_MAX && cacheable(type)) {
        Cache& cache = cache_[cacheIndex(type)];
        if (len <= STORAGE_MAX_PAYLOAD) {
            memcpy(cache.data, data, len);
            cache.len   = (uint16_t)len;
            cache.seq   = nextSeq_;
            cache.valid = true;
        }
    }

    nextSeq_++;
    statWrites_++;
    return true;
}

// ---------------------------------------------------------------------------
//  Переход на следующий слот
// ---------------------------------------------------------------------------
bool Storage::rotate(uint16_t skipType) {
    const uint32_t rotateStartMs = millis();

    // --- 1) выбор жертвы -------------------------------------------------
    // Приоритет: невалидный (пустой) слот, иначе слот с минимальной sequence.
    // Активный слот никогда не трогаем: он единственный гарантированно целый.
    int16_t  victim   = -1;
    uint32_t bestSeq  = 0xFFFFFFFFUL;
    for (uint32_t i = 0; i < TH_NVS_SLOT_COUNT; i++) {
        if (static_cast<int16_t>(i) == active_) continue;
        if (!slots_[i].headerValid) { victim = (int16_t)i; bestSeq = 0; break; }
        if (slots_[i].maxSeq < bestSeq) { bestSeq = slots_[i].maxSeq; victim = (int16_t)i; }
    }
    if (victim < 0) { lastError_ = ERR_NO_SLOT; return false; }

    const int16_t  prevActive  = active_;
    const uint32_t prevNextSeq = nextSeq_;

    // --- 2) стирание (единственный эрэйз за ~десятки записей) ------------
    if (!flashEraseSlot((uint32_t)victim)) { lastError_ = ERR_FLASH_ERASE; return false; }
    statErases_++;
    statRotations_++;

    slots_[victim].headerValid = false;
    slots_[victim].appendable  = true;
    slots_[victim].baseSeq     = nextSeq_;
    slots_[victim].maxSeq      = 0;
    slots_[victim].endOffset   = STORAGE_SLOT_HDR_SIZE;
    slots_[victim].recordCount = 0;
    active_ = victim;

    // --- 3) перенос последних значений всех типов ------------------------
    // Новый слот становится самодостаточным, поэтому в будущем его
    // можно стереть в любой момент.
    //
    // Базовые типы берём из кэша, страницы графика — читаем из старого
    // слота напрямую: в кэше их нет ради экономии ОЗУ (см. cacheable()).
    for (uint16_t t = REC_SETTINGS; t <= REC_TYPE_MAX; t++) {
        if (t == skipType) continue;

        if (cacheable(t)) {
            const uint8_t ci = cacheIndex(t);
            if (ci == 0xFF || !cache_[ci].valid) continue;
            if (!appendRecord(t, cache_[ci].data, cache_[ci].len)) {
                active_   = prevActive;
                nextSeq_  = prevNextSeq;
                lastError_ = ERR_NO_SPACE;
                return false;
            }
            continue;
        }

        // Страница графика: вычитываем из слота-источника (того, из которого
        // ротируем) — active_ к этому моменту уже переключён на стёртый слот.
        //
        // [AUD-005] Раньше здесь стоял readUncached(t, pg, wantLen) без указания
        // слота: поиск шёл с активного (пустого) слота, а затем по всем
        // остальным В ПОРЯДКЕ ИНДЕКСОВ — то есть бралась самая старая копия
        // страницы. Копия получала новый sequence, выигрывала при чтении и
        // затирала свежую страницу, записанную незадолго до ротации.
        //
        // [BUG-013] Буфер раньше объявлялся здесь, то есть на СТЕКЕ:
        // 192 байта при документированном бюджете ~1.5 КБ на весь стек.
        // Проект уже переживал WDT (rst:2) именно из-за нехватки стека.
        //
        // Буфер вынесен в файловую статическую память: rotate() не
        // реентерабелен и не вызывается из обработчика прерывания, поэтому
        // это безопасный scratch-буфер, которому не нужно переживать вызов.
        static uint8_t pg[STORAGE_MAX_PAYLOAD];
        const uint16_t wantLen = (uint16_t)sizeof(GraphPage);
        if (!readUncached(t, pg, wantLen, prevActive)) continue;  // страницы может не быть
        if (!appendRecord(t, pg, wantLen)) {
            active_   = prevActive;
            nextSeq_  = prevNextSeq;
            lastError_ = ERR_NO_SPACE;
            return false;
        }
    }

    // --- 4) SlotHeader пишется ПОСЛЕДНИМ ---------------------------------
    // Пока он не записан, слот невалиден и при загрузке будет проигнорирован.
    // Это и есть защита от потери данных при обрыве питания в момент переноса.
    if (!writeSlotHeader((uint32_t)victim, slots_[victim].baseSeq)) {
        active_    = prevActive;
        nextSeq_   = prevNextSeq;
        lastError_ = ERR_SLOT_HEADER;
        return false;
    }
    slots_[victim].headerValid = true;

    // [AUD-11] Кэш после ротации остаётся валидным, и вот почему.
    //
    // Кэш хранит ДАННЫЕ последней записи каждого типа, а не адрес, по
    // которому они были прочитаны (поле Cache — это data/len/seq/valid, см.
    // storage.h). Поэтому смена активного слота его не обесценивает: за
    // минуту до ротации данные перенесены в новый слот из этого же кэша,
    // то есть они и есть самые свежие.
    //
    // Если бы кэш хранил адрес (а именно это подразумевал исходный
    // AUD-11), сбрасывать его после ротации было бы обязательно: адрес
    // указывал бы на слот, который вот-вот станет жертвой следующей
    // ротации. Сброс здесь означал бы лишь лишнее чтение из Flash на
    // каждом чтении после каждой ротации — то есть ухудшение без пользы.
    LOG_I("NVS", "rotation done victim=%d eraseMs=%u totalMs=%u",
          (int)victim, (unsigned)statEraseMsLast_,
          (unsigned)(uint32_t)(millis() - rotateStartMs));
    return true;
}

// ---------------------------------------------------------------------------
//  Публичный API
// ---------------------------------------------------------------------------
bool Storage::begin() {
    ready_ = false;
    nextSeq_ = 1;
    active_ = -1;
    statWrites_ = statErases_ = statRotations_ = 0;
    lastError_  = ERR_NONE;

    memset(cache_, 0, sizeof(cache_));

    // Найти область флеша и проверить её размер. Здесь же выясняется,
    // достаточно ли места: capacityBytes() сопоставляется с числом слотов
    // в validateRange() ниже.
if (!port::flashJournal().begin()) {
        LOG_E("NVS",
              "journal area unavailable (see earlier message). "
              "slots=%u sector=%u",
              (unsigned)TH_NVS_SLOT_COUNT,
              (unsigned)TH_FLASH_ERASE_BLOCK);
        return false;
    }

    base_ = port::flashJournal().regionBase();

if (!validateRange()) {
        port::FlashJournal& fj = port::flashJournal();
        LOG_E("NVS",
              "invalid range base=0x%08X slots=%u sector=%u capacity=%u "
              "need=%u",
              (unsigned)base_,
              (unsigned)TH_NVS_SLOT_COUNT,
              (unsigned)TH_FLASH_ERASE_BLOCK,
              (unsigned)fj.capacityBytes(),
              (unsigned)((uint32_t)TH_NVS_SLOT_COUNT * TH_FLASH_ERASE_BLOCK));
        return false;
    }

    uint32_t globalMax = 0;
    for (uint32_t i = 0; i < TH_NVS_SLOT_COUNT; i++) {
        scanSlot(i, slots_[i]);
        if (slots_[i].headerValid && slots_[i].maxSeq > globalMax) {
            globalMax = slots_[i].maxSeq;
            active_   = (int16_t)i;
        }
    }
    // Кэш уже заполнен внутри scanSlot: значения сравниваются по глобальной
    // sequence, поэтому порядок обхода слотов не влияет на результат —
    // побеждает всегда запись с максимальной sequence.

    nextSeq_ = globalMax + 1;

    ready_ = true;
    // Смещение первого слота внутри области и сама область — разные вещи,
    // поэтому в журнал выводятся обе величины.
    //
    // [AUD-016] Номер раскладки тоже выводится: config.h требует, чтобы
    // несовместимая раскладка была ВИДНА в журнале. Раньше константа
    // TH_FLASH_LAYOUT_ID вообще нигде не использовалась, и плата с другой
    // таблицей разделов молча разбирала журнал как чужой.
    LOG_I("NVS",
         "base=0x%08X slot0@+0x%06X slots=%u sector=%u capacity=%u "
         "active=%d nextSeq=%u erases=%u layout=%u",
         (unsigned)base_, (unsigned)slotAddr(0),
             (unsigned)TH_NVS_SLOT_COUNT,
             (unsigned)TH_NVS_SECTOR_SIZE,
             (unsigned)port::flashJournal().capacityBytes(),
             (int)active_, (unsigned)nextSeq_, (unsigned)statErases_,
             (unsigned)TH_FLASH_LAYOUT_ID);
    return true;
}

bool Storage::exists(uint16_t type) const {
    if (type == REC_INVALID || type > REC_TYPE_MAX) return false;
    if (cacheable(type)) return cache_[cacheIndex(type)].valid;
    // Страница графика: проверяем наличие в Flash полным чтением.
    // read() неконстантный (он работает с состоянием), поэтому страница
    // читается напрямую, без изменения семантики exists().
    GraphPage pg;
    memset(&pg, 0, sizeof(pg));
    if (!const_cast<Storage*>(this)->read(type, &pg, sizeof(pg))) return false;
    return pg.structureVersion == 1 && pg.count > 0;
}

// Страница графика не кэшируется, поэтому её приходится искать в Flash
// каждый раз. Ищем с активного слота (там запись лежит последней) и,
// если не нашли, по всем остальным подряд.
//
// [AUD-005] preferSlot задаёт слот, который проверяется первым. При ротации
// это слот-источник: active_ к этому моменту уже переключён на стёртый
// слот, и без preferSlot поиск ушёл бы в первый слот по индексу — то есть
// в самую старую копию страницы. Копия ставилась с НОВЫМ sequence, поэтому
// выигрывала при чтении и затирала свежую страницу.
bool Storage::readUncached(uint16_t type, void* out, size_t len, int16_t preferSlot) {
    const RecordType firstPage = REC_GRAPH_P0;
    const RecordType lastPage  = (RecordType)(REC_GRAPH_P0 + TH_GRAPH_PAGE_COUNT - 1);
    if (type < firstPage || type > lastPage) return false;

    // [M-02] Отдаём ПОСЛЕДНЮЮ запись типа, а не первую.
    //
    // В слоте записи идут подряд, и у каждой свой sequence; при ротации новый
    // слот засевается ровно одним экземпляром каждого типа (текущим
    // значением), а последующие записи добавляются в конец. Поэтому первый
    // найденный экземпляр типа — самый старый, то есть значение на момент
    // последней ротации, а не текущее.
    //
    // Насколько это было заметно: активный слот живёт до заполнения (768 байт
    // на слот, страница графика занимает большую часть), то есть ротация
    // случается каждые несколько записей. /api/graph при этом отдавал страницу,
    // отставшую на цикл-другой записи, и график отставал, пока ротация не
    // случалась. Настройки и историю циклов это не задевало: они кэшируются,
    // и cache_[t] заполняется в appendRecord() при каждой записи. Именно
    // поэтому дефект дожил незамеченным — заражён был только некешируемый путь.
    //
    // Активный слот содержит самое свежее значение каждого типа по построению
    // (rotate() переносит последнее значение каждого типа), поэтому проход по
    // нему первому даёт правильный ответ; остальные слоты — запасной путь на
    // случай, если в активном нужного типа нет.
    for (uint32_t pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < TH_NVS_SLOT_COUNT; i++) {
            uint32_t slot;
            if (pass == 0) {
                // Первый проход: preferSlot (или активный слот, если он не
                // задан). Там запись типа лежит последней.
                const int16_t first = (preferSlot >= 0) ? preferSlot : active_;
                if (first < 0) return false;
                slot = (uint32_t)first;
            } else {
                slot = i;
                const int16_t first = (preferSlot >= 0) ? preferSlot : active_;
                if (first >= 0 && slot == (uint32_t)first) continue;
            }
            if (!slots_[slot].headerValid) continue;

            // [M-02] Ищем ПОСЛЕДНЮЮ запись нужного типа, то есть с максимальным
            // sequence. Обход остаётся прежним (проверки magic/commit/границ не
            // трогаем), меняется только решение «какая найденная запись свежая» —
            // и оно вынесено в чистый заголовок record_pick.h, чтобы правило
            // проверялось нативным тестом: на стенде проверить нечем, графика на
            // устройстве ещё нет.
            stg::Freshest freshest;

            uint32_t off = STORAGE_SLOT_HDR_SIZE;
            while (off + sizeof(RecordHeader) <= TH_NVS_SECTOR_SIZE) {
                RecordHeader rh;
                if (!flashRead(slotAddr(slot) + off, &rh, sizeof(rh))) break;
                if (rh.magic != REC_MAGIC) break;
                if (rh.type == REC_INVALID || rh.type > REC_TYPE_MAX) break;
                if (rh.commit != (COMMIT_MARK ^ rh.sequence)) break;
                if (rh.length > STORAGE_MAX_PAYLOAD) break;

                const uint32_t recSize = sizeof(RecordHeader) + align4(rh.length);
                if (off + recSize > TH_NVS_SECTOR_SIZE) break;

                if (rh.type == type && rh.length == len) {
                    freshest.offer(off, rh.sequence);
                }
                off += recSize;
            }

            if (!freshest.found) continue;

            // Читаем найденное и проверяем CRC, чтобы не отдать повреждённые
            // данные. Повторное чтение заголовка здесь же, поэтому смещение
            // округления не полагаемся ни на что, кроме того, что оно записано
            // самим обходом.
            RecordHeader rh;
            if (!flashRead(slotAddr(slot) + freshest.offset, &rh, sizeof(rh))) continue;

            uint32_t cc = crcBegin();
            cc = crcFeed(cc, &rh.type, 2);
            cc = crcFeed(cc, &rh.length, 2);
            if (!flashRead(slotAddr(slot) + freshest.offset + sizeof(RecordHeader),
                           out, len)) continue;
            cc = crcFeed(cc, out, len);
            if (crcEnd(cc) == rh.crc) return true;
        }
    }
    return false;
}

bool Storage::read(uint16_t type, void* out, size_t len) {
    if (!ready_ || !out) return false;
    if (type == REC_INVALID || type > REC_TYPE_MAX) return false;

    if (!cacheable(type)) return readUncached(type, out, len);

    const Cache& c = cache_[cacheIndex(type)];
    if (!c.valid) return false;
    if (c.len != len) return false;   // структура изменилась — данные непригодны
    memcpy(out, c.data, len);
    return true;
}

bool Storage::write(uint16_t type, const void* data, size_t len) {
    if (!ready_ || !data) { lastError_ = ERR_BAD_ARGUMENT; return false; }
    if (type == REC_INVALID || type > REC_TYPE_MAX) { lastError_ = ERR_BAD_ARGUMENT; return false; }
    if (len == 0 || len > STORAGE_MAX_PAYLOAD) { lastError_ = ERR_BAD_ARGUMENT; return false; }

    const uint32_t recSize = sizeof(RecordHeader) + align4((uint32_t)len);

    bool needRotate = false;
    if (active_ < 0 || !slots_[active_].headerValid) {
        needRotate = true;                                   // нет валидного слота
    } else if (!slots_[active_].appendable) {
        needRotate = true;                                   // хвост занят мусором
    } else if (slots_[active_].endOffset + recSize > TH_NVS_SECTOR_SIZE) {
        needRotate = true;                                   // слот заполнен
    }

    if (needRotate) {
        if (!rotate(type)) return false;
    }

    return appendRecord(type, data, len);
}

bool Storage::eraseAll() {
    if (!ready_) return false;

    const uint32_t t0 = millis();

    // [AUD-013] Стираем слоты В ПОРЯДКЕ «от свежего к старому»: активный слот
    // (в нём самые новые записи) стирается ПЕРВЫМ. Если питание пропадёт
    // посреди стирания, останутся только более старые копии — то есть
    // СОГЛАСОВАННАЯ старая конфигурация. Раньше слоты стирались по индексу, и
    // обрыв оставлял смесь: часть слотов пустая, часть со старыми записями, а
    // factory-значения (Wi-Fi, уставка) уже записаны поверх — пользователь
    // видел «сброс выполнен» при частично старых настройках.
    //
    // Порядок не влияет на результат штатной работы: после стирания всех
    // слотов создаётся чистый слот 0 (rotate ниже), а загрузчик при старте
    // всегда выбирает запись с максимальной sequence.
    // Порядок стирания: активный слот (в нём самые новые записи) — первым,
    // остальные — по индексу.
    uint32_t order[TH_NVS_SLOT_COUNT];
    uint32_t n = 0;
    if (active_ >= 0 && (uint32_t)active_ < TH_NVS_SLOT_COUNT) {
        order[n++] = (uint32_t)active_;
    }
    for (uint32_t i = 0; i < TH_NVS_SLOT_COUNT; i++) {
        if (active_ >= 0 && i == (uint32_t)active_) continue;
        order[n++] = i;
    }
    for (uint32_t k = 0; k < n; k++) {
        if (!flashEraseSlot(order[k])) { lastError_ = ERR_FLASH_ERASE; return false; }
        statErases_++;
    }

    memset(cache_, 0, sizeof(cache_));
    memset(slots_, 0, sizeof(slots_));
    active_   = -1;
    nextSeq_  = 1;
    lastError_ = ERR_NONE;

    // Создаём чистый слот 0, чтобы устройство стартовало из известного состояния.
    if (!rotate(REC_INVALID)) return false;
    LOG_I("NVS", "eraseAll done slots=%u ms=%u",
          (unsigned)TH_NVS_SLOT_COUNT, (unsigned)(uint32_t)(millis() - t0));
    return true;
}

Storage& storage() {
    static Storage instance;
    return instance;
}

} // namespace th
