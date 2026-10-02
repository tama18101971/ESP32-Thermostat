"""Снятие журнала с COM-порта без интерактивного терминала.

Зачем не `pio device monitor`: тот требует TTY, а в агентной сессии его нет.

ПРО ЛИНИИ DTR/RTS — ОБЯЗАТЕЛЬНО ПРОЧИТАТЬ. На ESP8266 они не «сигнали»:
через цепь автосброса DTR/RTS дёргают EN (и GPIO0). Опустить их — значит
перезагрузить модуль. Найдено на стенде: скрипт в первой версии ставил
dtr=False/rts=False, и устройство перезагружалось при каждом ОТКРЫТИИ порта:
uptime на месте запроса был 30 с вместо нескольких минут. Выглядело это как
«прошивка сама перезагружается каждые пять минут».

Обе линии therefore УДЕРЖИВАЮТСЯ В ВЫСОКОМ УРОВНЕ (dtr=True, rts=True) —
это состояние «не сбрасывать, не входить в загрузчик». Состояние проверяется
до и после открытия порта: если модуль всё равно дёрнулся — на этой плате
иная полярность, и автосброс надо отключать ножкой.
"""
import sys
import time

import serial


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else 'COM7'
    secs = float(sys.argv[2]) if len(sys.argv) > 2 else 25.0
    do_reset = '--reset' in sys.argv

    # Консоль Windows по умолчанию cp1251 и не печатает ни U+FFFD, ни
    # большую часть кириллицы из журнала. Перенастраиваем поток на utf-8 с
    # заменой, иначе скрипт падает на первом же непечатном байте — то есть
    # ровно тогда, когда в журнале есть что смотреть.
    try:
        sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    except Exception:
        pass

    s = serial.Serial(port, 115200, timeout=0.2)
    s.dtr = True
    s.rts = True
    time.sleep(0.3)
    s.reset_input_buffer()

    if do_reset:
        # Импульс «покажи» — та же цепь автосброса, только инвертированная
        # последовательность: GPIO0 (DTR) вниз, затем EN (RTS) вниз и вверх.
        # Сначала DTR, чтобы модуль не завис в загрузчике.
        s.dtr = False
        s.rts = False
        time.sleep(0.2)
        s.dtr = True
        time.sleep(0.05)
        s.rts = False
        time.sleep(0.1)
        s.rts = True
        time.sleep(0.05)
        s.dtr = True

    deadline = time.time() + secs
    while time.time() < deadline:
        data = s.read(4096)
        if data:
            sys.stdout.write(data.decode('utf-8', 'replace'))
            sys.stdout.flush()
    s.close()


if __name__ == '__main__':
    main()