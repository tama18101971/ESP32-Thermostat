"""Проверка NTP-серверов: разрешение имени и реальный ответ по UDP/123.

Проверяется то, что важно для ESP8266, а не «есть ли такой сервер в
интернете»:

  1. разрешается ли имя — ESP сам вызывает DNS, и неразрешимое имя
     бесполезно сколько угодно раз;
  2. отвечает ли UDP/123 — configTime() молчит при отсутствии ответа,
     поэтому «молчащий» сервер занимает слот и время на него тратится;
  3. КАКОЕ время вернул сервер и с каким уровнем доверия — сервер со
     stratum 15 или со сдвигом на час хуже отсутствующего, поэтому
     сравнение с локальным временем обязательно.

Запуск: python tools/ntp_probe.py [host ...]
"""
import datetime
import socket
import struct
import sys
import time

DEFAULT = [
    '192.168.1.1',
    'openwrt.pool.ntp.org',
    'nl.pool.ntp.org',
    'pool.ntp.org',
    'pool.ntp.org.ru',
    'ntp.aliyun.com',
    'time.google.com',
]


def query(host, timeout=4.0):
    """Один NTP-запрос. Возвращает словарь с результатом."""
    out = {'host': host}

    # 1) DNS
    try:
        ip = socket.gethostbyname(host)
        out['ip'] = ip
    except socket.gaierror as e:
        out['error'] = 'DNS: %s' % e
        return out

    # 2) Запрос. Поле LI=0, VN=4, Mode=3 (клиент), остальное нули.
    pkt = b'\x23' + 47 * b'\x00'
    addr = (ip if ip.count('.') == 3 else host, 123)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(timeout)
    t0 = time.time()
    try:
        s.sendto(pkt, addr)
        data, peer = s.recvfrom(512)
    except socket.timeout:
        out['error'] = 'UDP/123: таймаут %d с' % timeout
        return out
    except OSError as e:
        out['error'] = 'UDP/123: %s' % e
        return out
    finally:
        s.close()

    out['rtt_ms'] = round((time.time() - t0) * 1000, 1)
    if len(data) < 48:
        out['error'] = 'короткий ответ (%d байт)' % len(data)
        return out

    li = (data[0] >> 6) & 3
    out['leap'] = li
    out['stratum'] = data[1]
    out['mode'] = data[0] & 7

    sec = struct.unpack('!I', data[40:44])[0]
    # Метка времени в NTP отсчитывается от 1900 года, а не от 1970.
    # Без этой поправки любая дата смещается ровно на 2208988800 секунд —
    # то есть на 68 лет, и проверка «расхождения» превращается в абсурд.
    sec -= 2208988800
    if sec == 0:
        out['error'] = 'сервер вернул нулевую метку'
        return out
    out['epoch'] = sec

    srv = datetime.datetime.fromtimestamp(sec, datetime.UTC)
    now = datetime.datetime.now(datetime.UTC).replace(microsecond=0)
    # Разница с локальным временем ПК. Сравнивается именно с ПК: он и есть
    # здесь эталон, а не сам ESP, у которого часы идут от RTC.
    out['skew_s'] = int((srv - now).total_seconds())
    out['utc'] = srv.strftime('%Y-%m-%d %H:%M:%S')
    return out


def main():
    hosts = sys.argv[1:] or DEFAULT
    print('%-26s %-15s %-9s %-5s %-8s %-9s %s' %
          ('СЕРВЕР', 'IP', 'RTT мс', 'STR', 'ВРЕМЯ UTC', 'РАСХОЖД', 'ИТОГ'))
    ok = []
    for h in hosts:
        r = query(h)
        if 'error' in r:
            print('%-26s %-15s %-9s %-5s %-8s %-9s %s' %
                  (r['host'], r.get('ip', '-'), '-', '-', '-', '-',
                   'НЕ РАБОТАЕТ — ' + r['error']))
            continue
        # Итог учитывает не только ответ, но и полезность: stratum 15 — это
        # «я не синхронизирован», и такой сервер для нас бесполезен.
        good = (r['leap'] == 0 and 1 <= r['stratum'] <= 14
                and abs(r['skew_s']) <= 5 and r['mode'] == 4)
        verdict = 'РАБОТАЕТ' if good else 'ОТВЕТ, НЕПРИГОДЕН'
        if good:
            ok.append(r['host'])
        print('%-26s %-15s %-9s %-5s %-8s %-9s %s' %
              (r['host'], r.get('ip', '-'), r.get('rtt_ms', '-'),
               r.get('stratum', '-'), r.get('utc', '-')[11:19],
               ('%+ds' % r['skew_s']) if 'skew_s' in r else '-', verdict))
    print('\nпригодны: %s' % (', '.join(ok) if ok else 'ни один'))


if __name__ == '__main__':
    main()