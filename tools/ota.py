#!/usr/bin/env python3
"""
Simple OTA helper script for ESPCamel.

- Serves a firmware file over HTTPS (SimpleHTTPRequestHandler + ssl).
- Connects to the device /ota websocket endpoint, sends:
  {"cmd":"ota","url":"https://<server-host>:<port>/<firmware-filename>"}
- Waits for HTTPS transfer completion and device OTA status ("success"/"failed").

Dependencies:
  pip install websocket-client

Usage example:
  python3 tools/ota.py 192.168.1.42 build/ESPCamel.bin

The script will:
- Use ota_certs/cert.pem and ota_certs/key.pem by default (or generate if missing)
- Start an HTTPS server serving the firmware file's directory
- Send the OTA JSON command to ws://<device>:<port>/ota and report completion
"""

import argparse
import functools
import http.server
import json
import os
import shutil
import socket
import ssl
import subprocess
import sys
import threading
import time

try:
    import websocket
except Exception:
    print("Missing dependency 'websocket-client'. Install with: pip install websocket-client")
    sys.exit(1)

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

from read_version import fetch_version, format_version

REPO_ROOT = os.path.dirname(SCRIPT_DIR)
DEFAULT_CERT = os.path.join(REPO_ROOT, "ota_certs", "cert.pem")
DEFAULT_KEY = os.path.join(REPO_ROOT, "ota_certs", "key.pem")


def gen_self_signed(certfile: str, keyfile: str, subj: str = "/CN=localhost") -> bool:
    """Generate a self-signed certificate using openssl if available."""
    if not shutil.which("openssl"):
        print("openssl not found in PATH; cannot generate self-signed cert")
        return False
    os.makedirs(os.path.dirname(os.path.abspath(certfile)), exist_ok=True)
    os.makedirs(os.path.dirname(os.path.abspath(keyfile)), exist_ok=True)
    cmd = [
        "openssl",
        "req",
        "-x509",
        "-nodes",
        "-newkey",
        "rsa:2048",
        "-keyout",
        keyfile,
        "-out",
        certfile,
        "-days",
        "365",
        "-subj",
        subj,
    ]
    try:
        subprocess.check_call(cmd)
        return True
    except subprocess.CalledProcessError:
        return False


class ReusableHTTPServer(http.server.HTTPServer):
    allow_reuse_address = True


class OtaHttpHandler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, directory=None, on_transfer_complete=None, **kwargs):
        self._on_transfer_complete = on_transfer_complete
        super().__init__(*args, directory=directory, **kwargs)

    def log_message(self, format, *args):
        pass

    def copyfile(self, source, outputfile):
        super().copyfile(source, outputfile)
        outputfile.flush()
        if self._on_transfer_complete:
            self._on_transfer_complete(self.path)


def start_https_server(
    directory: str,
    host: str,
    port: int,
    certfile: str,
    keyfile: str,
    on_transfer_complete=None,
):
    certfile = os.path.abspath(certfile)
    keyfile = os.path.abspath(keyfile)
    directory = os.path.abspath(directory)

    handler = functools.partial(
        OtaHttpHandler,
        directory=directory,
        on_transfer_complete=on_transfer_complete,
    )
    httpd = ReusableHTTPServer((host, port), handler)

    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(certfile=certfile, keyfile=keyfile)
    httpd.socket = context.wrap_socket(httpd.socket, server_side=True)

    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    return httpd, thread


def parse_status_msg(raw: str):
    try:
        data = json.loads(raw)
        if isinstance(data, dict):
            return data.get("status"), data.get("message", ""), data.get("err")
    except Exception:
        pass
    return None, raw, None


def run_ws_ota(
    device_host: str,
    device_port: int,
    firmware_url: str,
    path: str,
    timeout: int,
    transfer_done: threading.Event,
) -> bool:
    ws_url = f"ws://{device_host}:{device_port}{path}"
    print(f"Connecting to device websocket: {ws_url}")
    try:
        ws = websocket.create_connection(ws_url, timeout=10)
    except Exception as e:
        print(f"Failed to connect to websocket {ws_url}: {e}")
        return False

    payload = {"cmd": "ota", "url": firmware_url}
    payload_str = json.dumps(payload)
    print(f"Sending OTA command: {payload_str}")
    try:
        ws.send(payload_str)
        deadline = time.monotonic() + timeout
        ws.settimeout(1.0)
        while time.monotonic() < deadline:
            try:
                resp = ws.recv()
            except websocket.WebSocketTimeoutException:
                continue
            except websocket.WebSocketConnectionClosedException:
                if transfer_done.is_set():
                    print("Device closed OTA websocket after firmware transfer (device is likely rebooting).")
                    return True
                print("Device closed OTA websocket unexpectedly before completion.")
                return False

            status, msg, err = parse_status_msg(resp)
            print(f"Device response: {resp}")
            if status == "success":
                print(f"OTA completed successfully: {msg}")
                return True
            if status in ("failed", "error"):
                err_suffix = f" (err={err})" if err is not None else ""
                print(f"OTA failed: {msg}{err_suffix}")
                return False

        print(f"Timed out after {timeout}s waiting for OTA completion.")
        return False
    except Exception as e:
        print(f"WebSocket OTA error: {e}")
        return False
    finally:
        try:
            ws.close()
        except Exception:
            pass


