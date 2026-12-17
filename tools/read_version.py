#!/usr/bin/env python3
"""
Read the running ESPCamel firmware version over the /ota WebSocket endpoint.

Usage:
  python3 tools/read_version.py <device-ip> [--port 9000] [--path /ota]
"""

import argparse
import json
import sys

try:
    import websocket
except Exception:
    print("Missing dependency 'websocket-client'. Install with: pip install websocket-client")
    sys.exit(1)


def fetch_version(
    device_host: str,
    device_port: int = 9000,
    path: str = "/ota",
    timeout: float = 5.0,
) -> dict:
    """Connect to ws://<device>:<port><path> and query firmware version metadata."""
    ws_url = f"ws://{device_host}:{device_port}{path}"
    ws = websocket.create_connection(ws_url, timeout=timeout)
    try:
        ws.send(json.dumps({"cmd": "version"}))
        raw = ws.recv()
        data = json.loads(raw)
        if not isinstance(data, dict) or data.get("status") != "version":
            msg = data.get("message", raw) if isinstance(data, dict) else raw
            raise RuntimeError(f"Unexpected response: {msg}")
        return data
    finally:
        try:
            ws.close()
        except Exception:
            pass


def format_version(info: dict) -> str:
    """Format version response dictionary into a single readable line."""
    version = info.get("version", "unknown")
    project = info.get("project", "unknown")
    date = info.get("date", "")
    build_time = info.get("time", "")
    idf_ver = info.get("idf_ver", "")
    sha256 = info.get("sha256", "")
    built = " ".join(part for part in (date, build_time) if part) or "unknown"
    details = [f"project={project}", f"built={built}"]
    if idf_ver:
        details.append(f"idf={idf_ver}")
    if sha256:
        details.append(f"sha256={sha256}")
    return f"{version} ({', '.join(details)})"


def main():
    parser = argparse.ArgumentParser(description="Read firmware version from ESPCamel /ota WebSocket")
    parser.add_argument("device", help="Device IP address")
    parser.add_argument("--port", type=int, default=9000, help="Device WebSocket port (default 9000)")
    parser.add_argument("--path", default="/ota", help="WebSocket endpoint path (default /ota)")
    parser.add_argument("--timeout", type=float, default=5.0, help="WebSocket timeout in seconds (default 5)")
    parser.add_argument("--json", action="store_true", help="Print raw JSON response")

    args = parser.parse_args()

    try:
        info = fetch_version(args.device, args.port, path=args.path, timeout=args.timeout)
    except Exception as e:
        print(f"Failed to read firmware version from ws://{args.device}:{args.port}{args.path}: {e}", file=sys.stderr)
        sys.exit(1)

    if args.json:
        print(json.dumps(info))
    else:
        print(f"Firmware version: {format_version(info)}")


if __name__ == "__main__":
    main()
