# esp32-wol — wake bastion from the tailnet via an ESP32-C3 broker

Bastion is an always-on home server we want to suspend (or power off) when
idle. The problem: once asleep it can't receive the request that wakes it.
This repo solves that with a ~0.1 W ESP32-C3 that never sleeps:

```
browser / anything on the tailnet
        |
        v
president (VPS, always on)          president/wake_bastion.py
        |  token-checked UDP over the WireGuard tunnel
        v
ESP32-C3 broker (MicroLink)         firmware/  — joins the tailnet,
        |                             listens on UDP 9000
        |  Wake-on-LAN magic packet (LAN broadcast + unicast)
        v
bastion                             wakes, tailscale + services return
```

The ESP32 is a full tailnet node (MicroLink, a Tailscale-protocol client for
ESP-IDF, pointed at our [Headscale](https://headscale.net) control plane), so
the trigger crosses the same encrypted tunnel as everything else and needs
no port forwards, exposes nothing new beyond the tailnet, and works while
bastion is completely off. The president-side caller is also where a human
facing wake *page* would live, since president is always reachable.

## Hardware / power

- Any ESP32-C3 board (tested target; no PSRAM — buffers are sized for it in
  `firmware/sdkconfig.defaults`).
- Power: router USB port, any 5 V supply, or bastion's own standby USB
  (live in S3/soft-off while ErP is disabled; adds ~0.1 W to the suspended
  draw). Modem sleep + automatic light sleep keep idle draw around
  0.1–0.25 W depending on board/converter losses.
- Bastion BIOS prerequisites: **Wake by PCI-E/PME enabled**, **ErP
  disabled** (needed for WoL from soft-off; suspend-to-RAM wakes either way).

## Firmware build & flash

Requires ESP-IDF v5.3+. Either the native install
(https://docs.espressif.com/projects/esp-idf/en/stable/esp32/get-started/)
or the Docker image (used to verify this repo):

```bash
cd firmware
cp sdkconfig.credentials.example sdkconfig.credentials
# edit: WiFi SSID/password (2.4 GHz), CONFIG_WOL_TOKEN=<shared token>
# CONFIG_ML_TAILSCALE_AUTH_KEY may stay empty (interactive registration)

# native:
idf.py set-target esp32c3 build flash monitor

# docker (device is typically /dev/ttyACM0 on Linux):
docker run --rm -it --device=/dev/ttyACM0 \
  -v "$PWD:/project" -w /project espressif/idf:v5.3 \
  idf.py -p /dev/ttyACM0 build flash monitor
```

`sdkconfig.defaults` already carries the Headscale coordinates: host
`connect.stuff.jjay.dev`, TLS on, streaming map fetch, and the pinned
Noise public key (public information, from
`https://connect.stuff.jjay.dev/key?v=131`; if Headscale's key ever
rotates, update it there and reflash).

### First registration

With an empty auth key the serial log prints a login URL on first boot:

```
wol-broker: register this device: https://connect.stuff.jjay.dev/register/…
```

On president: `headscale auth register --auth-id <id from the URL> --user <id>`
(user id from `headscale users list`; ours is display name `jayjxon`).
Node keys persist in NVS — registration happens once. Disable key expiry
for the node in Headscale so it doesn't drop off after 180 days.
The serial log then shows `connected, VPN IP 100.x.y.z, listening for
triggers on UDP 9000`; note that IP for the president side.

## ESP8266 D1 board (polling variant) — implemented

The board actually on hand is a D1-class board with a micro-USB connector,
confirmed over USB as an **ESP8266EX** with 4 MB flash behind a CH340 bridge
(`/dev/ttyUSB0`). An ESP8266 cannot run MicroLink/WireGuard, so this variant
polls instead of listening:

```
wake page / president caller
        |  POST /request (authentik identity, or admin token from president)
        v
president wol service (president/wol/)   remembers "wake pending" 5 min
        ^  GET /poll every 30 s (device token, TLS validated by the D1)
        |
ESP8266 D1 (firmware-d1/)  light-sleeps 30 s between polls
        |  Wake-on-LAN magic packet (LAN broadcast + unicast)
        v
bastion                             wakes, tailscale + services return
```

- **Firmware** (`firmware-d1/`, PlatformIO via the project flake): the board
  stays associated in light-sleep between polls. Each cycle it syncs/keeps
  NTP time (needed for TLS date validation), opens TLS to
  `wol.stuff.jjay.dev` validating the chain against ISRG Root X1 (the anchor
  for traefik's Let's Encrypt wildcard), polls with the device token, sends
  the magic packet if `wake:true`, logs the whole cycle including resource
  telemetry (heap/stack/fragmentation) to serial, and light-sleeps 30 s.
  Every failure path is fail-closed: no WiFi/time/TLS/200 means no packet.
  The TLS client and trust anchors are reused across polls and the response
  uses a fixed buffer — recreating them per poll measurably eroded the heap
  (~2 KB/cycle); steady-state heap is now flat (~39 KB idle, ~31 KB during
  TLS, 5–7% fragmentation). Sketch is 402 KB of the 1 MB app partition.
  Average draw as built is ~0.15 W (TLS poll is ~7 s of every ~37 s cycle).
- **Why light sleep, not deep sleep:** the deep-sleep variant was built and
  bench-proven not to wake on the confirmed clone — exactly one poll per
  reset — because GPIO16 (header pin **D0**) is not routed to **RST** there.
  Deep-sleep timer wake would need a D0→RST jumper wire fitted. Light sleep
  needs no jumper and keeps WiFi/NTP state between polls; as built its draw
  (~0.15 W) is close to deep sleep's (~0.12 W at the same interval, since
  deep sleep redoes WiFi+NTP+TLS every wake).
- **President service** (`president/wol/`, standalone compose project deployed
  at `/srv/apps/wol` on the existing `traefik` network): only three exact
  traefik routes reach it — `GET /poll`, `POST /request`, `GET /healthz` —
  plus a host fallback: `GET /` serves a small wake page behind authentik
  forward auth (no token in the browser; the verified identity header is
  accepted by `/request`, and admin-token callers still work), everything else
  on that host gets JSON 404/405. Device and admin tokens are
  distinct 256-bit secrets compared in constant time, repeated auth failures
  lock the source IP out, and the container runs non-root, read-only,
  capability-free, memory-capped, publishing only a loopback port for the
  president-local caller. `wake_bastion.py --request-wake` sets the flag.
- **Verified end to end:** service auth/consume-once behaviour (local test),
  D1 serial cycle (WiFi → NTP → TLS → `wake=true` → sent → sleep), and the
  magic packet itself captured on bastion's LAN interface (6 × 102-byte UDP
  packets to broadcast + unicast port 9).

```bash
cp firmware-d1/include/secrets.h.example firmware-d1/include/secrets.h
# edit secrets.h: WIFI_SSID / WIFI_PASSWORD / WOL_DEVICE_TOKEN (2.4 GHz LAN)

nix develop -c pio run -d firmware-d1
nix develop -c pio run -d firmware-d1 -t upload --upload-port /dev/ttyUSB0
```

Remaining manual steps: move the board to always-on
LAN power (router USB or any 5 V supply on the same WiFi network — bastion's
own USB depends on BIOS ErP), enable **Wake by PCI-E/PME** with ErP off in
bastion's BIOS, then a supervised suspend → wake test. (Optionally, fitting
a D0→RST jumper would allow revisiting the deep-sleep variant.)

