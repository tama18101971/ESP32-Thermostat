#!/usr/bin/env python3
"""MQTT probe for thermostat / Home Assistant verification.

Modes:
  subscribe (default): connect, subscribe to --sub, print messages for --seconds.
  publish (--pub given): connect, publish --msg, exit.

Output: one line per message "<topic> <payload>" (payload decoded utf-8).

Exit codes: 0 ok, 2 CONNACK refused (auth), 3 connect failed (no broker).

Usage:
  python tools/mqtt_probe.py --sub 'th/#' --seconds 6
  python tools/mqtt_probe.py --user u --pass p --sub 'homeassistant/#' --count 5
  python tools/mqtt_probe.py --pub 'th/<id>/setpoint/set' --msg '{"value":21.5}'
"""
import argparse
import sys
import time
import warnings

import paho.mqtt.client as mqtt

warnings.filterwarnings('ignore', category=DeprecationWarning)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--host', default='192.0.2.224')
    ap.add_argument('--port', type=int, default=1883)
    ap.add_argument('--user', default='')
    ap.add_argument('--pass', dest='password', default='')
    ap.add_argument('--sub', default='#')
    ap.add_argument('--seconds', type=float, default=5.0)
    ap.add_argument('--pub', default='')
    ap.add_argument('--msg', default='')
    ap.add_argument('--retain', action='store_true')
    ap.add_argument('--clear', action='store_true',
                    help='with --pub: publish an EMPTY retained message (clears retained)')
    ap.add_argument('--qos', type=int, default=0)
    ap.add_argument('--count', type=int, default=0, help='stop after N messages (0 = time)')
    ap.add_argument('--client-id', default='th_probe')
    args = ap.parse_args()

    state = {'n': 0, 'rc': None}

    def on_connect(client, userdata, flags, rc):
        state['rc'] = rc
        if rc == 0 and not args.pub:
            client.subscribe(args.sub, args.qos)

    def on_message(client, userdata, msg):
        state['n'] += 1
        payload = msg.payload.decode('utf-8', 'replace')
        print(f"{msg.topic} {payload}", flush=True)
        if args.count and state['n'] >= args.count:
            client.disconnect()

    client = mqtt.Client(client_id=args.client_id, protocol=mqtt.MQTTv311)
    if args.user:
        client.username_pw_set(args.user, args.password)
    client.on_connect = on_connect
    client.on_message = on_message

    try:
        client.connect(args.host, args.port, keepalive=15)
    except Exception as exc:  # noqa: BLE001
        print(f"CONNECT-FAIL {exc}", file=sys.stderr)
        return 3

    client.loop_start()
    t0 = time.time()

    if args.pub:
        while state['rc'] is None and time.time() - t0 < 5:
            time.sleep(0.05)
        if state['rc'] not in (0, None):
            print(f"CONNACK rc={state['rc']}", file=sys.stderr)
            client.loop_stop()
            return 2
        info = client.publish(args.pub, '' if args.clear else args.msg,
                              qos=args.qos, retain=args.retain or args.clear)
        info.wait_for_publish(timeout=5)
        print(f"PUBLISHED {args.pub} rc={info.rc}")
        client.loop_stop()
        client.disconnect()
        return 0

    while time.time() - t0 < args.seconds and not (args.count and state['n'] >= args.count):
        time.sleep(0.05)
    client.loop_stop()
    client.disconnect()

    if state['rc'] not in (0, None):
        print(f"CONNACK rc={state['rc']}", file=sys.stderr)
        return 2
    print(f"--- {state['n']} message(s) in {args.seconds:g}s ---", file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main())
