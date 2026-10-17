#!/usr/bin/env python3
"""Watch MQTT event topic + HA event entity for a thermostat.

Usage:
  python tools/watch_ha_events.py --token <HA_TOKEN> --device th_84cca85f [--seconds 120]

Prints every MQTT message on th/<dev>/event and every HA state change of
event.<friendly> matching the device, as it happens.
"""
import argparse
import json
import sys
import threading
import time
import warnings

import paho.mqtt.client as mqtt
import websocket

warnings.filterwarnings('ignore', category=DeprecationWarning)


def mqtt_watch(host, port, user, password, topic, stop):
    def on_message(client, userdata, msg):
        ts = time.strftime('%H:%M:%S')
        payload = msg.payload.decode('utf-8', 'replace')
        print(f'[{ts}] MQTT {msg.topic} {payload}', flush=True)

    client = mqtt.Client(client_id='th_evwatch', protocol=mqtt.MQTTv311)
    if user:
        client.username_pw_set(user, password)
    client.on_message = on_message
    client.connect(host, port, keepalive=15)
    client.subscribe(topic, 0)
    client.loop_start()
    while not stop.is_set():
        time.sleep(0.2)
    client.loop_stop()
    client.disconnect()


def ha_watch(host, port, token, entity_hint, stop):
    url = f'ws://{host}:{port}/api/websocket'
    ws = websocket.create_connection(url, timeout=30)
    try:
        first = json.loads(ws.recv())
        if first.get('type') != 'auth_required':
            print(f'HA WS unexpected: {first}', file=sys.stderr)
            return
        ws.send(json.dumps({'type': 'auth', 'access_token': token}))
        auth = json.loads(ws.recv())
        if auth.get('type') != 'auth_ok':
            print(f'HA WS AUTH FAIL: {auth}', file=sys.stderr)
            return
        ws.send(json.dumps({'id': 1, 'type': 'subscribe_events',
                            'event_type': 'state_changed'}))
        while not stop.is_set():
            ws.settimeout(1.0)
            try:
                raw = ws.recv()
            except (websocket.WebSocketTimeoutException, TimeoutError):
                continue
            except Exception:
                break
            msg = json.loads(raw)
            if msg.get('type') != 'event':
                continue
            data = msg.get('data', {})
            eid = data.get('entity_id', '')
            if entity_hint not in eid:
                continue
            new = data.get('new_state') or {}
            old = data.get('old_state') or {}
            ts = time.strftime('%H:%M:%S')
            attrs = new.get('attributes') or {}
            ev_type = attrs.get('event_type')
            when = attrs.get('fired_at')
            extra = f' event_type={ev_type} fired_at={when}' if ev_type else ''
            print(f'[{ts}] HA  {eid}: {old.get("state")} -> {new.get("state")}{extra}',
                  flush=True)
    finally:
        ws.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--host', default='192.0.2.224')
    ap.add_argument('--port', type=int, default=80)
    ap.add_argument('--mqtt-port', type=int, default=1883)
    ap.add_argument('--token', required=True)
    ap.add_argument('--device', default='th_84cca85f')
    ap.add_argument('--mqtt-user', default='mqtt')
    ap.add_argument('--mqtt-pass', default='')
    ap.add_argument('--seconds', type=float, default=120.0)
    ap.add_argument('--entity', default='event.thermostat_event')
    args = ap.parse_args()

    stop = threading.Event()
    t1 = threading.Thread(target=mqtt_watch, daemon=True,
                          args=(args.host, args.mqtt_port, args.mqtt_user,
                                args.mqtt_pass, f'th/{args.device}/event', stop))
    t2 = threading.Thread(target=ha_watch, daemon=True,
                          args=(args.host, args.port, args.token,
                                args.entity, stop))
    t1.start()
    t2.start()
    print(f'watching MQTT th/{args.device}/event + HA {args.entity} '
          f'for {args.seconds:g}s ...', flush=True)
    time.sleep(args.seconds)
    stop.set()
    print('done', flush=True)


if __name__ == '__main__':
    sys.exit(main())
