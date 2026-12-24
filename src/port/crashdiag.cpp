// ВРЕМЕННОЕ средство розыска: захват РЕАЛЬНОГО exception frame ESP8266.
//
// Зачем. Штатный дамп ядра (>>>stack<<<) печатает окно ПАМЯТИ стека от
// sp_dump+offset до вершины. Это не трассировка вызовов: в окне лежит всё,
// что там осталось от ПРЕДЫДУЩИХ глубоких вызовов, в том числе кадры загрузчика
// (call_user_start, app_entry_redefinable). Поэтому присутствие конкретной
// функции в этом дампе ничего не доказывает.
//
// Настоящий caller ROM memcpy находится в САМОМ exception frame: ядро при входе
// в обработчик сохраняет epc (адрес инструкции, где случилось исключение) и всю
// привилегированную связку a0..a15. a0 — это адрес возврата из сбойной функции,
// то есть РОВНО ТОТ вызов, который сделал memcpy с NULL.
//
// Установка собственного обработчика на EXCCAUSE_STORE_PROHIBITED (29) даёт
// ef->epc и ef->a0 напрямую. Это и есть недостающее доказательство.
//
// СНЯТЬ вместе с TH_HTTP_STREAM_DIAG по завершении розыска.

#include "config.h"

#if defined(TH_PLATFORM_ESP8266)

// Ловушка НЕ зависит от TH_HTTP_STREAM_DIAG. Это осознанно и важно для
// чистоты эксперимента: DIAG=1 добавляет к каждой записи замеры кучи и
// millis(), то есть меняет тайминг передачи. Ровно поэтому клетки матрицы с
// DIAG=1 и DIAG=0 нельзя сравнивать напрямую, а ловушка исключения тайминг
// обычного тракта не трогает вовсе (обработчик ставится на единичную
// инструкцию входа в обработчик прерывания и до падения не исполняется).

#include <Arduino.h>
#include <esp8266_undocumented.h>
#include <string.h>

// Номер причины исключения Xtensa. Объявлен в xtensa/config/core.h, который
// в этом проекте не включён, поэтому значение указано явно и проверяется ниже
// по самому факту срабатывания: при cause != 29 ловушка молчит и уходит в
// штатный обработчик.
//
//   28 = EXCCAUSE_LOAD_PROHIBITED
//   29 = EXCCAUSE_STORE_PROHIBITED  <- наш случай
#ifndef EXCCAUSE_STORE_PROHIBITED
#define EXCCAUSE_STORE_PROHIBITED 29
#endif

