/**
 * ble/ble_names.h — MAC, имена BLE-датчиков и их таблица.
 *
 * ЧИСТЫЙ заголовок: проверяется нативным тестом (test/test_ble_names), а те же
 * функции зовут HTTP-обработчик и второй рубеж в serviceCommands(). Поэтому
 * правила формата MAC и имени не могут разойтись между проверкой и применением.
 *
 * Таблица имён — не SettingsPayload: тот фиксирован по размеру, и смена размера
 * заставила бы read() отвергнуть запись (settings.cpp). Имена живут отдельной
 * append-only записью REC_BLE_NAMES (storage.h).
 */
#ifndef TH_BLE_NAMES_H
#define TH_BLE_NAMES_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "config.h"
#include "ble/ble_atc.h"

namespace th {
namespace ble {

struct NameEntry {
    uint8_t mac[6] = {0};
    uint8_t len = 0;
    char    name[TH_BLE_MAX_NAME_BYTES] = {0};
};

class NameTable {
public:
    void reset() {
        for (uint8_t i = 0; i < TH_BLE_MAX_NAMES; i++) entries_[i] = NameEntry();
        count_ = 0;
    }

    uint8_t count() const { return count_; }
    const NameEntry* at(uint8_t i) const {
        return (i < TH_BLE_MAX_NAMES && entries_[i].len > 0) ? &entries_[i] : nullptr;
    }
    NameEntry* mutableAt(uint8_t i) {
        return (i < TH_BLE_MAX_NAMES && entries_[i].len > 0) ? &entries_[i] : nullptr;
    }

    const NameEntry* find(const uint8_t mac[6]) const {
        for (uint8_t i = 0; i < TH_BLE_MAX_NAMES; i++) {
            if (entries_[i].len > 0 && macEqual(entries_[i].mac, mac)) return &entries_[i];
        }
        return nullptr;
    }

    /** Есть ли MAC в таблице имён (даже если имя пустое — так не бывает). */
    bool contains(const uint8_t mac[6]) const { return find(mac) != nullptr; }

    /** Индекс записи в плотной таблице либо -1. */
    int8_t indexOf(const uint8_t mac[6]) const {
        for (uint8_t i = 0; i < TH_BLE_MAX_NAMES; i++) {
            if (entries_[i].len > 0 && macEqual(entries_[i].mac, mac)) {
                return (int8_t)i;
            }
        }
        return -1;
    }

    /**
     * Записать имя. Пустое имя запрещено (проверяется validateName).
     * @return false, если таблица полна и MAC в ней отсутствует.
     */
    bool set(const uint8_t mac[6], const char* name, uint8_t len) {
        NameEntry* e = findMutable(mac);
        if (!e) {
            if (count_ >= TH_BLE_MAX_NAMES) return false;
            e = &entries_[count_++];
            memset(e, 0, sizeof(*e));
            macCopy(e->mac, mac);
        }
        if (len > TH_BLE_MAX_NAME_BYTES) len = TH_BLE_MAX_NAME_BYTES;
        memset(e->name, 0, sizeof(e->name));
        memcpy(e->name, name, len);
        e->len = len;
        return true;
    }

    /** Убрать имя (не используется HTTP, но нужно загрузке повреждённой записи). */
    void remove(const uint8_t mac[6]) {
        for (uint8_t i = 0; i < TH_BLE_MAX_NAMES; i++) {
            if (entries_[i].len > 0 && macEqual(entries_[i].mac, mac)) {
                entries_[i] = NameEntry();
                // Сдвиг сохраняет плотность таблицы: count_ = число валидных.
                for (uint8_t j = i; j + 1 < TH_BLE_MAX_NAMES; j++) entries_[j] = entries_[j + 1];
                entries_[TH_BLE_MAX_NAMES - 1] = NameEntry();
                if (count_) count_--;
                return;
            }
        }
    }

    /**
     * Прочитать имя по MAC либо имя по умолчанию.
     * R1: у всех LYWSD03MMC общий OUI A4:C1:38, поэтому в имя по умолчанию
     * входят три ПОСЛЕДНИХ октета, иначе все датчики назывались бы одинаково.
     */
    void nameOf(const uint8_t mac[6], char* out, size_t outLen, bool* custom = nullptr) const {
        if (!out || outLen == 0) return;
        const NameEntry* e = find(mac);
        if (e && e->len > 0) {
            const size_t n = (e->len < outLen - 1) ? e->len : outLen - 1;
            memcpy(out, e->name, n);
            out[n] = '\0';
            if (custom) *custom = true;
            return;
        }
        defaultName(mac, out, outLen);
        if (custom) *custom = false;
    }

