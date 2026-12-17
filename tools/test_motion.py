#!/usr/bin/env python3
"""Simple WebSocket test client for /motion endpoint.

Requires: websocket-client (pip install websocket-client)

Usage: python3 test_motion.py <host> [port]
"""
import sys
import time
import json
from websocket import create_connection


def main():
    if len(sys.argv) < 2:
        print("Usage: test_motion.py <host> [port]")
        return
    host = sys.argv[1]
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 9000
    uri = f"ws://{host}:{port}/motion"
    print("Connecting to", uri)
    ws = create_connection(uri)
    try:
        speed = 80
        # Examples now include optional 'speed' (0..100) to set base_percent
        examples = [
            {"cmd": "forward", "value": 0, "speed": 100, "time_ms": 0},
            {"cmd": "forward", "value": 0, "speed": speed, "time_ms": 0},
            {"cmd": "forward", "value": 30, "speed": speed, "time_ms": 0},
            {"cmd": "forward", "value": 0, "speed": speed, "time_ms": 0},
            {"cmd": "forward", "value": -30, "speed": speed, "time_ms": 0},
            {"cmd": "forward", "value": 0, "speed": speed, "time_ms": 0},
            {"cmd": "stop", "time_ms": 0},
        ]
        for ex in examples:
            payload = ex if isinstance(ex, str) else json.dumps(ex)
            print("->", payload)
            ws.send(payload)
            # wait for ack
            try:
                resp = ws.recv()
                print("<-", resp)
            except Exception as e:
                print("No response or recv error:", e)
            time.sleep(5)
    finally:
        ws.close()


if __name__ == '__main__':
    main()
