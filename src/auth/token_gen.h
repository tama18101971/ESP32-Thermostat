/**
 * token_gen.h — сборка секрета API из случайных байт.
 *
 * Чистый заголовок без Arduino: правило проверяется нативным тестом
 * (test/test_algorithm_equivalence), а в прошивке его зовёт auth.cpp.
 *
 * [AUD-001] Секрет раньше был производной от chip ID и MAC-адреса по
 * FNV-1a с солями, известными из исходного кода, а MAC отдаётся в
 * /api/status без токена. Значит, секрет вычислялся любым, кто видит
 * HTTP-порт: полный доступ к отопительному прибору, включая загрузку
 * произвольной прошивки. Теперь секрет — 8 случайных байт от ГСЧ микросхемы.
 *
 * Формат не изменился: 16 шестнадцатеричных символов (64 бита), два блока
 * по 8 при печати, сравнение в заголовке регистронезависимое.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace th {
namespace auth {

/**
 * Смешивание байтов: каждый байт зависит от предыдущего.
 *
 * ГСЧ нередко отдаёт нули в старших байтах (esp_random() на ESP8266 при
 * неинициализированном или «холодном» генераторе). Без смешивания в секрете
 * оставались бы длинные нулевые участки — по ним секрет угадывается легче.
 * Смешивание не даёт криптографической стойкости (вход — 64 бита ГСЧ), но
 * убирает предсказуемую структуру.
 */
inline void mixTokenBytes(uint8_t* rnd, size_t n) {
    if (!rnd) return;
    for (size_t i = 1; i < n; i++) {
        rnd[i] = (uint8_t)(rnd[i] ^ (uint8_t)(rnd[i - 1] * 31u) ^ (uint8_t)(i * 7u));
    }
}

/**
 * Сборка секрета из байтов: 16 hex-символов, младшие регистровые.
 * out должен вмещать 17 байт (16 символов + завершающий нуль).
 * Возвращает длину строки.
 */
inline size_t formatTokenFromBytes(const uint8_t* rnd, size_t rndLen,
                                   char* out, size_t outLen) {
    static const char kHex[] = "0123456789abcdef";
    if (!rnd || !out || outLen == 0) return 0;

    const size_t n = ((outLen - 1) / 2 < rndLen) ? (outLen - 1) / 2 : rndLen;
    for (size_t i = 0; i < n; i++) {
        out[i * 2]     = kHex[rnd[i] >> 4];
        out[i * 2 + 1] = kHex[rnd[i] & 0x0F];
    }
    out[n * 2] = '\0';
    return n * 2;
}

/**
 * Сколько РАЗНЫХ значений в наборе байт (не больше 8).
 *
 * Нужно, чтобы отличить настоящую случайность от вырожденной: если все
 * байты оказались одинаковыми (холодный или слишком часто опрашиваемый
 * генератор), такой набор не годится для секрета — перебор из нескольких
 * сотен вариантов.
 */
inline uint8_t tokenDistinctBytes(const uint8_t* rnd, size_t n) {
    if (!rnd) return 0;
    uint8_t seen[8];
    uint8_t distinct = 0;
    for (size_t i = 0; i < n && distinct < 8; i++) {
        bool found = false;
        for (uint8_t k = 0; k < distinct; k++) {
            if (seen[k] == rnd[i]) { found = true; break; }
        }
        if (!found) seen[distinct++] = rnd[i];
    }
    return distinct;
}

/**
 * Вырожденный ли набор байт: меньше четырёх разных значений.
 *
 * [AUD-001, ревью] Секрет из такого набора перебирается за сотни попыток,
 * поэтому такой результат нельзя сохранять: auth::generateToken() берёт
 * его повторно, а в крайнем случае смешивает с данными устройства и
 * предупреждает в журнале.
 */
inline bool tokenBytesDegenerate(const uint8_t* rnd, size_t n) {
    return tokenDistinctBytes(rnd, n) < 4;
}

} // namespace auth
} // namespace th
