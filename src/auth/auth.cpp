/**
 * auth.cpp — аутентификация и защита от CSRF для REST API.
 *
 * Секрет: 16 шестнадцатеричных символов (64 бита) СЛУЧАЙНЫХ данных от ГСЧ
 * микросхемы. Секрет хранится в NVS (запись REC_AUTH_TOKEN) и переживает
 * перезагрузку; генерируется заново, только если записи нет или её версия
 * устарела.
 *
 * [AUD-001] Раньше секрет был ПРОИЗВОДНОЙ от chip ID и MAC-адреса по FNV-1a
 * с солями, известными из исходного кода, а MAC отдаётся в /api/status без
 * токена. Значит, секрет вычислялся любым, кто видит HTTP-порт: это не
 * защита, а её отсутствие (полный доступ к отопительному прибору, включая
 * загрузку произвольной прошивки). Теперь секрет случайный и хранится только
 * в NVS и в Serial-журнале при первой генерации.
 *
 * Пароль резервной точки доступа — производная от того же случайного
 * секрета: он тоже перестал быть вычислимым из публичного MAC.
 *
 * Раньше длина была 32 символа. На телефоне такой ввод давал постоянные
 * ошибки (две причины: длина и регистр — клавиатура подставляет заглавные
 * буквы), из-за чего отопление невозможно было включить. Сейчас 16 символов
 * двумя блоками по 8, сравнение регистронезависимое, пробелы допускаются.
 */
#include "auth.h"
#include "storage/storage.h"
#include "log.h"
#include "auth/token_gen.h"
#include "port/crypto.h"
#include "port/board.h"
#include "port/sys.h"
#include <string.h>
#include <stdio.h>

