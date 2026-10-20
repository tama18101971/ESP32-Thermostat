/**
 * flash.cpp — реализация port/flash.h для ESP8266 и ESP32.
 *
 * Здесь различие платформ принципиальное, поэтому оно и живёт в этом файле:
 *
 *   ESP8266  область по ФИКСИРОВАННОМУ адресу (задан ld-скриптом), API
 *            принимает смещения относительно окна Flash 0x40200000, эрэйз —
 *            по номеру сектора (uint16_t).
 *
 *   ESP32    область по ИМЕНИ раздела из partitions.csv, API принимает
 *            смещения внутри раздела, эрэйз — по диапазону байт.
 *
 * Всё остальное в проекте об этом не знает.
 */
#include "flash.h"
#include "target.h"
#include "log.h"
#include "config.h"

#if defined(TH_PLATFORM_ESP8266)
// Даёт макросы FS_start/FS_end/EEPROM_start — значения из ld-скрипта.
// Используем FS_end, чтобы проверка диапазона NVS автоматически
// соответствовала реальной разметке Flash.
#  include <flash_hal.h>
#  include <ESP8266WiFi.h>
#else
#  include <esp_partition.h>
#endif

namespace port {

// ===========================================================================
//  ESP8266
// ===========================================================================
#if defined(TH_PLATFORM_ESP8266)

bool FlashJournal::begin() {
    ready_ = false;

    const uint32_t mapBase = TH_FLASH_MAP_BASE;
    const uint32_t chipSize = ESP.getFlashChipSize();

    // Размер блока эрэйза задаётся ДО любой арифметики по нему: дальше он
    // используется и в need, и в проверке номера сектора, а blockSize_ —
    // член класса, и до присваивания он равен нулю (см. начальный
    // инициализатор в flash.h). Деление на blockSize() при ещё не
    // установленном blockSize_ — это деление на ноль, то есть
    // аппаратная ловушка на Xtensa и перезагрузка до первого лога.
    blockSize_ = TH_FLASH_ERASE_BLOCK;
    const uint32_t blockSz = blockSize_;

    // Смещение области относительно окна Flash: ESP.flash* работает именно
    // в этих координатах, и передавать memory-mapped адрес нельзя — получится
    // выход за пределы микросхемы.
    const uint32_t relBase = TH_NVS_BASE_ADDR - mapBase;
    const uint32_t need    = TH_NVS_SLOT_COUNT * blockSz;

    // 1) NVS не должен начинаться раньше конца файловой системы.
    //    FS_end берётся из ld-скрипта, поэтому при смене разметки
    //    Flash проверка остаётся верной автоматически.
    if (TH_NVS_BASE_ADDR < mapBase || relBase < (FS_end - mapBase)) return false;
    // 2) NVS не должен перекрывать служебные секторы rfcal/wifi И сектор
    //    EEPROM. Раньше запрещённая граница была TH_NVS_FORBIDDEN_FROM
    //    (0x405FC000), а EEPROM_start из ld-скрипта — 0x405FB000, то есть на
    //    один сектор НИЖЕ: область NVS, попавшая в 0x405F8000..0x405FC000,
    //    перекрыла бы штатный EEPROM. Теперь берётся более ранняя граница.
    const uint32_t forbiddenFrom = (EEPROM_start > TH_NVS_FORBIDDEN_FROM)
                                     ? (uint32_t)EEPROM_start
                                     : TH_NVS_FORBIDDEN_FROM;
    if (relBase + need > (forbiddenFrom - mapBase)) return false;
    // 3) NVS должен помещаться в физическую микросхему.
    if (relBase + need > chipSize) return false;
    // 4) Номер сектора должен помещаться в uint16_t, который принимает
    //    spi_flash_erase_sector(): (relBase + need)/blockSz <= 0xFFFF.
    if (blockSz == 0) return false;
    if (((relBase + need) / blockSz) > 0xFFFFu) return false;

    base_      = TH_NVS_BASE_ADDR;
    offset_    = relBase;
    capacity_  = TH_NVS_SLOT_COUNT * blockSz;
    ready_     = true;
    return true;
}

bool FlashJournal::read(uint32_t offset, void* dst, size_t len) const {
    if (!ready_ || !inRange(offset, len)) return false;
    return ESP.flashRead(offset_ + offset, static_cast<uint8_t*>(dst), len);
}

bool FlashJournal::write(uint32_t offset, const void* src, size_t len) {
    if (!ready_) return false;
    if (len == 0) return true;
    if (!inRange(offset, len)) return false;
    // Стирания здесь нет намеренно: так же, как на ESP32. Запись поверх
    // нестертых байтов даёт побитовое И, и журнал от этого защищён проверкой
    // хвоста (Storage::tailIsErased), которая требует 0xFF.
    return ESP.flashWrite(offset_ + offset,
                          static_cast<const uint8_t*>(src), len);
}

bool FlashJournal::eraseBlock(uint32_t blockIndex) {
    if (!ready_) return false;
    const uint32_t off = blockIndex * blockSize();
    if (!inRange(off, blockSize())) return false;
    // ESP.flashEraseSector() принимает НОМЕР сектора, а не адрес.
    return ESP.flashEraseSector((offset_ + off) / blockSize());
}

FlashJournal& flashJournal() {
    static FlashJournal inst;
    return inst;
}

// ===========================================================================
//  ESP32 / ESP32-C3
// ===========================================================================
#else  // TH_PLATFORM_ESP32

// Указатель на раздел хранится на весь срок работы: esp_partition_* принимают
// его на каждый вызов, а искать раздел заново нельзя (это поиск по таблице).
static const esp_partition_t* s_part = nullptr;

bool FlashJournal::begin() {
    ready_ = false;

    // Ищем раздел по имени из partitions.csv. Подтип ANY, потому что в таблице
    // он объявлен как nvs, но это деталь соглашения, а не смысл: важно имя,
    // заданное TH_NVS_PARTITION.
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                      ESP_PARTITION_SUBTYPE_ANY,
                                      TH_NVS_PARTITION);
    if (s_part == nullptr) {
        LOG_E("NVS",
              "partition '%s' not found. Check board_build.partitions "
              "in platformio.ini and the name in partitions.csv.",
              TH_NVS_PARTITION);
        return false;
    }