## President side

```bash
sudo install -d -m 700 /srv/apps/wol
sudo cp president/wake_bastion.py /srv/apps/wol/
sudo cp president/wake.env.example /srv/apps/wol/wake.env   # fill in IP + token
sudo chmod 600 /srv/apps/wol/wake.env

/srv/apps/wol/wake_bastion.py            # send the magic packet
/srv/apps/wol/wake_bastion.py --wait 180 # and wait for bastion's SSH to answer
```

Test end to end: suspend bastion (`systemctl suspend`), run the caller with
`--wait`, watch bastion come back. Serial log on the ESP32 shows each stage
(`valid wake trigger from …`, `magic packet sent for …`).

## Security notes

- The trigger payload is `WAKE <token>`; the token is checked in firmware
  (`CONFIG_WOL_TOKEN`, same value as `WOL_TOKEN` in president's `wake.env`).
  It travels inside WireGuard either way — the token stops any other
  tailnet device from waking the host.
- Suggested Headscale policy tightening: restrict UDP/9000 to the president
  node only, since nothing else should ever talk to the broker.
- The broker deliberately has no other listeners (no HTTP server): the
  smallest possible surface for a device whose only job is to power
  another machine on.

## Troubleshooting

- **No "connected" in serial log:** check WiFi credentials/2.4 GHz band;
  check `CONFIG_ML_CTRL_HOST` resolves and the Noise key matches
  (`curl https://connect.stuff.jjay.dev/key?v=131`).
- **Trigger logged but bastion doesn't wake:** WoL not armed — BIOS
  Wake-by-PCIe/PME on, ErP off; test with `wakeonlan 14:dd:a9:7c:95:fe`
  from any LAN host while bastion is suspended.
- **Caller times out waiting:** bastion may be waking slowly (cold boot is
  ~1 min on the Crosshair V) — raise `--wait`, and watch the ESP32 serial
  log to confirm the magic packet was actually sent.
