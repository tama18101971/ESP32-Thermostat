/**
 * port/ble.h — драйвер пассивного BLE-скана (только ESP32/C3).
 *
 * ЕДИНСТВЕННОЕ место в проекте, где живут BLE-заголовки фреймворка.
 * При TH_BLE_USE=0 или на ESP8266 функции — пустышки, и ни один BLE-символ
 * не линкуется.
 *
 * Контракт: колбэк скана работает в GAP-задаче, поэтому он НЕ разбирает
 * пакеты и не трогает состояние: копирует адрес, тип адреса, RSSI и до 31 Б
 * рекламы в очередь FreeRTOS. Разбор делает loop() через blePopAdv().
 */
#ifndef TH_PORT_BLE_H
#define TH_PORT_BLE_H

#include <stdint.h>
#include <stddef.h>
#include "config.h"

namespace port {

struct BleAdv {
    uint8_t mac[6];       ///< адрес рекламодателя, MSB-first
    uint8_t addrType;
    int8_t  rssi;
    uint8_t len;
    uint8_t data[31];
};

/** Инициализировать BLE-стек. false = BLE недоступен, DS18B20 работает. */
bool bleBegin();

/** BLE инициализирован и готов к сканированию. */
bool bleAvailable();

/** Сколько миллисекунд заняла инициализация (диагностика/замер). */
uint32_t bleInitMs();

/**
 * Запустить пассивную сессию скана.
 * @param durationMs длительность сессии
 * @return false, если стек занят/не готов (повтор по backoff)
 */
bool bleStartScan(uint32_t durationMs);

/** Остановить сессию (watchdog, пауза). Безопасен при незапущенной сессии. */
void bleStopScan();

/** Завершилась ли текущая сессия штатно (колбэк фреймворка). */
bool bleSessionDone();

/** Снять одну рекламу из очереди. false = очередь пуста. */
bool blePopAdv(BleAdv& out);

/** Сколько реклам потеряно из-за полной очереди. */
uint32_t bleDropped();

} // namespace port

#endif // TH_PORT_BLE_H
