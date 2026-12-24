import base64
import os
import socket
import struct
import sys
import time

# AUD-09: регистратор кадров WebSocket. Подключается к ws://host:port, пишет
# (время, тип, размер) каждого кадра в CSV. Классификация: {"ka":1...} - ka
# (keepalive мини-кадр при придавленной куче), остальное - data. По файлу
# видно, как чередуются режимы: флаппинг = ka/data перемешаны посекундно,
# чистый режим = длинные серии одного типа.

host = sys.argv[1]
port = int(sys.argv[2])
seconds = float(sys.argv[3])
out_path = sys.argv[4]

key = base64.b64encode(os.urandom(16)).decode()
req = (
    f"GET / HTTP/1.1\r\n"
    f"Host: {host}:{port}\r\n"
    f"Upgrade: websocket\r\n"
    f"Connection: Upgrade\r\n"
    f"Sec-WebSocket-Key: {key}\r\n"
    f"Sec-WebSocket-Version: 13\r\n\r\n"
).encode()

s = socket.create_connection((host, port), timeout=10)
s.sendall(req)
buf = b""
while b"\r\n\r\n" not in buf:
    d = s.recv(4096)
    if not d:
        print("handshake failed: EOF")
        sys.exit(1)
    buf += d
head, rest = buf.split(b"\r\n\r\n", 1)
print(head.split(b"\r\n")[0].decode())
if b"101" not in head.split(b"\r\n")[0]:
    print("handshake rejected")
    sys.exit(1)

s.settimeout(1.0)
t0 = time.time()
buf = rest
rows = []
n_conn_err = 0
while time.time() - t0 < seconds:
    while len(buf) >= 2:
        b0, b1 = buf[0], buf[1]
        opcode = b0 & 0x0F
        ln = b1 & 0x7F
        off = 2
        if ln == 126:
            if len(buf) < 4:
                break
            ln = struct.unpack(">H", buf[2:4])[0]
            off = 4
        elif ln == 127:
            if len(buf) < 10:
                break
            ln = struct.unpack(">Q", buf[2:10])[0]
            off = 10
        if len(buf) < off + ln:
            break
        payload = buf[off:off + ln]
        buf = buf[off + ln:]
        if opcode == 0x1:
            kind = "ka" if payload.startswith(b'{"ka":1') else "data"
            rows.append((time.time() - t0, kind, len(payload)))
        elif opcode == 0x8:
            print("server close frame")
            t_end = seconds
            s.close()
            with open(out_path, "w", encoding="utf-8") as f:
                f.write("t,type,size\n")
                for t, k, n in rows:
                    f.write(f"{t:.3f},{k},{n}\n")
            print(f"frames={len(rows)} written to {out_path}")
            sys.exit(0)
        elif opcode == 0x9:  # ping -> pong
            try:
                s.sendall(b"\x8A" + bytes([len(payload)]) + payload)
            # aislop-ignore-next-line ai-slop/swallowed-exception -- пир мог закрыться между recv и pong; разрыв покажет следующий recv
            except OSError:
                pass
    try:
        d = s.recv(8192)
        if not d:
            print("EOF from server")
            break
        buf += d
    except socket.timeout:
        continue
    except OSError as e:
        n_conn_err += 1
        print(f"recv error: {e}")
        break
try:
    s.close()
# aislop-ignore-next-line ai-slop/swallowed-exception -- закрытие уже мёртвого сокета на выходе захвата кадров
except OSError:
    pass

with open(out_path, "w", encoding="utf-8") as f:
    f.write("t,type,size\n")
    for t, k, n in rows:
        f.write(f"{t:.3f},{k},{n}\n")

ka = sum(1 for _, k, _ in rows if k == "ka")
data = sum(1 for _, k, _ in rows if k == "data")
print(f"frames={len(rows)} ka={ka} data={data} -> {out_path}")
# Смены режима: сколько раз тип отличается от предыдущего.
switches = sum(1 for i in range(1, len(rows)) if rows[i][1] != rows[i - 1][1])
print("mode switches:", switches)
if rows:
    print("first/last:", rows[0], rows[-1])
