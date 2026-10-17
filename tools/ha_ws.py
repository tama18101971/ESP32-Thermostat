#!/usr/bin/env python3
"""Minimal Home Assistant WebSocket API helper.

Connects to ws://<host>/api/websocket, authenticates with a long-lived token,
sends one JSON command and prints the result.

Usage:
  python tools/ha_ws.py --token <TOKEN> --cmd '{"type":"hassio/addons"}'
  python tools/ha_ws.py --token <TOKEN> --cmd-file cmd.json
"""
import argparse
import json
import sys
import time

import websocket


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--host', default='192.0.2.224')
    ap.add_argument('--port', type=int, default=80)
    ap.add_argument('--token', required=True)
    ap.add_argument('--cmd', default='')
    ap.add_argument('--cmd-file', default='')
    ap.add_argument('--timeout', type=float, default=15.0)
    args = ap.parse_args()

    if args.cmd_file:
        with open(args.cmd_file, 'r', encoding='utf-8') as fh:
            cmd = json.load(fh)
    elif args.cmd:
        cmd = json.loads(args.cmd)
    else:
        print('need --cmd or --cmd-file', file=sys.stderr)
        return 2

    url = f"ws://{args.host}:{args.port}/api/websocket"
    ws = websocket.create_connection(url, timeout=args.timeout)
    try:
        first = json.loads(ws.recv())
        if first.get('type') != 'auth_required':
            print(f"unexpected: {first}", file=sys.stderr)
            return 3
        ws.send(json.dumps({'type': 'auth', 'access_token': args.token}))
        auth = json.loads(ws.recv())
        if auth.get('type') != 'auth_ok':
            print(f"AUTH FAIL: {auth}", file=sys.stderr)
            return 4

        cmd = dict(cmd)
        cmd['id'] = 1
        ws.send(json.dumps(cmd))

        deadline = time.time() + args.timeout
        while time.time() < deadline:
            msg = json.loads(ws.recv())
            if msg.get('id') == 1:
                if not msg.get('success', True):
                    print(f"ERROR {msg.get('error')}", file=sys.stderr)
                print(json.dumps(msg.get('result', msg), ensure_ascii=False, indent=2))
                return 0 if msg.get('success', True) else 5
        print('timeout waiting for result', file=sys.stderr)
        return 6
    finally:
        ws.close()


if __name__ == '__main__':
    sys.exit(main())
