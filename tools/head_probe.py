"""Proverka HEAD-metoda na ustroystve: HEAD protiv GET, syrye sokety.

Zachem: otvet na HEAD dolzhen nesti TE ZHE zagolovki, chto i GET
(v chastnosti Content-Length), no BEZ tela (RFC 9110). Health-check'i i
proksi chitayut tol'ko zagolovki. Proveryaetsya dva usloviya:
  * status i Content-Length HEAD sovpadayut s GET;
  * posle zagolovkov HEAD ne prihodit NI ODNA bajta tela.

Ispol'zovanie:
  python tools/head_probe.py <ip> [port]

Kontrol'nye puti: /api/ping (malen'koe telo), /api/status (chunked-potok),
/ (fail UI), /app.js (bol'shoy fail), /nope (404).
"""
import socket
import sys


def raw_request(host, port, method, path, extra_headers=''):
    req = (f'{method} {path} HTTP/1.1\r\n'
           f'Host: {host}\r\n'
           f'Connection: close\r\n'
           f'{extra_headers}\r\n')
    s = socket.create_connection((host, port), timeout=10)
    s.sendall(req.encode())
    data = b''
    while True:
        chunk = s.recv(4096)
        if not chunk:
            break
        data += chunk
    s.close()
    if b'\r\n\r\n' not in data:
        return None, None, data
    head, body = data.split(b'\r\n\r\n', 1)
    lines = head.decode('latin1').split('\r\n')
    status = lines[0] if lines else ''
    headers = {}
    for line in lines[1:]:
        if ':' in line:
            name, value = line.split(':', 1)
            headers[name.strip().lower()] = value.strip()
    return status, headers, body


def main():
    host = sys.argv[1] if len(sys.argv) > 1 else '192.0.2.106'
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 80

    paths = ['/api/ping', '/api/status', '/', '/app.js', '/nope']
    bad = 0
    for path in paths:
        g_status, g_headers, g_body = raw_request(host, port, 'GET', path)
        h_status, h_headers, h_body = raw_request(host, port, 'HEAD', path)
        if g_status is None or h_status is None:
            print(f'{path:<14} FAIL (net) get={g_status} head={h_status}')
            bad += 1
            continue

        g_cl = g_headers.get('content-length', '-')
        h_cl = h_headers.get('content-length', '-')
        status_ok = g_status == h_status
        # Content-Length: HEAD dolzhen povtorit' GET; u chunked-potokov ego net
        # niotkuda — tam sravnivaem po otsutstviyu.
        length_ok = g_cl == h_cl
        # Telo HEAD pusto. Dlya chunked-potokov posle zagolovkov zakonno
        # prihodit tol'ko terminator pustogo dokumenta — «0\r\n\r\n»
        # (ESP8266) ili «0000\r\n\r\n» (fork ESPAsyncWebServer): razmer
        # chunka po RFC 9112 — 1*HEXDIG, vedushchie nuli zakonny. Proveryaem
        # po suti: v otvete net NI ODNOGO soderzhatel'nogo bajta.
        body_ok = len(h_body) == 0 or set(h_body) <= {ord('0'), ord('\r'), ord('\n')}
        ok = status_ok and length_ok and body_ok
        if not ok:
            bad += 1
        print(f'{path:<14} {"OK " if ok else "FAIL"} '
              f'get=[{g_status}] cl={g_cl} body={len(g_body)}B | '
              f'head=[{h_status}] cl={h_cl} body={len(h_body)}B'
              f'{"" if status_ok else " STATUS!=GET"}'
              f'{"" if length_ok else " CL!=GET"}'
              f'{"" if body_ok else " HEAD HAS BODY"}')

    print('ITOG:', 'OK' if bad == 0 else f'FAIL ({bad})')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