    static void defaultName(const uint8_t mac[6], char* out, size_t outLen) {
        if (!out || outLen == 0) return;
        // "LYWSD03MMC XX:YY:ZZ" = 10 + 1 + 8 = 19 символов + '\0'.
        snprintf(out, outLen, "LYWSD03MMC %02X:%02X:%02X",
                 mac[3], mac[4], mac[5]);
    }

private:
    NameEntry* findMutable(const uint8_t mac[6]) {
        for (uint8_t i = 0; i < TH_BLE_MAX_NAMES; i++) {
            if (entries_[i].len > 0 && macEqual(entries_[i].mac, mac)) return &entries_[i];
        }
        return nullptr;
    }

    NameEntry entries_[TH_BLE_MAX_NAMES];
    uint8_t   count_ = 0;
};

// ---------------------------------------------------------------------------
//  Формат MAC
// ---------------------------------------------------------------------------

inline int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/**
 * Разобрать MAC строго в виде XX:XX:XX:XX:XX:XX (любой регистр) и вернуть
 * канон в верхнем регистре. Возвращает false на любой другой форме.
 */
inline bool parseMac(const char* s, uint8_t out[6]) {
    if (!s || !out) return false;
    for (uint8_t i = 0; i < 6; i++) {
        const char hi = s[i * 3 + 0];
        const char lo = s[i * 3 + 1];
        if (hi == '\0' || lo == '\0') return false;
        const int h = hexDigit(hi);
        const int l = hexDigit(lo);
        if (h < 0 || l < 0) return false;
        out[i] = (uint8_t)((h << 4) | l);
        if (i < 5 && s[i * 3 + 2] != ':') return false;
    }
    return s[17] == '\0';
}

/** Канон MAC в текст: "AA:BB:CC:DD:EE:FF". outLen >= 18. */
inline void formatMac(char* out, size_t outLen, const uint8_t mac[6]) {
    if (!out || outLen == 0) return;
    snprintf(out, outLen, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

// ---------------------------------------------------------------------------
//  Формат имени
// ---------------------------------------------------------------------------

/** Корректная UTF-8 последовательность (без переполнений). */
inline bool validUtf8(const char* s, size_t len) {
    size_t i = 0;
    while (i < len) {
        const uint8_t c = (uint8_t)s[i];
        size_t n = 0;
        uint32_t cp = 0;
        if (c < 0x80) { i++; continue; }
        if ((c & 0xE0) == 0xC0) { n = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { n = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { n = 3; cp = c & 0x07; }
        else return false;
        if (i + n >= len) return false;
        for (size_t k = 1; k <= n; k++) {
            const uint8_t cc = (uint8_t)s[i + k];
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) ||
            (n == 3 && cp < 0x10000)) return false;
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += n + 1;
    }
    return true;
}

/**
 * Проверить и нормализовать имя.
 *
 * Правила (план 9.1): 1..24 байта UTF-8 после trim, без управляющих
 * (<0x20, 0x7F), без '"' и '\\'. Возвращает длину нормализованного имени
 * (0 = недопустимо) и копирует его в out (outLen >= TH_BLE_MAX_NAME_BYTES).
 */
inline uint8_t normalizeName(const char* in, size_t len, char* out, size_t outLen) {
    if (!in || !out || outLen == 0) return 0;

    size_t b = 0, e = len;
    while (b < e && (in[b] == ' ' || in[b] == '\t')) b++;
    while (e > b && (in[e - 1] == ' ' || in[e - 1] == '\t')) e--;
    const size_t n = e - b;
    if (n == 0 || n > TH_BLE_MAX_NAME_BYTES || n >= outLen) return 0;
    if (!validUtf8(in + b, n)) return 0;
    for (size_t i = 0; i < n; i++) {
        const uint8_t c = (uint8_t)in[b + i];
        if (c < 0x20 || c == 0x7F || c == '"' || c == '\\') return 0;
    }
    memcpy(out, in + b, n);
    out[n] = '\0';
    return (uint8_t)n;
}

} // namespace ble
} // namespace th

#endif // TH_BLE_NAMES_H
