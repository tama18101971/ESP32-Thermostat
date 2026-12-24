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
    # aislop-ignore-next-line ai-slop/swallowed-exception -- поток не перенастраивается на старой консоли; захват продолжим как есть
    except (AttributeError, ValueError, OSError):
        pass

    s = serial.Serial(port, 115200, timeout=0.2)
    s.dtr = True
    s.rts = True
    time.sleep(0.3)
    s.reset_input_buffer()

    # [AUD-030] У ESP32-C3 с НАТИВНЫМ USB (VID 303A) иначе назначены выводы
    # DTR/RTS: DTR -> GPIO9 (загрузочный strap), RTS -> EN. Прежняя
    # последовательность (DTR вниз на время сброса) прижимала GPIO9, и плата
    # уходила в загрузчик (boot:0x5 DOWNLOAD) и переставала отвечать — её
    # приходилось выводить из загрузчика перепрошивкой. Для таких плат нужен
    # обычный сброс: GPIO9 держим ВЫСОКИМ, импульсируем только EN.
    native_usb = False
    try:
        from serial.tools import list_ports
        want = port.replace('-', '').upper()
        for p in list_ports.comports():
            if p.device.replace('-', '').upper() == want:
                native_usb = (p.vid == 0x303A)
                break
    except Exception:
        native_usb = False

    if do_reset:
        if native_usb:
            # ESP32-C3 (нативный USB): GPIO9 ВЫСОКИЙ (не загрузчик), сброс
            # только через EN.
            s.dtr = True
            s.rts = True
            time.sleep(0.05)
            s.rts = False      # EN вниз -> сброс
            time.sleep(0.1)
            s.rts = True       # EN вверх -> старт приложения
            time.sleep(0.05)
        else:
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
    t0 = time.monotonic()
    # Отметка секунд от старта чтения. В журнале прошивки меток времени нет,
    # а без них нельзя сказать, КУДА уходит boot: «устройство 17 секунд не
    # отвечает» — это факт, а «Wi-Fi поднимается 10 секунд, самопроверка 4»
    # — это диагноз с решением.
    buf = ''
    while time.time() < deadline:
        data = s.read(4096)
        if not data:
            continue
        text = data.decode('utf-8', 'replace')
        buf += text
        while '\n' in buf:
            line, buf = buf.split('\n', 1)
            line = line.rstrip('\r')
            if not line:
                continue
            sys.stdout.write('[%6.2fs] %s\n' % (time.monotonic() - t0, line))
            sys.stdout.flush()
    if buf.strip():
        sys.stdout.write('[%6.2fs] %s\n' % (time.monotonic() - t0, buf.strip()))
    s.close()


if __name__ == '__main__':
    main()