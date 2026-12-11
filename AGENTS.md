# AGENTS.md

Working notes for this repo.

-   **Build/flash dependencies come from the flake.** Anything needed at runtime
    or build time (PlatformIO, esptool, ...) is pinned in `flake.nix` and used
    via `nix develop -c ...`; do not ad-hoc install tools into the host or user
    profile. The only exception is a truly one-off command, run ephemerally with
    `nix shell nixpkgs#<tool> -c ...` — and if it is needed again for this
    project, promote it into the flake.
-   Two firmware targets live here:
    -   `firmware/` — ESP32-C3 + MicroLink (ESP-IDF). Built with ESP-IDF v5.3
        (Docker `espressif/idf:v5.3` or a native install).
    -   `firmware-d1/` — the ESP8266 D1 board actually on hand (confirmed
        ESP8266EX, 4 MB flash, CH340 on `/dev/ttyUSB0`): a polling design —
        deep-sleep, wake, check president over HTTPS, send WoL if asked.
        Built/flashed with PlatformIO from the flake. Current firmware is the
        light-sleep polling loop (no jumper needed); the deep-sleep variant
        needs a D0 (GPIO16) → RST jumper on the confirmed clone (bench-proven
        absent there).
-   **No secrets in the repo.** WiFi credentials and tokens live only in
    git-ignored files (`firmware/sdkconfig.credentials`,
    `firmware-d1/include/secrets.h`, president's `wake.env`); the committed
    `*.example` files hold empty placeholders only.
