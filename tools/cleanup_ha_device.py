#!/usr/bin/env python3
"""One-shot cleanup of a thermostat from Mosquitto + Home Assistant.

Clears retained MQTT discovery/state topics for the given device id, then
removes the device and its entities from HA registries (MQTT discovery
usually auto-removes entities when configs vanish; registry steps are
a safety net).

Usage:
  python tools/cleanup_ha_device.py --device th_3c0f02a3 --token <HA_TOKEN> \
      --mqtt-user mqtt --mqtt-pass <PASS>
"""
import argparse
import json
import sys
import time
import warnings

import paho.mqtt.client as mqtt
import websocket

warnings.filterwarnings('ignore', category=DeprecationWarning)

DISCOVERY_PREFIX = 'homeassistant'


def mqtt_clear_topics(host, port, user, password, topics, client_id='th_cleanup'):
    if not topics:
        print('mqtt: no topics to clear')
        return 0
    client = mqtt.Client(client_id=client_id, protocol=mqtt.MQTTv311)
    if user:
        client.username_pw_set(user, password)
    rc_state = {'rc': None}

    def on_connect(c, u, f, rc):
        rc_state['rc'] = rc

    client.on_connect = on_connect
    client.connect(host, port, keepalive=15)
    client.loop_start()
    t0 = time.time()
    while rc_state['rc'] is None and time.time() - t0 < 5:
        time.sleep(0.05)
    if rc_state['rc'] != 0:
        print(f'mqtt: CONNACK rc={rc_state["rc"]}', file=sys.stderr)
        client.loop_stop()
        return 2
    ok = 0
    for topic in topics:
        info = client.publish(topic, '', qos=1, retain=True)
        info.wait_for_publish(timeout=5)
        if info.rc == 0:
            ok += 1
            print(f'mqtt: cleared {topic}')
        else:
            print(f'mqtt: FAIL rc={info.rc} {topic}', file=sys.stderr)
    client.loop_stop()
    client.disconnect()
    print(f'mqtt: {ok}/{len(topics)} retained cleared')
    return 0 if ok == len(topics) else 1


def mqtt_list_retained(host, port, user, password, sub_filter, client_id='th_cleanup_list'):
    found = []
    client = mqtt.Client(client_id=client_id, protocol=mqtt.MQTTv311)
    if user:
        client.username_pw_set(user, password)
    state = {'rc': None, 'n': 0}

    def on_connect(c, u, f, rc):
        state['rc'] = rc
        if rc == 0:
            c.subscribe(sub_filter, 0)

    def on_message(c, u, msg):
        state['n'] += 1
        found.append(msg.topic)

    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(host, port, keepalive=15)
    client.loop_start()
    t0 = time.time()
    while time.time() - t0 < 4:
        time.sleep(0.05)
    client.loop_stop()
    client.disconnect()
    if state['rc'] not in (0, None):
        print(f'mqtt: list CONNACK rc={state["rc"]}', file=sys.stderr)
    return found


def ha_ws(host, port, token, commands, timeout=15.0):
    """Send multiple commands over one WS connection; return list of results."""
    url = f'ws://{host}:{port}/api/websocket'
    ws = websocket.create_connection(url, timeout=timeout)
    results = []
    try:
        first = json.loads(ws.recv())
        if first.get('type') != 'auth_required':
            raise RuntimeError(f'unexpected handshake: {first}')
        ws.send(json.dumps({'type': 'auth', 'access_token': token}))
        auth = json.loads(ws.recv())
        if auth.get('type') != 'auth_ok':
            raise RuntimeError(f'AUTH FAIL: {auth}')
        for i, cmd in enumerate(commands, start=1):
            cmd = dict(cmd)
            cmd['id'] = i
            ws.send(json.dumps(cmd))
            deadline = time.time() + timeout
            while time.time() < deadline:
                msg = json.loads(ws.recv())
                if msg.get('id') == i:
                    results.append(msg)
                    break
            else:
                results.append({'id': i, 'success': False, 'error': 'timeout'})
    finally:
        ws.close()
    return results


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--host', default='192.0.2.224')
    ap.add_argument('--port', type=int, default=80)
    ap.add_argument('--mqtt-port', type=int, default=1883)
    ap.add_argument('--token', required=True)
    ap.add_argument('--device', required=True, help='device id, e.g. th_3c0f02a3')
    ap.add_argument('--mqtt-user', default='mqtt')
    ap.add_argument('--mqtt-pass', default='')
    ap.add_argument('--skip-mqtt', action='store_true')
    ap.add_argument('--skip-ha', action='store_true')
    args = ap.parse_args()

    dev_id = args.device
    chip = dev_id[3:] if dev_id.startswith('th_') else dev_id

    if not args.skip_mqtt:
        print('== MQTT: listing retained ==')
        disc = mqtt_list_retained(args.host, args.mqtt_port, args.mqtt_user,
                                  args.mqtt_pass,
                                  f'{DISCOVERY_PREFIX}/+/+/config')
        disc = sorted({t for t in disc if f'{dev_id}_' in t})
        state = mqtt_list_retained(args.host, args.mqtt_port, args.mqtt_user,
                                   args.mqtt_pass, f'th/{dev_id}/#')
        state = sorted(set(state))
        print(f'discovery topics: {len(disc)}, state topics: {len(state)}')
        for t in disc + state:
            print(f'  {t}')
        print('== MQTT: clearing retained ==')
        rc = mqtt_clear_topics(args.host, args.mqtt_port, args.mqtt_user,
                               args.mqtt_pass, disc + state)
        if rc:
            return rc

    if not args.skip_ha:
        print('== HA: resolving device/entities ==')
        # find device by entity unique_ids via entity_registry/list
        res = ha_ws(args.host, args.port, args.token,
                    [{'type': 'config/entity_registry/list'}])
        msg = res[0]
        if not msg.get('success'):
            print(f'entity_registry/list ERROR: {msg.get("error")}', file=sys.stderr)
            return 5
        entities = [e for e in msg['result']
                    if dev_id in (e.get('unique_id') or '')
                    or chip in (e.get('entity_id') or '')]
        device_ids = sorted({e['device_id'] for e in entities if e.get('device_id')})
        print(f'entities: {len(entities)}, devices: {device_ids}')
        for e in entities:
            print(f'  {e["entity_id"]} (uid={e.get("unique_id")})')

        print('== HA: removing device(s) ==')
        cmds = [{'type': 'config/device_registry/remove', 'device_id': d}
                for d in device_ids]
        # device removal deletes its entities; follow-up removes are for leftovers
        cmds += [{'type': 'config/entity_registry/remove', 'entity_id': e['entity_id']}
                 for e in entities]
        res = ha_ws(args.host, args.port, args.token, cmds)
        for cmd, msg in zip(cmds, res):
            ok = msg.get('success')
            err = msg.get('error')
            print(f'  {"OK" if ok else "FAIL"} {cmd} {err if err else ""}')
        fails = [m for m in res if not m.get('success')]
        # entity_registry/remove after device removal often fails with unknown entity - fine
        real_fails = [m for m in fails if 'unknown' not in str(m.get('error', '')).lower()
                      and 'not found' not in str(m.get('error', '')).lower()]
        print(f'HA: {len(res) - len(fails)} ok, {len(fails)} fail (of which benign: {len(fails) - len(real_fails)})')
        if real_fails:
            for m in real_fails:
                print(f'  REAL FAIL: {m}', file=sys.stderr)
            return 6

    print('DONE')
    return 0


if __name__ == '__main__':
    sys.exit(main())
