#!/usr/bin/env python3
"""Wake bastion via the ESP32 WoL broker, called from president.

Sends the token-checked UDP trigger across the tailnet to the broker
(firmware/main/main.c), which emits a Wake-on-LAN magic packet on the home
LAN. President is the right place to run this from: it is always on, it is
on the tailnet, and bastion itself obviously cannot be asked while asleep.

Config (env vars, or KEY=VALUE lines in --config, default
/srv/apps/wol/wake.env):
    WOL_BROKER_IP   the broker's tailnet IPv4 (from Headscale's node list)
    WOL_TOKEN       shared secret, must match firmware CONFIG_WOL_TOKEN

Usage:
    wake_bastion.py                # fire the magic packet, exit
    wake_bastion.py --wait 180     # also wait until bastion answers on SSH
"""
import argparse
import os
import socket
import sys
import time


def load_config(path):
    cfg = {}
    if path and os.path.exists(path):
        for line in open(path):
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                k, v = line.split("=", 1)
                cfg[k.strip()] = v.strip().strip('"').strip("'")
    for key in ("WOL_BROKER_IP", "WOL_TOKEN", "WOL_BROKER_PORT", "BASTION_IP"):
        if os.environ.get(key):
            cfg[key] = os.environ[key]
    return cfg


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--config", default="/srv/apps/wol/wake.env")
    ap.add_argument("--ip", help="broker tailnet IP (overrides config)")
    ap.add_argument("--port", type=int, help="broker UDP port (default 9000)")
    ap.add_argument("--wait", type=int, default=0,
                    help="seconds to wait for bastion to answer on SSH afterwards")
    ap.add_argument("--bastion-ip", help="bastion tailnet IP (default 100.64.0.7)")
    args = ap.parse_args()

    cfg = load_config(args.config)
    broker_ip = args.ip or cfg.get("WOL_BROKER_IP", "")
    token = cfg.get("WOL_TOKEN", "")
    port = args.port or int(cfg.get("WOL_BROKER_PORT", "9000"))
    bastion_ip = args.bastion_ip or cfg.get("BASTION_IP", "100.64.0.7")
    if not broker_ip or not token or token == "change-me":
        sys.exit("WOL_BROKER_IP/WOL_TOKEN not configured (see wake.env.example)")

    payload = f"WAKE {token}".encode()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        for attempt in range(3):
            sock.sendto(payload, (broker_ip, port))
            print(f"trigger {attempt + 1}/3 sent to {broker_ip}:{port}")
            time.sleep(1)

    if args.wait:
        deadline = time.time() + args.wait
        while time.time() < deadline:
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
                probe.settimeout(3)
                if probe.connect_ex((bastion_ip, 22)) == 0:
                    print(f"bastion is up at {bastion_ip}:22")
                    return 0
            time.sleep(5)
        print(f"bastion did not answer on {bastion_ip}:22 within {args.wait}s",
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
