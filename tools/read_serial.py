"""
read_serial.py - читает COM-порт ESP8266 и печатает лог загрузки.

Нужен вместо `pio device monitor`, которому требуется интерактивный
терминал на stdin: при перенаправлении вывода он завершается ошибкой
"requires an interactive terminal on stdin".

Запуск (из корня проекта):
    python tools/read_serial.py COM7 115200 12
        -> печатает 12 секунд лога в консоль

    python tools/read_serial.py COM7 115200 12 reset boot.log
        -> пишет лог в UTF-8 файл boot.log (удобно для кириллицы:
           консоль Windows по умолчанию cp1251 и не печатает UTF-8)

Четвёртый аргумент "reset" даёт импульс DTR/RTS, перезагружающий ESP8266.
"""
import sys
import time
import serial


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else "COM7"
    baud = int(sys.argv[2]) if len(sys.argv) > 2 else 115200
    seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 12.0
    toggle_dtr = (len(sys.argv) > 4 and sys.argv[4] == "reset")
    out_path = sys.argv[5] if len(sys.argv) > 5 else None

    # Консоль Windows по умолчанию cp1251: печать UTF-8 кириллицы падает
    # с UnicodeEncodeError. Поэтому всегда пишем в поток, открытый явно.
    stream = open(out_path, "w", encoding="utf-8", errors="replace") if out_path \
        else sys.stdout

    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.2
    ser.dtr = False
    ser.rts = False
    ser.open()
    stream.write(f"# opened {port} @ {baud}\n")
    stream.flush()

    if toggle_dtr:
        # ESP8266 сбрасывается через цепочку DTR/RTS (EN, CH_PD).
        # DTR держим выключенным: GPIO15 должен оставаться LOW,
        # иначе ESP стартует не в обычном режиме.
        ser.dtr = False
        ser.rts = True
        time.sleep(0.15)
        ser.rts = False
        time.sleep(0.05)
        stream.write("# reset pulse sent\n")
        stream.flush()

    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            data = ser.read(512)
        except serial.SerialException:
            break
        if data:
            stream.write(data.decode("utf-8", errors="replace"))
            stream.flush()

    ser.close()
    stream.write("# closed\n")
    stream.flush()
    if out_path:
        stream.close()
        print(f"# log written to {out_path}")


main()
