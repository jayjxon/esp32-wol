#!/usr/bin/env python3
"""Wake-request polling endpoint for the ESP8266 D1 (see firmware-d1/).

Bastion is asleep, so it cannot be asked to wake itself. Instead:

  * an admin caller (president/wake_bastion.py --request-wake, or the future
    wake page's backend) POSTs /request with the admin token; this service
    remembers "wake pending" for five minutes;
  * the D1 deep-sleeps between polls, wakes every 30 s, and GETs /poll with
    the device token over TLS (president's traefik terminates TLS with the
    wildcard cert; the firmware validates it against ISRG Root X1);
  * the first successful poll that sees the flag consumes it and answers
    {"wake": true}; the D1 then emits the WoL magic packet on the home LAN.

Security posture:
  * two distinct 256-bit tokens (device / admin), compared in constant time;
  * only three exact paths are routed to this service (traefik), and the
    handler itself rejects everything else;
  * repeated auth failures from one source IP are locked out;
  * responses are cache-disabling JSON; tokens are never logged.
"""
import hmac
import json
import os
import secrets
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

WAKE_TTL_S = 300          # how long a wake request stays pending
FAIL_LIMIT = 20           # auth failures per source IP before lockout
FAIL_WINDOW_S = 600
LOCKOUT_S = 300

DEVICE_TOKEN = os.environ.get("WOL_DEVICE_TOKEN", "")
ADMIN_TOKEN = os.environ.get("WOL_ADMIN_TOKEN", "")

_state_lock = threading.Lock()
_pending_until = 0.0
_failures = {}            # ip -> [epoch, ...]
_blocked_until = {}       # ip -> epoch


def _check_lockout(ip):
    now = time.time()
    with _state_lock:
        until = _blocked_until.get(ip, 0)
        if until and now < until:
            return int(until - now) + 1
        if until:
            del _blocked_until[ip]
    return 0


def _record_failure(ip):
    now = time.time()
    with _state_lock:
        stamps = [t for t in _failures.get(ip, []) if now - t < FAIL_WINDOW_S]
        stamps.append(now)
        if len(stamps) >= FAIL_LIMIT:
            _blocked_until[ip] = now + LOCKOUT_S
            _failures.pop(ip, None)
        else:
            _failures[ip] = stamps


class Handler(BaseHTTPRequestHandler):
    server_version = "wol"
    sys_version = ""

    def log_message(self, fmt, *args):  # never log headers/tokens
        sys.stderr.write("wol %s %s %s\n" % (
            self.client_address[0], self.path.split("?", 1)[0], fmt % args))

    def _send_json(self, code, obj, extra_headers=None):
        body = json.dumps(obj, separators=(",", ":")).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Length", str(len(body)))
        for k, v in (extra_headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _authorized(self, header, expected):
        given = self.headers.get(header, "")
        return bool(expected) and hmac.compare_digest(given, expected)

    def _guard(self, header, expected):
        """True if authorized; otherwise the error response has been sent."""
        wait = _check_lockout(self.client_address[0])
        if wait:
            self._send_json(429, {"error": "locked out"},
                            {"Retry-After": str(wait)})
            return False
        if not self._authorized(header, expected):
            _record_failure(self.client_address[0])
            self._send_json(401, {"error": "unauthorized"})
            return False
        return True

    def _drain_small_body(self):
        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            length = 0
        if length > 4096:
            self._send_json(413, {"error": "too large"})
            return False
        if length:
            self.rfile.read(length)
        return True

    def do_GET(self):
        global _pending_until
        path = self.path.split("?", 1)[0]
        if path == "/healthz":
            self._send_json(200, {"ok": True})
        elif path == "/poll":
            if not self._guard("X-Wake-Device-Token", DEVICE_TOKEN):
                return
            now = time.monotonic()
            with _state_lock:
                wake = _pending_until > now
                if wake:
                    _pending_until = 0.0  # consume exactly once
            self._send_json(200, {"wake": wake})
        elif path in ("/request",):
            self._send_json(405, {"error": "method not allowed"})
        else:
            self._send_json(404, {"error": "not found"})

    def do_POST(self):
        global _pending_until
        path = self.path.split("?", 1)[0]
        if path == "/request":
            if not self._drain_small_body():
                return
            if not self._guard("X-Wake-Admin-Token", ADMIN_TOKEN):
                return
            with _state_lock:
                _pending_until = time.monotonic() + WAKE_TTL_S
            self._send_json(200, {"ok": True, "wake": True, "ttl_s": WAKE_TTL_S})
        elif path in ("/poll", "/healthz"):
            self._send_json(405, {"error": "method not allowed"})
        else:
            self._send_json(404, {"error": "not found"})

    def _method_not_allowed(self):
        self._send_json(405, {"error": "method not allowed"})

    do_PUT = _method_not_allowed
    do_DELETE = _method_not_allowed
    do_PATCH = _method_not_allowed


def main():
    for name, value in (("WOL_DEVICE_TOKEN", DEVICE_TOKEN),
                        ("WOL_ADMIN_TOKEN", ADMIN_TOKEN)):
        if len(value) < 32:
            sys.exit(f"{name} missing or too short (need >= 32 chars); refusing to start")
    if secrets.compare_digest(DEVICE_TOKEN, ADMIN_TOKEN):
        sys.exit("device and admin tokens must differ; refusing to start")
    port = int(os.environ.get("WOL_PORT", "8080"))
    server = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    sys.stderr.write(f"wol polling service listening on {port}\n")
    server.serve_forever()


if __name__ == "__main__":
    main()
