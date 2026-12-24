import socket
import sys
import time

# AUD-05: rejectUpload() -> send() + clientStop(), тело запроса ещё летит.
# Клиент докачивает тело ПОСЛЕ обрыва; финальный handleUpdatePost при
# завершении тела мог ответить вторым ответом (AsyncWebServer). Инструмент:
# один запрос, отправка и чтение ВПЕРЕМЕШКУ, счёт HTTP-статусов в потоке.
# Норма = ровно один статус (отказа), тело ответа - причина отказа.

host = sys.argv[1]
port = int(sys.argv[2])
token = sys.argv[3]
body_len = int(sys.argv[4])
mode = sys.argv[5]  # raw | multipart

BOUNDARY = b"----aud05"
if mode == "raw":
    headers = (
        f"POST /api/update HTTP/1.1\r\n"
        f"Host: {host}\r\n"
        f"X-Auth-Token: {token}\r\n"
        f"Content-Type: application/octet-stream\r\n"
        f"X-File-Name: aud05.bin\r\n"
        f"Content-Length: {body_len}\r\n"
        f"Connection: close\r\n\r\n"
    ).encode()
    tail = b""
    send_len = body_len
else:
    file_len = body_len - 220
    head = (
        f"------aud05\r\n"
        f'Content-Disposition: form-data; name="firmware"; filename="aud05.bin"\r\n'
        f"Content-Type: application/octet-stream\r\n\r\n"
    ).encode()
    tail = b"\r\n------aud05--\r\n"
    total = len(head) + file_len + len(tail)
    headers = (
        f"POST /api/update HTTP/1.1\r\n"
        f"Host: {host}\r\n"
        f"X-Auth-Token: {token}\r\n"
        f"Content-Type: multipart/form-data; boundary=----aud05\r\n"
        f"Content-Length: {total}\r\n"
        f"Connection: close\r\n\r\n"
    ).encode() + head
    send_len = file_len

s = socket.create_connection((host, port), timeout=30)
s.settimeout(2.0)
s.sendall(headers)

chunk = b"\xA5" * 8192
sent = 0
resp = b""
send_done = False
t0 = time.time()
while time.time() - t0 < 25:
    progressed = False
    if not send_done and sent < send_len:
        n = min(len(chunk), send_len - sent)
        try:
            s.sendall(chunk[:n])
            sent += n
            progressed = True
        except OSError as e:
            print(f"send aborted after {sent}/{send_len} bytes: {e}")
            send_done = True
            progressed = True
    if send_done and sent >= send_len and tail:
        try:
            s.sendall(tail)
        # aislop-ignore-next-line ai-slop/swallowed-exception -- хвост ответа пир мог уже закрыть; итог пробы определяет recv-цикл ниже
        except OSError:
            pass
        tail = b""
    if sent >= send_len:
        send_done = True
    try:
        data = s.recv(4096)
        if not data:
            print("EOF from server")
            break
        resp += data
        progressed = True
    except socket.timeout:
        if send_done:
            print("recv timeout after send complete")
            break
    except OSError as e:
        print(f"recv aborted after {len(resp)} bytes: {e}")
        break
    if not progressed:
        time.sleep(0.01)
try:
    s.close()
# aislop-ignore-next-line ai-slop/swallowed-exception -- закрытие уже мёртвого сокета на выходе пробы
except OSError:
    pass

print(f"sent={sent}/{send_len} received={len(resp)} bytes")
print("---- raw response ----")
print(resp.decode("utf-8", "replace"))
print("---- counts ----")
n_status = resp.count(b"HTTP/1.")
print("HTTP status lines:", n_status)
print("VERDICT:", "PASS (exactly one response)" if n_status == 1 else
      ("FAIL (no response)" if n_status == 0 else "FAIL (double response)"))
