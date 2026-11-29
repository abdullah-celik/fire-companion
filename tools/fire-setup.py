#!/usr/bin/env python3
"""Configure the Fire over USB: Wi-Fi, Jetson address and token.

  python3 tools/fire-setup.py                 # asks for Wi-Fi name and password
  python3 tools/fire-setup.py --no-wifi       # only server + token
  python3 tools/fire-setup.py --show

The password is typed into this script (hidden) and sent straight to the Fire,
which stores it in its own flash. Nothing is written to disk on this computer.
The Jetson token is read from the Jetson over SSH unless --token is given.
"""
import argparse
import getpass
import json
import os
import subprocess
import sys
import time

import serial  # pyserial


def send(port, line, expect="OK", timeout=5.0):
    port.reset_input_buffer()
    port.write((line + "\n").encode())
    end = time.time() + timeout
    buf = b""
    while time.time() < end:
        buf += port.read(256)
        for row in buf.decode("utf-8", "replace").splitlines():
            if row.startswith(expect) or row.startswith("ERR"):
                return row
    return "(no reply)"


def local_defaults():
    """Read config.local.json at the repo root (git-ignored), if present:
    {"server": "http://<jetson-ip>:8765", "jetson": "<user>@<jetson-ip>"}"""
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "config.local.json")
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def main():
    d = local_defaults()
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=d.get("port", "/dev/ttyUSB0"))
    ap.add_argument("--server", default=d.get("server", "http://jetson.local:8765"),
                    help="the Jetson voice server URL")
    ap.add_argument("--jetson", default=d.get("jetson", "admin@jetson.local"),
                    help="SSH target used to read the server token")
    ap.add_argument("--token")
    ap.add_argument("--no-wifi", action="store_true")
    ap.add_argument("--show", action="store_true")
    a = ap.parse_args()

    # Open without toggling DTR/RTS, which would reset the Fire.
    port = serial.Serial()
    port.port, port.baudrate, port.timeout = a.port, 115200, 0.2
    port.dtr = False
    port.rts = False
    port.open()
    time.sleep(0.3)

    if a.show:
        print(send(port, "show", expect="ssid="))
        return

    if not a.no_wifi:
        ssid = input("Wi-Fi network name: ").strip()
        pw = getpass.getpass("Wi-Fi password (hidden): ")
        print("ssid:", send(port, "ssid " + ssid))
        print("pass:", send(port, "pass " + pw))
        del pw

    token = a.token
    if not token:
        token = subprocess.run(["ssh", "-o", "BatchMode=yes", a.jetson, "cat ~/fire-companion/token"],
                               stdout=subprocess.PIPE, check=True, timeout=20).stdout.decode().strip()
    print("server:", send(port, "server " + a.server))
    print("token:", send(port, "token " + token))
    print(send(port, "show", expect="ssid="))
    print("Syncing with the Jetson...")
    print(send(port, "sync", timeout=120))


if __name__ == "__main__":
    sys.exit(main())
