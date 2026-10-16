/**
 * web/json_scan.h — минимальный разбор JSON без внешних библиотек.
 *
 * ЧИСТЫЙ заголовок: не тянет Arduino, поэтому правила разбора проверяются
 * нативным тестом вместе с остальными чистыми правилами проекта. Раньше эти
 * три функции жили в анонимном namespace api.cpp и были недоступны тесту, а
 * MQTT-разбору пришлось бы заводить ВТОРУЮ копию — то есть два места, где
 * живёт правило «где заканчивается ключ».
 *
 * Модель разбора намеренно плоская: ключи ищутся только на ГЛУБИНЕ 1 (в
 * корневом объекте), значения — число или строка. Всё тело проекта (настройки,
 * расписание, MQTT) — плоские объекты, поэтому полноценный рекурсивный парсер
 * здесь не нужен и был бы неоправданным риском.
 */
#ifndef TH_WEB_JSON_SCAN_H
#define TH_WEB_JSON_SCAN_H

#include <stdint.h>
#include <string.h>

namespace th {
namespace web {
namespace jscan {

// Ищет "key" : на верхнем уровне корневого объекта и возвращает указатель на
// значение после двоеточия.
//
// [L-04] Раньше это был поиск подстроки по всему телу, без учёта вложенности
// и кавычек, и первым совпадением мог оказаться ключ ВНУТРИ вложенного
// объекта:
//
//     {"profile":{"setpoint":99},"setpoint":25.5}   ->  возвращало 99
//
// Для разбора настроек это не теория: разбор принимает частичное тело и берёт
// первое найденное поле, то есть такой запрос не отвергался, а МЕНЯЛ уставку на
// значение из вложенного объекта. Поэтому здесь полный проход с учётом глубины
// и состояния строки.
inline const char* findKey(const char* body, size_t len, const char* key) {
    const size_t klen = strlen(key);

    int  depth    = 0;
    bool inString = false;
    bool escaped  = false;

    for (size_t i = 0; i < len; i++) {
        const char c = body[i];

        if (inString) {
            if (escaped)    { escaped = false; continue; }
            if (c == '\\')  { escaped = true;  continue; }
            if (c == '"')   { inString = false; continue; }
            continue;
        }

        if (c == '"') {
            inString = true;      // по умолчанию это значение, а не ключ
            if (depth != 1) continue;
            if (i + klen + 1 >= len) break;
            if (body[i + 1] != key[0]) continue;
            if (memcmp(body + i + 1, key, klen) != 0) continue;
            if (body[i + 1 + klen] != '"') continue;

            size_t j = i + 2 + klen;
            while (j < len && (body[j] == ' ' || body[j] == '\t')) j++;
            if (j < len && body[j] == ':') {
                j++;
                while (j < len && (body[j] == ' ' || body[j] == '\t')) j++;
                return (j < len) ? body + j : nullptr;
            }
            continue;   // совпадение оказалось значением строки, не ключом
        }

        if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            if (depth > 0) depth--;
        }
    }
    return nullptr;
}

// Разбирает строковый литерал (начинается с '"') в out, обрезая по outLen.
inline bool parseString(const char* v, size_t len, char* out, size_t outLen) {
    if (!v || outLen == 0) return false;
    if (*v != '"') return false;
    v++; len--;
    size_t n = 0;
    while (n < len && v[n] != '"') {
        if (v[n] == '\\' && n + 1 < len) n++;   // простой учёт escape
        if (n + 1 < outLen) out[n] = v[n];
        n++;
    }
    out[(n < outLen) ? n : (outLen - 1)] = '\0';
    return true;
}

// Длина строкового литерала в кавычках, СЧИТАЯ escape как два символа, либо
// (size_t)-1, если это не строка. Нужна для полей, где строка, не помещающаяся
// в приёмник, должна ОТВЕРГАТЬСЯ, а не обрезаться молча (обрезанный host
// выглядел бы принятым). Считать по литералу, а не по разобранному значению, —
// намеренно консервативно: escape редки, а ложное «слишком длинно» безопаснее
// тихой потери символа.
inline size_t stringLiteralLen(const char* v, size_t len) {
    if (len == 0 || v[0] != '"') return (size_t)-1;
    for (size_t i = 1; i < len; i++) {
        if (v[i] == '\\') { i++; continue; }
        if (v[i] == '"') return i - 1;
    }
    return (size_t)-1;
}

} // namespace jscan
} // namespace web
} // namespace th

#endif // TH_WEB_JSON_SCAN_H
