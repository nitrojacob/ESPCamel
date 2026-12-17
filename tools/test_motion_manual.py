#!/usr/bin/env python3
"""Interactive keyboard WebSocket client for /motion endpoint.

Requires: websocket-client (pip install websocket-client)

Usage: python3 test_motion_manual.py <host> [port]

Controls:
  Up Arrow    : Send forward command at current speed and steering value
  Down Arrow  : Send stop command
  Left Arrow  : Decrement steering value by 10 (min -90)
  Right Arrow : Increment steering value by 10 (max +90)
  + / =       : Increase speed by 10 (max 100)
  -           : Decrease speed by 10 (min 0)
  q           : Send stop and quit
"""
import curses
import json
import sys
from websocket import create_connection


def clamp(val, lo, hi):
    return max(lo, min(hi, val))


def send_cmd(ws, payload_dict):
    payload = json.dumps(payload_dict)
    ws.send(payload)
    try:
        resp = ws.recv()
    except Exception as exc:
        resp = f"<recv error: {exc}>"
    return payload, resp


def draw_ui(stdscr, uri, speed, value, moving, last_tx, last_rx):
    stdscr.erase()
    stdscr.addstr(0, 0, f"ESPCamel Manual Motion Control ({uri})")
    stdscr.addstr(2, 0, "Controls:")
    stdscr.addstr(3, 2, "Up / Down    : Forward / Stop")
    stdscr.addstr(4, 2, "Left / Right : Value -10 / +10  (-90 .. +90)")
    stdscr.addstr(5, 2, "+ / -        : Speed +10 / -10  (0 .. 100)")
    stdscr.addstr(6, 2, "q            : Stop and quit")
    state = "FORWARD" if moving else "STOPPED"
    stdscr.addstr(8, 0, f"State : {state}")
    stdscr.addstr(9, 0, f"Speed : {speed}   Value : {value:+d}")
    stdscr.addstr(11, 0, f"Last -> {last_tx}")
    stdscr.addstr(12, 0, f"Last <- {last_rx}")
    stdscr.refresh()


def run(stdscr, ws, uri):
    curses.curs_set(0)
    stdscr.keypad(True)

    speed = 50
    value = 0
    moving = False
    last_tx = "(none)"
    last_rx = "(none)"

    draw_ui(stdscr, uri, speed, value, moving, last_tx, last_rx)

    while True:
        key = stdscr.getch()
        send_forward = False

        if key in (ord("q"), ord("Q")):
            if moving:
                last_tx, last_rx = send_cmd(ws, {"cmd": "stop", "time_ms": 0})
            break
        elif key == curses.KEY_UP:
            moving = True
            send_forward = True
        elif key == curses.KEY_DOWN:
            moving = False
            last_tx, last_rx = send_cmd(ws, {"cmd": "stop", "time_ms": 0})
        elif key == curses.KEY_LEFT:
            value = clamp(value - 10, -90, 90)
            if moving:
                send_forward = True
        elif key == curses.KEY_RIGHT:
            value = clamp(value + 10, -90, 90)
            if moving:
                send_forward = True
        elif key in (ord("+"), ord("=")):
            speed = clamp(speed + 10, 0, 100)
            if moving:
                send_forward = True
        elif key in (ord("-"), ord("_")):
            speed = clamp(speed - 10, 0, 100)
            if moving:
                send_forward = True

        if send_forward:
            last_tx, last_rx = send_cmd(
                ws, {"cmd": "forward", "value": value, "speed": speed, "time_ms": 0}
            )

        draw_ui(stdscr, uri, speed, value, moving, last_tx, last_rx)


def main():
    if len(sys.argv) < 2:
        print("Usage: test_motion_manual.py <host> [port]")
        sys.exit(1)

    host = sys.argv[1]
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 9000
    uri = f"ws://{host}:{port}/motion"
    print("Connecting to", uri)
    ws = create_connection(uri, timeout=2.0)
    try:
        curses.wrapper(run, ws, uri)
    finally:
        try:
            ws.send(json.dumps({"cmd": "stop", "time_ms": 0}))
        except Exception:
            pass
        ws.close()


if __name__ == "__main__":
    main()