namespace port {

// Обход стека вручную по call0 ABI невозможен без окна регистров, но у нас
// есть ef->a1... нет: в frame нет a1. Однако адрес возврата верхнего кадра есть,
// и этого достаточно, чтобы назвать виновника. Полную цепочку даёт адрес
// возврата, снятый с a_reg[0] (a0).

static void printHex32(uint32_t v) {
    char buf[11];
    uint8_t n = 0;
    if (v == 0) {
        Serial.print(F("0x00000000"));
        return;
    }
    while (v && n < 8) {
        uint8_t d = (uint8_t)(v & 0xF);
        buf[n++] = (char)(d < 10 ? ('0' + d) : ('a' + d - 10));
        v >>= 4;
    }
    Serial.print(F("0x"));
    while (n) Serial.write(buf[--n]);
}

static void printReg(const __FlashStringHelper* name, uint32_t v) {
    Serial.print(name);
    printHex32(v);
    Serial.write(' ');
}

static void IRAM_ATTR storeProhibitedHandler(struct __exception_frame* ef, int cause) {
    if (cause != EXCCAUSE_STORE_PROHIBITED) {
        _xtos_set_exception_handler(cause, nullptr);
        return;
    }
    Serial.println();
    Serial.println(F("=== CRASHDIAG: real exception frame ==="));
    printReg(F("epc      ="), ef->epc);
    printReg(F("cause    ="), (uint32_t)cause);
    // ВНИМАНИЕ: ef->unused — это vpri (виртуальный приоритет), а НЕ excvaddr.
    // Реального excvaddr в struct __exception_frame нет вовсе: ядро декодирует
    // его из инструкции по ef->epc (core_esp8266_vm.cpp, __EXCEPTION_HANDLER_
    // PREAMBLE). Штатный postmortem берёт excvaddr из RTC-памяти, и там он 0.
    printReg(F("vpri     ="), (uint32_t)ef->unused);
    Serial.println();
    printReg(F("a0(ret)  ="), ef->a0);
    Serial.println();
    printReg(F("a2       ="), ef->a2);
    printReg(F("a3       ="), ef->a3);
    printReg(F("a4       ="), ef->a4);
    Serial.println();
    printReg(F("a5       ="), ef->a5);
    printReg(F("a6       ="), ef->a6);
    printReg(F("a7       ="), ef->a7);
    Serial.println();
    printReg(F("a8       ="), ef->a8);
    printReg(F("a9       ="), ef->a9);
    printReg(F("a10      ="), ef->a10);
    Serial.println();
    printReg(F("a11      ="), ef->a11);
    printReg(F("a12      ="), ef->a12);
    printReg(F("a13      ="), ef->a13);
    Serial.println();
    printReg(F("a14      ="), ef->a14);
    printReg(F("a15      ="), ef->a15);
Serial.println();

    // Поиск вызывающего. В frame нет a1, поэтому обойти стек по call0 ABI
    // нельзя. Но адрес возврата верхнего кадра лежит в памяти рядом с frame, и
    // все слова, попадающие в диапазоны КОДА (iram 0x4010...., irom flash
    // 0x4020...., ROM 0x4000....), — это кандидаты в return address. Печатаем
    // их подряд; символизация делается после по таблице символов.
    Serial.println(F("CRASHDIAG: stack words (offset: value)"));
    {
        const uint32_t* base = (const uint32_t*)(void*)ef;
        for (uint32_t i = 0; i < 320; i++) {
            const uint32_t v = base[i];
            const bool looksLikeCode =
                (v >= 0x40000000u && v < 0x40300000u) ||
                (v >= 0x40201010u && v < 0x40264000u);
            if (looksLikeCode) {
                Serial.print(F("STK +"));
                printHex32(i * 4);
                Serial.print(F(" : "));
                printHex32(v);
                Serial.println();
            }        }
    }
    Serial.println();
    Serial.flush();
    // Возврат в штатный обработчик невозможен: исключение неисключимо, и без
    // снятия ловушки плата уйдёт в цикл исключений и добьётся watchdog (на
    // стенде это и случилось: rst cause:4). Поэтому ловушка снимается и
    // выполняется возврат — плата перезагружается сторожевым таймером, а
    // напечатанное выше сохраняется в журнале.
    _xtos_set_exception_handler(cause, nullptr);
    ets_printf("\nCRASHDIAG done\n");
}

void installCrashDiag() {
    _xtos_set_exception_handler(EXCCAUSE_STORE_PROHIBITED, storeProhibitedHandler);

    // Решающий эксперимент «слоты против RAM», см. TH_CRASHDIAG_HEAP_STEAL в
    // config.h. Забрать ОДИН блок кучи при старте и не освобождать.
#if TH_CRASHDIAG_HEAP_STEAL > 0
    const uint32_t before = ESP.getFreeHeap();
    void* stolen = malloc(TH_CRASHDIAG_HEAP_STEAL);
    const uint32_t after = ESP.getFreeHeap();
    if (stolen) memset(stolen, 0xA5, TH_CRASHDIAG_HEAP_STEAL);  // блок не оптимизируется прочь
    Serial.print(F("CRASHDIAG: heap steal "));
    Serial.print((unsigned)TH_CRASHDIAG_HEAP_STEAL);
    Serial.print(stolen ? F(" OK, ptr=") : F(" FAILED, free="));
    if (stolen) printHex32((uint32_t)(uintptr_t)stolen);
    Serial.print(F(" free before="));
    printHex32(before);
    Serial.print(F(" after="));
    printHex32(after);
    Serial.println();
    Serial.flush();
#endif
}

// --- Водяной знак кучи на время потока (§11/§13 аудита) ---
//
// Считает минимум свободной кучи и минимум наибольшего сплошного блока ЗА
// ВСЁ время работы, отдельные точки не пишет. Опрашивается раз в проход
// streamService() (не чаще раза в ~10 мс) и ТОЛЬКО пока идёт поток — вне
// потока стоимость нулевая. Печать раз в TH_CRASHDIAG_HEAP_LOG_MS, чтобы не
// менять тайминг передачи частым UART-выводом (§12 аудита: диагностика,
// которая меняет результат, — отдельный фактор).
static uint32_t s_minFree     = 0xFFFFFFFFu;
static uint32_t s_minMaxBlock = 0xFFFFFFFFu;
static uint32_t s_lastPrintMs = 0;

void crashDiagHeapWatchdog(uint32_t nowMs) {
    const uint32_t free = ESP.getFreeHeap();
    const uint32_t block = ESP.getMaxFreeBlockSize();
    if (free < s_minFree) s_minFree = free;
    if (block < s_minMaxBlock) s_minMaxBlock = block;
    if (nowMs - s_lastPrintMs >= 5000u) {
        s_lastPrintMs = nowMs;
        Serial.print(F("CRASHDIAG: heap min free="));
        printHex32(s_minFree);
        Serial.print(F(" minBlock="));
        printHex32(s_minMaxBlock);
        Serial.println();
    }
}

void crashDiagHeapReset() {
    s_minFree = 0xFFFFFFFFu;
    s_minMaxBlock = 0xFFFFFFFFu;
    s_lastPrintMs = millis();
}

} // namespace port

#else

namespace port {
void installCrashDiag() {}
void crashDiagHeapWatchdog(uint32_t) {}
void crashDiagHeapReset() {}
} // namespace port

#endif
