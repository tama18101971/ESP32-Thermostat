#ifndef TH_WEB_JSON_H
#define TH_WEB_JSON_H

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

namespace th {
namespace web {

class Json {
public:
    void begin(char* buf, size_t cap) {
        buf_ = buf; cap_ = cap; len_ = 0; ovf_ = false;
        buf_[0] = '\0';
    }
    void reset() { len_ = 0; ovf_ = false; if (cap_) buf_[0] = '\0'; }

    void raw(const char* s) { if (s) add("%s", s); }

    // [D-13] Нечисловое значение в JSON — это либо `nan`, либо `inf`, и оба
    // делают документ НЕРАЗБИРАЕМЫМ целиком: клиент падает на парсинге и
    // теряет вместе с уставкой ещё и состояние реле. Подставлять 0 нельзя —
    // это ровно тот подменённый ноль, которого в проекте быть не должно.
    // Поэтому значение объявляется ОТСУТСТВИЕМ (`null`): JSON остаётся
    // разбираемым, а потребитель обязан трактовать null как «значения нет».
    // Достижимого пути на сегодня нет (setpoint/hysteresis/k нормализуются
    // в clamp.h, агрегаты считаются в целых) — это предохранитель на
    // будущее поле с делением.
    static bool isFiniteFloat(float v) {
        return v == v && v <= 3.402823466e+38f && v >= -3.402823466e+38f;
    }
    void addF(float v, int prec) {
        if (!isFiniteFloat(v)) { add("null"); return; }
        add("%.*f", prec, (double)v);
    }

    void add(const char* fmt, ...) {
        if (ovf_ || !buf_) return;
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(buf_ + len_, cap_ - len_, fmt, ap);
        va_end(ap);
        if (n < 0 || (size_t)n >= cap_ - len_) { ovf_ = true; return; }
        len_ += (size_t)n;
    }

    // Ставит запятую-разделитель, только если она действительно нужна:
    // в начале объекта/массива и после уже выведенной запятой — лишняя.
    // Именно из-за ручного чередования «запятая после значения» и
    // «запятая перед именем» в вывод попадали пропущенные и двойные
    // запятые, и JSON переставал разбираться.
    void sep() {
        if (len_ == 0) return;
        const char c = buf_[len_ - 1];
        if (c == '{' || c == '[' || c == ',') return;
        ch(',');
    }

    // --- именованные поля ---
    void key(const char* k) { sep(); add("\"%s\":", k); }
    void kv(const char* k, float v, int prec) { key(k); addF(v, prec); }
    void kv(const char* k, int v)             { key(k); add("%d", v); }
    void kvU(const char* k, unsigned v)       { key(k); add("%u", (unsigned)v); }
    void kvB(const char* k, bool v)           { key(k); add("%s", v ? "true" : "false"); }
    void kvS(const char* k, const char* v)    { key(k); str(v); }

    void str(const char* v) {
        add("\"");
        if (v) {
            // [D-08] Раньше строка молча укорачивалась, когда места не хватало:
            // цикл просто останавливался, JSON оставался разбираемым, а
            // значение — тихо обрезанным. Клиент показал бы «2026-10-0» и не
            // заметил. Теперь обрыв помечает переполнение, и вызывающий отдаёт
            // явную ошибку (503) вместо правдоподобных неполных данных.
            for (const char* p = v; *p; p++) {
                if (len_ + 8 >= cap_) { ovf_ = true; break; }
                char c = *p;
                if (c == '"' || c == '\\') { add("\\%c", c); }
                else if ((unsigned char)c < 0x20) { add("\\u%04x", (unsigned)(unsigned char)c); }
                else add("%c", c);
            }
        }
        add("\"");
    }
    void ch(char c) { add("%c", c); }

    // Убирает завершающую запятую и закрывает объект/массив.
    void endObj() { if (len_ && buf_[len_ - 1] == ',') len_--; if (len_ + 1 < cap_) { buf_[len_] = '}'; buf_[len_ + 1] = '\0'; len_++; } }
    void endArr() { if (len_ && buf_[len_ - 1] == ',') len_--; if (len_ + 1 < cap_) { buf_[len_] = ']'; buf_[len_ + 1] = '\0'; len_++; } }

    const char* c_str()  const { return buf_; }
    size_t      size()   const { return len_; }
    bool        overflow() const { return ovf_; }
    char*       buffer() const { return buf_; }
    size_t      capacity() const { return cap_; }

private:
    char*   buf_ = nullptr;
    size_t  cap_ = 0;
    size_t  len_ = 0;
    bool    ovf_ = false;
};

} // namespace web
} // namespace th

#endif