def find_local_ip(target_ip: str) -> str:
    """Return the local IP address that would be used to reach target_ip."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((target_ip, 80))
        local_ip = s.getsockname()[0]
    except Exception:
        local_ip = "127.0.0.1"
    finally:
        s.close()
    return local_ip


def wait_for_version(
    device_host: str,
    device_port: int,
    path: str,
    timeout: int,
    initial_delay: float = 2.0,
) -> dict | None:
    """Poll the /ota WebSocket after reboot until firmware version responds or timeout expires."""
    time.sleep(initial_delay)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            return fetch_version(device_host, device_port, path=path, timeout=2.0)
        except Exception:
            time.sleep(1.0)
    return None


def main():
    parser = argparse.ArgumentParser(description="Serve firmware over HTTPS and trigger OTA via websocket")
    parser.add_argument("device", help="Device IP address to contact (websocket)")
    parser.add_argument("file", help="Firmware file to serve (path)")
    parser.add_argument("--serve-host", default="0.0.0.0", help="Host to bind HTTPS server to")
    parser.add_argument("--serve-port", type=int, default=8443, help="HTTPS server port")
    parser.add_argument("--cert", default=DEFAULT_CERT, help="TLS cert file (PEM)")
    parser.add_argument("--key", default=DEFAULT_KEY, help="TLS key file (PEM)")
    parser.add_argument("--device-port", type=int, default=9000, help="Device websocket port (default 9000)")
    parser.add_argument("--path", default="/ota", help="Websocket path on device (default /ota)")
    parser.add_argument("--url-path", default=None, help="Optional path on server to serve file at (defaults to filename in server root)")
    parser.add_argument("--wait", type=int, default=1, help="Seconds to wait for server startup before sending OTA command")
    parser.add_argument("--timeout", type=int, default=120, help="Seconds to wait for OTA completion (default 120)")
    parser.add_argument("--reboot-timeout", type=int, default=45, help="Seconds to wait for post-OTA reboot version check (default 45)")

    args = parser.parse_args()

    firmware_path = os.path.abspath(args.file)
    if not os.path.isfile(firmware_path):
        print(f"Firmware file not found: {firmware_path}")
        sys.exit(1)

    serve_dir = os.path.dirname(firmware_path) or "."
    firmware_name = os.path.basename(firmware_path)

    certfile = os.path.abspath(args.cert)
    keyfile = os.path.abspath(args.key)

    if not os.path.isfile(certfile) or not os.path.isfile(keyfile):
        print(f"Cert or key not found (cert={certfile}, key={keyfile}).")
        do_gen = input("Generate a self-signed cert/key using openssl now? [y/N]: ")
        if do_gen.lower() == "y":
            subj = input("Certificate subject (default '/CN=localhost'): ") or "/CN=localhost"
            if not gen_self_signed(certfile, keyfile, subj=subj):
                sys.exit(1)
            print(f"Generated cert {certfile} and key {keyfile}")
        else:
            print("Aborting. Provide TLS cert/key or allow script to generate one.")
            sys.exit(1)

    try:
        before_info = fetch_version(args.device, args.device_port, path=args.path, timeout=5.0)
        print(f"Version before OTA: {format_version(before_info)}")
    except Exception as e:
        before_info = None
        print(f"Version before OTA: unavailable ({e})")

    transfer_done = threading.Event()

    def on_transfer_complete(req_path: str):
        if not transfer_done.is_set():
            transfer_done.set()
            print(f"Firmware transfer completed ({req_path}); waiting for device flash/verify...")

    print(f"Serving {firmware_name} from {serve_dir} on https://{args.serve_host}:{args.serve_port}/")
    httpd, _ = start_https_server(
        serve_dir,
        args.serve_host,
        args.serve_port,
        certfile,
        keyfile,
        on_transfer_complete=on_transfer_complete,
    )

    local_ip = find_local_ip(args.device)
    host_for_url = local_ip if args.serve_host == "0.0.0.0" else args.serve_host

    if args.url_path:
        firmware_url = f"https://{host_for_url}:{args.serve_port}/{args.url_path.lstrip('/')}"
    else:
        firmware_url = f"https://{host_for_url}:{args.serve_port}/{firmware_name}"

    print(f"Firmware URL: {firmware_url}")

    print(f"Waiting {args.wait}s for server to start...")
    time.sleep(args.wait)

    ok = False
    try:
        ok = run_ws_ota(
            args.device,
            args.device_port,
            firmware_url,
            path=args.path,
            timeout=args.timeout,
            transfer_done=transfer_done,
        )
    except KeyboardInterrupt:
        print("\nInterrupted by user.")
    finally:
        print("Shutting down HTTPS server...")
        httpd.shutdown()
        httpd.server_close()

    if ok:
        print(f"Waiting up to {args.reboot_timeout}s for device reboot to read updated version...")
        after_info = wait_for_version(
            args.device,
            args.device_port,
            path=args.path,
            timeout=args.reboot_timeout,
        )
        if after_info is not None:
            print(f"Version after OTA:  {format_version(after_info)}")
        else:
            print("Version after OTA:  unavailable (timed out waiting for device reboot)")

    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
