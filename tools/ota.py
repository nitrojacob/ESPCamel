#!/usr/bin/env python3
"""
Simple OTA helper script for local testing.

- Serves a firmware file over HTTPS (SimpleHTTPRequestHandler + ssl).
- Sends a websocket JSON command to the device /motion endpoint to trigger OTA:
  {"cmd":"ota","url":"https://<server-host>:<port>/<firmware-filename>"}

Notes:
- The ESP code uses esp_https_ota which validates the server certificate by default.
  If you use a self-signed cert you'll need to either add the cert to the device
  trust store or pass the cert PEM to the device OTA code. For quick testing you
  can generate a self-signed cert (this script can do that for you) and then
  adjust the device code to use the cert (pass .cert_pem string to
  esp_http_client_config_t) so esp_https_ota trusts it.

Dependencies:
  pip install websocket-client

Usage example:
  python3 ota.py \
    --file build/ESPCamel.bin \
    --serve-host 0.0.0.0 --serve-port 8443 \
    --cert ota_certs/cert.pem --key ota_certs/key.pem \
    --device 192.168.1.42 --device-port 9000

The script will:
- Create the cert/key if not provided and openssl is available (self-signed)
- Start an HTTPS server serving the file's directory
- Send the websocket OTA JSON to ws://<device>:<port>/motion
"""

import argparse
import http.server
import json
import os
import ssl
import socket
import subprocess
import sys
import threading
import time
from urllib.parse import urljoin

try:
    import websocket
except Exception:
    print("Missing dependency 'websocket-client'. Install with: pip install websocket-client")
    sys.exit(1)


def gen_self_signed(certfile: str, keyfile: str, subj: str = "/CN=localhost") -> bool:
    """Generate a self-signed certificate using openssl if available."""
    if not shutil.which("openssl"):
        print("openssl not found in PATH; cannot generate self-signed cert")
        return False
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


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, format, *args):
        pass


def start_https_server(directory: str, host: str, port: int, certfile: str, keyfile: str):
    # ensure cert/key are absolute paths so changing cwd doesn't break loading
    certfile = os.path.abspath(certfile)
    keyfile = os.path.abspath(keyfile)

    handler = QuietHandler
    httpd = http.server.HTTPServer((host, port), handler)

    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    # avoid deprecated options; default context is fine for TLSv1.2+
    context.load_cert_chain(certfile=certfile, keyfile=keyfile)

    httpd.socket = context.wrap_socket(httpd.socket, server_side=True)

    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    return httpd, thread


def send_ws_ota_command(device_host: str, device_port: int, firmware_url: str, path: str = "/motion"):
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
        # read ack
        try:
            resp = ws.recv()
            print(f"Device response: {resp}")
        except websocket._exceptions.WebSocketTimeoutException:
            print("No immediate response from device (timeout)")
        ws.close()
        return True
    except Exception as e:
        print(f"Failed to send websocket message: {e}")
        return False


def find_local_ip(target_ip: str) -> str:
    """Return the local IP address that would be used to reach target_ip."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        # doesn't need to succeed in connecting; it's only to pick an interface
        s.connect((target_ip, 80))
        local_ip = s.getsockname()[0]
    except Exception:
        local_ip = "127.0.0.1"
    finally:
        s.close()
    return local_ip


def main():
    parser = argparse.ArgumentParser(description="Serve firmware over HTTPS and trigger OTA via websocket")
    parser.add_argument("--file", required=True, help="Firmware file to serve (path)")
    parser.add_argument("--serve-host", default="0.0.0.0", help="Host to bind HTTPS server to")
    parser.add_argument("--serve-port", type=int, default=8443, help="HTTPS server port")
    parser.add_argument("--cert", default="../ota_certs/cert.pem", help="TLS cert file (PEM)")
    parser.add_argument("--key", default="../ota_certs/key.pem", help="TLS key file (PEM)")
    parser.add_argument("--device", required=True, help="Device IP address to contact (websocket)")
    parser.add_argument("--device-port", type=int, default=9000, help="Device websocket port (default 9000)")
    parser.add_argument("--path", default="/motion", help="Websocket path on device (default /motion)")
    parser.add_argument("--url-path", default=None, help="Optional path on server to serve file at (defaults to filename in server root)")
    parser.add_argument("--wait", type=int, default=1, help="Seconds to wait for server startup before sending OTA command")

    args = parser.parse_args()

    firmware_path = os.path.abspath(args.file)
    if not os.path.isfile(firmware_path):
        print(f"Firmware file not found: {firmware_path}")
        sys.exit(1)

    serve_dir = os.path.dirname(firmware_path) or "."
    firmware_name = os.path.basename(firmware_path)

    # ensure cert/key exist
    certfile = args.cert
    keyfile = args.key

    if not os.path.isfile(certfile) or not os.path.isfile(keyfile):
        print(f"Cert or key not found (cert={certfile}, key={keyfile}).")
        do_gen = input("Generate a self-signed cert/key using openssl now? [y/N]: ")
        if do_gen.lower() == "y":
            import shutil

            if shutil.which("openssl"):
                subj = input("Certificate subject (default '/CN=localhost'): ") or "/CN=localhost"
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
                    print(f"Generated cert {certfile} and key {keyfile}")
                except subprocess.CalledProcessError as e:
                    print("Failed to generate cert: ", e)
                    sys.exit(1)
            else:
                print("openssl not found in PATH; please provide cert and key or install openssl")
                sys.exit(1)
        else:
            print("Aborting. Provide TLS cert/key or allow script to generate one.")
            sys.exit(1)

    # start HTTPS server
    print(f"Serving {firmware_name} from {serve_dir} on https://{args.serve_host}:{args.serve_port}/")
    httpd, thread = start_https_server(serve_dir, args.serve_host, args.serve_port, certfile, keyfile)

    # compute a reachable URL for the device: find local IP used to reach device
    local_ip = find_local_ip(args.device)
    # If server bound to 0.0.0.0, use local_ip for URL, otherwise use the serve-host
    host_for_url = local_ip if args.serve_host == "0.0.0.0" else args.serve_host

    if args.url_path:
        firmware_url = f"https://{host_for_url}:{args.serve_port}/{args.url_path.lstrip('/')}"
    else:
        firmware_url = f"https://{host_for_url}:{args.serve_port}/{firmware_name}"

    print(f"Firmware URL: {firmware_url}")

    print(f"Waiting {args.wait}s for server to start...")
    time.sleep(args.wait)

    # send websocket OTA command
    ok = send_ws_ota_command(args.device, args.device_port, firmware_url, path=args.path)
    if not ok:
        print("Failed to send OTA command. Server will keep running; press Ctrl+C to stop.")
    else:
        print("OTA command sent. Server will keep running until killed so device can fetch the firmware.")

    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        print("Shutting down HTTPS server...")
        httpd.shutdown()


if __name__ == "__main__":
    main()