    blockSize_ = TH_FLASH_ERASE_BLOCK;
    capacity_  = (uint32_t)s_part->size;
    base_      = (uint32_t)s_part->address;
    offset_    = 0;                 // смещения внутри раздела начинаются с нуля

    // Журнал обязан уместиться целиком. Проверка именно на размер раздела,
    // а не «не перекрыть соседние разделы»: писать за пределы своего раздела
    // невозможно, поэтому эта проверка исчерпывающая.
    const uint32_t need = TH_NVS_SLOT_COUNT * blockSize_;
    if (capacity_ < need) {
        LOG_E("NVS",
              "partition '%s' is %u bytes, need at least %u "
              "(%u slots x %u). Fix partitions.csv.",
              TH_NVS_PARTITION, (unsigned)capacity_, (unsigned)need,
              (unsigned)TH_NVS_SLOT_COUNT, (unsigned)blockSize());
        s_part = nullptr;
        return false;
    }

    // [AUD-024] Стирание в IDF идёт ЦЕЛЫМИ секторами флеша: при секторе
    // 8/16 КБ стирание «4 КБ» задело бы СОСЕДНИЙ слот журнала, то есть
    // уничтожило бы живые записи. Публичного API «размер сектора» в IDF 4.4
    // нет, поэтому гранулярность проверяется ПРОБОЙ в свободном хвосте
    // раздела: журнал занимает 32 КБ из 64 КБ, и хвост никогда не пишется.
    // Метка кладётся за 8 КБ до конца, стирается последние 4 КБ — если метка
    // исчезла, значит сектор крупнее 4 КБ, а такая раскладка не
    // поддерживается. Молча портить данные нельзя.
    if (capacity_ >= (2 * blockSize_)) {
        const uint32_t markerOff = capacity_ - (2 * blockSize_);
        const uint32_t eraseOff  = capacity_ - blockSize_;
        uint8_t marker[8];
        memset(marker, 0xA5, sizeof(marker));
        bool ok = esp_partition_write(s_part, markerOff, marker, sizeof(marker)) == ESP_OK;
        if (ok) {
            ok = esp_partition_erase_range(s_part, eraseOff, blockSize()) == ESP_OK;
        }
        uint8_t back[8];
        memset(back, 0, sizeof(back));
        if (ok) {
            ok = esp_partition_read(s_part, markerOff, back, sizeof(back)) == ESP_OK;
        }
        if (ok && memcmp(marker, back, sizeof(marker)) != 0) {
            LOG_E("NVS",
                  "flash erase granularity is larger than %u B - journal is not "
                  "supported on this flash layout",
                  (unsigned)blockSize());
            s_part = nullptr;
            return false;
        }
    }

    ready_ = true;
    return true;
}

bool FlashJournal::read(uint32_t offset, void* dst, size_t len) const {
    if (!ready_ || s_part == nullptr) return false;
    if (!inRange(offset, len)) return false;
    return esp_partition_read(s_part, offset, dst, len) == ESP_OK;
}

bool FlashJournal::write(uint32_t offset, const void* src, size_t len) {
    if (!ready_ || s_part == nullptr) return false;
    if (len == 0) return true;
    if (!inRange(offset, len)) return false;
    // Стирания здесь нет намеренно — так же, как на ESP8266. Запись поверх
    // нестертых байтов даёт побитовое И, и журнал от этого защищён проверкой
    // хвоста (Storage::tailIsErased), которая требует 0xFF.
    return esp_partition_write(s_part, offset, src, len) == ESP_OK;
}

bool FlashJournal::eraseBlock(uint32_t blockIndex) {
    if (!ready_ || s_part == nullptr) return false;
    const uint32_t off = blockIndex * blockSize();
    if (!inRange(off, blockSize())) return false;
    return esp_partition_erase_range(s_part, off, blockSize()) == ESP_OK;
}

FlashJournal& flashJournal() {
    static FlashJournal inst;
    return inst;
}

#endif // TH_PLATFORM_*

} // namespace port