namespace th {
namespace auth {

static char     s_token[TH_AUTH_TOKEN_LEN] = {0};
static bool     s_ready       = false;
static bool     s_regenerated = false;
// [AUD-001] Секрет УСТАРЕВШИЙ: выводится из chip ID и MAC-адреса, которые
// устройство само отдаёт в /api/status без токена. Принимается, но помечается:
// интерфейс предлагает сменить его (rotateToken), иначе после обновления по
// OTA владелец устройства без Serial-порта потерял бы доступ к настройкам.
static bool     s_legacy      = false;
static uint32_t s_rejected    = 0;

// ---------------------------------------------------------------------------
//  Генерация секрета
// ---------------------------------------------------------------------------
//
// [AUD-001] Секрет — 8 случайных байт от ГСЧ микросхемы (esp_random()).
// Никакой производной от chip ID и MAC: те данные публичны (MAC отдаёт
// /api/status без токена), поэтому производная от них секретом не является.
//
// ГСЧ на ESP8266 и ESP32/C3 — аппаратный, он же питает генератор ключей
// TLS-стека. Дополнительно смешиваем байты между собой, чтобы нули в
// старших байтах не давали предсказуемой структуры секрета.

static void generateToken(char* out, size_t outLen) {
    uint8_t rnd[8];

    port::randomBytes(rnd, sizeof(rnd));

    // [AUD-001, ревью] Отбраковка вырожденной случайности. Если генератор
    // отдаёт одно и то же (холодный TRNG, слишком частые чтения), секрет
    // получил бы несколько бит энтропии и перебирался за сотни попыток.
    // Сначала — ещё одна попытка; если и она вырожденная, смешиваем с
    // данными, уникальными для устройства и загрузки, и честно говорим об
    // этом в журнале: секрет тогда слабее, но не предсказуем на всех
    // устройствах сразу.
    if (tokenBytesDegenerate(rnd, sizeof(rnd))) {
        uint8_t again[8];
        port::randomBytes(again, sizeof(again));
        if (!tokenBytesDegenerate(again, sizeof(again))) {
            memcpy(rnd, again, sizeof(rnd));
        } else {
            uint8_t chip[4];
            port::boardChipId(chip);
            const uint32_t mix = (uint32_t)port::sysFreeHeap()
                               ^ ((uint32_t)chip[0] << 24) ^ ((uint32_t)chip[1] << 16)
                               ^ ((uint32_t)chip[2] << 8) ^ (uint32_t)chip[3];
            for (uint8_t i = 0; i < sizeof(rnd); i++) {
                rnd[i] = (uint8_t)(mix >> (8u * (i & 3u))) ^ chip[i & 3u] ^ (uint8_t)(i * 37u);
            }
            LOG_W("AUTH", "hardware RNG looks degenerate - secret mixed with device data");
        }
    }

    // Смешивание и сборка — в чистом заголовке, чтобы правило проверялось
    // нативным тестом (src/auth/token_gen.h).
    mixTokenBytes(rnd, sizeof(rnd));
    formatTokenFromBytes(rnd, sizeof(rnd), out, outLen);
}

static bool tokenLooksValid(const char* t) {
    if (!t) return false;
    size_t n = 0;
    while (n <= TH_AUTH_TOKEN_MAX_LEN) {
        const char c = t[n];
        if (c == '\0') break;
        const bool hex = (c >= '0' && c <= '9') ||
                         (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F');
        if (!hex) return false;
        n++;
    }
    if (t[n] != '\0') return false;                       // не строка вовсе
    return n >= TH_AUTH_TOKEN_MIN_LEN && n <= TH_AUTH_TOKEN_MAX_LEN;
}

// ---------------------------------------------------------------------------
//  Публичный интерфейс
// ---------------------------------------------------------------------------
bool begin() {
    s_ready = false;
    s_regenerated = false;
    s_legacy = false;

    AuthTokenPayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = TH_AUTH_TOKEN_STRUCT_VERSION;

    // [BUG-018] Версия проверяется наравне с длиной. При несовпадении
    // секрет не принимается и генерируется заново — это безопасная
    // реакция: старый секрет всё равно неизвестен пользователю, если
    // формат менялся вместе с прошивкой.
    //
    // [AUD-001] ИСКЛЮЧЕНИЕ для версии 3: её секрет ПРОИЗВОДИМ от chip ID и
    // MAC-адреса, а MAC устройство само отдаёт в /api/status без токена.
    // Такой секрет принимается, но помечается УСТАРЕВШИМ: иначе обновление
    // по OTA обнулило бы доступ владельца к устройству, доступному только по
    // сети (реальный котёл без COM-порта), — а новый секрет без Serial-порта
    // не прочитать. Вместо этого интерфейс предлагает смену (rotateToken),
    // которая выдаёт новый секрет по защищённому маршруту.
    if (storage().read(REC_AUTH_TOKEN, &p, sizeof(p)) && tokenLooksValid(p.token)) {
        const uint32_t ver = p.structureVersion;
        if (tokenVersionAccepted(ver)) {
            memcpy(s_token, p.token, sizeof(s_token));
            s_token[sizeof(s_token) - 1] = '\0';
            s_ready = true;
            s_legacy = tokenVersionIsLegacy(ver);
            if (s_legacy) {
                LOG_W("AUTH",
                      "API token is LEGACY (derived from chip ID / MAC - "
                      "computable by anyone who sees the HTTP port). "
                      "Rotate it: POST /api/auth/rotate");
            } else {
                LOG_I("AUTH", "API token loaded from NVS");
            }
        }
    }
    if (!s_ready) {
        generateToken(s_token, sizeof(s_token));
        s_regenerated = true;
        s_legacy = false;

        memset(&p, 0, sizeof(p));
        p.structureVersion = TH_AUTH_TOKEN_STRUCT_VERSION;
        strncpy(p.token, s_token, sizeof(p.token) - 1);
        if (!storage().write(REC_AUTH_TOKEN, &p, sizeof(p))) {
            // Секрет есть в ОЗУ, но не сохранён: до перезагрузки работаем,
            // после — будет сгенерирован новый. Сообщаем честно.
            LOG_E("AUTH", "token generated but NVS write failed");
        }
        // [AUD-001] Ничего не печатаем про источник секрета: раньше здесь был
        // выведен chip ID, из которого секрет выводился, — теперь это было бы
        // просто подсказкой для подбора.
        LOG_W("AUTH", "new API token generated (random) - read it from Serial");
    }

    s_ready = (s_token[0] != '\0');
    return s_ready;
}

bool tokenIsLegacy() { return s_legacy; }

/**
 * Смена секрета по явному запросу владельца.
 *
 * Требует текущего секрета (маршрут защищён requireAuth), поэтому её может
 * вызвать только тот, кто знает действующий токен. НОВЫЙ секрет отдаётся
 * один раз — в ответе на этот запрос: устройство больше нигде его не
 * публикует (ни один GET-маршрут секрет не отдаёт).
 */
bool rotateToken(char* out, size_t outLen) {
    if (!out || outLen == 0) return false;
    if (!s_ready) return false;

    char fresh[TH_AUTH_TOKEN_MAX_LEN + 1];
    memset(fresh, 0, sizeof(fresh));
    generateToken(fresh, sizeof(fresh));

    AuthTokenPayload p;
    memset(&p, 0, sizeof(p));
    p.structureVersion = TH_AUTH_TOKEN_STRUCT_VERSION;
    strncpy(p.token, fresh, sizeof(p.token) - 1);
    if (!storage().write(REC_AUTH_TOKEN, &p, sizeof(p))) {
        // Запись не удалась — оставляем прежний секрет: устройство продолжает
        // работать с ним, а не с тем, которого нет в NVS.
        LOG_E("AUTH", "token rotation aborted: NVS write failed");
        return false;
    }

    memcpy(s_token, fresh, sizeof(s_token));
    s_token[sizeof(s_token) - 1] = '\0';
    s_legacy = false;
    s_regenerated = true;

    strncpy(out, s_token, outLen - 1);
    out[outLen - 1] = '\0';
    LOG_W("AUTH", "API token rotated (new random secret stored)");
    return true;
}

void token(char* out, size_t outLen) {
    if (!out || outLen == 0) return;
    strncpy(out, s_token, outLen - 1);
    out[outLen - 1] = '\0';
}

bool regenerated()   { return s_regenerated; }
uint32_t rejectedCount() { return s_rejected; }

/**
 * Приведение значения заголовка к канонической форме: разделители
 * (дефис, пробел, таб) удаляются.
 *
 * Токен печатается и вводится двумя блоками через дефис
 * («XXXXXXXX-XXXXXXXX»), поэтому пользователь вставит его именно с
 * дефисом — и из вывода в Serial. Принимаем все варианты написания:
 * с разделителем, с пробелом и слитно.
 *
 * Слишком длинное значение отбрасывается целиком: обрезать нельзя, обрезок
 * мог бы случайно совпасть с префиксом настоящего секрета.
 */
static char s_incoming[TH_AUTH_TOKEN_MAX_LEN + 1];

static const char* normalizeIncoming(const char* v) {
    if (!v) return nullptr;
    size_t n = 0;
    for (size_t i = 0; v[i] != '\0'; i++) {
        const char c = v[i];
        if (c == '-' || c == ' ' || c == '\t') continue;
        if (n >= TH_AUTH_TOKEN_MAX_LEN) return "";
        s_incoming[n++] = c;
    }
    s_incoming[n] = '\0';
    return s_incoming;
}

/**
 * Сравнение постоянного времени, регистронезависимое.
 *
 * Проходим всегда ровно strlen(s_token) итераций независимо от результата:
 * ранний выход по первому различию позволил бы подбирать секрет побайтово
 * по времени ответа. Длина сравнивается тоже (в diff), но заранее, а не
 * выходом из цикла, и за границы a не читаем.
 */
static bool constantTimeEquals(const char* a) {
    const size_t n = strlen(s_token);
    const size_t m = a ? strlen(a) : 0;

    uint8_t diff = (uint8_t)((n ^ m) & 0xFF);
    for (size_t i = 0; i < n; i++) {
        const char ch = (i < m) ? a[i] : '\0';
        // A-Z -> a-z, иначе как есть. Ветвление одинаково для всех i.
        const char cl = (ch >= 'A' && ch <= 'F') ? (char)(ch - 'A' + 'a') : ch;
        diff |= (uint8_t)(cl ^ s_token[i]);
    }
    return diff == 0;
}

bool authorized(const char* headerValue, const char* uri) {
#if !TH_AUTH_REQUIRED
    (void)headerValue; (void)uri;
    return true;                       // режим стенда, см. config.h
#else
    if (!s_ready) {
        // Секрет не инициализирован: НИЧЕГО не разрешаем. Молчаливый
        // fail-open означал бы полностью открытое управление отоплением,
        // если NVS окажется повреждён.
        s_rejected++;
        LOG_E("AUTH", "token not ready, request rejected");
        return false;
    }
    if (!headerValue || !headerValue[0]) {
        s_rejected++;
        return false;
    }
    if (!constantTimeEquals(normalizeIncoming(headerValue))) {
        s_rejected++;
        LOG_W("AUTH", "rejected %s (bad or missing token)",
              uri ? uri : "?");
        return false;
    }
    return true;
#endif
}

bool csrfOk(const char* origin, const char* host) {
#if !TH_CSRF_GUARD
    (void)origin; (void)host;
    return true;
#else
    if (!origin || !origin[0]) return true;   // не браузер — нужен секрет
    if (!host || !host[0])       return false;  // Origin есть, Host нет — подозрительно

    // Сравниваем хост из Origin с нашим Host, отбрасывая схему и порт.
    const char* o = strstr(origin, "://");
    o = o ? (o + 3) : origin;

    const char* oEnd = o;
    while (*oEnd && *oEnd != ':' && *oEnd != '/') oEnd++;

    const char* hEnd = host;
    while (*hEnd && *hEnd != ':') hEnd++;

    const size_t oLen = (size_t)(oEnd - o);
    const size_t hLen = (size_t)(hEnd - host);
    if (oLen != hLen) return false;

    uint8_t diff = 0;
    for (size_t i = 0; i < oLen; i++) {
        char oc = o[i];
        if (oc >= 'A' && oc <= 'Z') oc = (char)(oc - 'A' + 'a');   // регистр
        diff |= (uint8_t)(oc ^ host[i]);
    }
    return diff == 0;
#endif
}

void apPassword(char* out, size_t outLen) {
    if (!out || outLen < 9) return;
    // [AUD-001] Пароль точки доступа — производная от того же случайного
    // секрета: стабилен между перезагрузками (секрет живёт в NVS) и не
    // выводится из публичных данных.
    //
    // [AUD-012, ревью] Резервного «случайного» пароля здесь нет намеренно:
    // auth::begin() вызывается раньше любого подъёма точки доступа, так что
    // секрет к этому моменту всегда готов. Случайный запасной вариант давал
    // бы РАЗНЫЙ пароль при каждом вызове — то есть не тот, на котором точка
    // доступа реально работает. Если секрета нет, пароль пустой, и точку
    // доступа поднимать нельзя: пустой пароль — это открытая сеть.
    if (!s_ready || !s_token[0]) {
        LOG_E("AUTH", "AP password unavailable: secret is not ready");
        out[0] = '\0';
        return;
    }
    char hex[9];
    uint8_t i = 0;
    for (; i < 8 && s_token[i]; i++) hex[i] = s_token[i];
    hex[i] = '\0';
    snprintf(out, outLen, "th%s", hex);
}

} // namespace auth
} // namespace th
