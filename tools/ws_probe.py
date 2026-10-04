"""Проверка живого WebSocket-кадра ESP на реальном устройстве.

Зачем: размер кадра в прошивке проверяется переполнением буфера, и на стенде
это проявляется ТОЛЬКО как «интерфейс перестал обновляться». Скрипт снимает
длину кадра напрямую — это единственный способ узнать запас ДО того, как он
исчерпан.

Устройство только ОТПРАВЛЯЕТ кадры (WebSocket исходящий, см. src/port/ws.h),
поэтому клиент ничего не шлёт, кроме рукопожатия.

Путь по умолчанию — «/», ровно как в панели (data/app.js: ws://host:81/).
На ESP32 это не мелочь: AsyncWebSocket сопоставляет запрос по url(), и путь
«/ws» получил бы 404 вместо рукопожатия.
"""
import base64
import os
import socket
import struct
import sys


def ws_connect(host, port, path='/'):
    s = socket.create_connection((host, port), timeout=10)
    key = base64.b64encode(os.urandom(16)).decode()
    req = (
        f"GET {path} HTTP/1.1\r\n"
        f"Host: {host}:{port}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"
    )
    s.sendall(req.encode())

    # Заголовки ответа читаем до пустой строки — они могут прийти двумя
    # сегментами, поэтому побайтово до "\r\n\r\n".
    buf = b''
    while b'\r\n\r\n' not in buf:
        chunk = s.recv(1)
        if not chunk:
            raise RuntimeError('соединение закрыто на рукопожатии')
        buf += chunk
    head, rest = buf.split(b'\r\n\r\n', 1)
    status = head.split(b'\r\n')[0].decode('utf-8', 'replace')
    if '101' not in status:
        raise RuntimeError('рукопожатие отклонено: ' + status)
    return s, rest


def read_frames(s, rest, want=6):
    """Возвращает список (длина, полезная нагрузка) для want кадров."""
    out = []
    buf = rest
    while len(out) < want:
        # Заголовок кадра: 2 байта минимум.
        while len(buf) < 2:
            buf += s.recv(4096)
        b0, b1 = buf[0], buf[1]
        opcode = b0 & 0x0F
        masked = b1 & 0x80
        ln = b1 & 0x7F
        idx = 2
        if ln == 126:
            while len(buf) < 4:
                buf += s.recv(4096)
            ln = struct.unpack('>H', buf[2:4])[0]
            idx = 4
        elif ln == 127:
            while len(buf) < 10:
                buf += s.recv(4096)
            ln = struct.unpack('>Q', buf[2:10])[0]
            idx = 10
        if masked:
            idx += 4
        while len(buf) < idx + ln:
            buf += s.recv(4096)
        payload = buf[idx:idx + ln]
        buf = buf[idx + ln:]
        out.append((opcode, ln, payload))
    return out


def main():
    host = sys.argv[1] if len(sys.argv) > 1 else '192.0.2.114'
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 81
    limit = int(sys.argv[3]) if len(sys.argv) > 3 else 512

    s, rest = ws_connect(host, port)
    frames = read_frames(s, rest, want=8)
    s.close()

    print(f'буфер кадра в прошивке: {limit} байт')
    worst = 0
    for opcode, ln, payload in frames:
        text = payload.decode('utf-8', 'replace')
        worst = max(worst, ln)
        # Первые 400 символов: достаточно, чтобы увидеть новые поля.
        print(f'  opcode={opcode} len={ln}  {text[:400]}')
    print(f'максимальный кадр: {worst} / {limit}, запас {limit - worst} байт')
    print('ИТОГ:', 'OK' if worst < limit else 'ПЕРЕПОЛНЕНИЕ')


if __name__ == '__main__':
    main()