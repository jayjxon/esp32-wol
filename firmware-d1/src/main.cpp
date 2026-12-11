// ESP8266 D1 wake-polling firmware (light-sleep variant, with serial logging).
//
// The board stays associated to the home WiFi in light-sleep between polls:
// every 30 s it asks president's polling endpoint (president/wol/server.py,
// behind traefik TLS) whether a wake was requested, sends a Wake-on-LAN
// magic packet for bastion if so, and light-sleeps again. Each cycle logs
// resource telemetry (heap, largest free block, fragmentation, stack) to
// serial so headroom for additional tasks can be judged from the logs.
//
// Why light sleep, not deep sleep: bench-verified on the confirmed board
// that the deep-sleep timer wake never fires (GPIO16/D0 is not routed to RST
// on this clone; exactly one poll per reset). The deep-sleep variant would
// need a D0->RST jumper wire. Light sleep needs no jumper and keeps the
// WiFi/NTP state between polls, at a higher idle draw (~0.14 W board-level
// as built, vs ~0.12 W for deep sleep at the same 30 s interval — deep
// sleep's advantage mostly evaporates because it redoes WiFi+NTP+TLS on
// every wake).
//
// Fail-closed throughout: no WiFi, no valid time, no validated TLS session,
// or a non-200 poll response all mean "send nothing, wait, retry next poll".
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <WiFiClientSecureBearSSL.h>
#include <WiFiUdp.h>
#include <time.h>

#include "secrets.h"
#include "isrg_root_x1.h"

static const unsigned long POLL_INTERVAL_S = 30;

// Bastion's LAN identity (same values as the ESP32-C3 firmware's Kconfig).
static const uint8_t BASTION_MAC[6] = {0x14, 0xdd, 0xa9, 0x7c, 0x95, 0xfe};
static const char BASTION_IP[] = "172.29.155.153";
static const char BROADCAST_IP[] = "172.29.155.255";

static void logLine(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Serial.println(buf);
}

static void logResources(const char *tag) {
    logLine("[res] %s heap=%u maxblock=%u frag=%u%% contstack=%u", tag,
            ESP.getFreeHeap(), ESP.getMaxFreeBlockSize(),
            ESP.getHeapFragmentation(), ESP.getFreeContStack());
}

static bool connectWifi() {
    if (strlen(WIFI_SSID) == 0) {
        logLine("[wol-d1] no SSID in secrets.h");
        return false;
    }
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    for (int i = 0; i < 80 && WiFi.status() != WL_CONNECTED; i++) {
        delay(250);
    }
    if (WiFi.status() != WL_CONNECTED) {
        logLine("[wol-d1] WiFi connect failed, status %d", (int)WiFi.status());
        return false;
    }
    logLine("[wol-d1] WiFi connected: ip %s, gateway %s, rssi %d dBm",
            WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(),
            WiFi.RSSI());
    return true;
}

static bool ensureTime() {
    if (time(nullptr) >= 1700000000L) {
        return true;
    }
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    // Any plausible date after 2023 means SNTP has synced; TLS certificate
    // validation against the wildcard cert depends on this being right.
    for (int i = 0; i < 60 && time(nullptr) < 1700000000L; i++) {
        delay(250);
    }
    time_t now = time(nullptr);
    if (now < 1700000000L) {
        logLine("[wol-d1] NTP did not sync (time=%ld); refusing TLS", (long)now);
        return false;
    }
    logLine("[wol-d1] time synced: %s", ctime(&now));
    return true;
}

static void sendWol() {
    uint8_t pkt[102];
    memset(pkt, 0xFF, 6);
    for (int i = 0; i < 16; i++) {
        memcpy(pkt + 6 + i * 6, BASTION_MAC, 6);
    }
    WiFiUDP udp;
    const char *destinations[] = {BROADCAST_IP, BASTION_IP};
    for (size_t d = 0; d < 2; d++) {
        for (int attempt = 0; attempt < 3; attempt++) {
            udp.beginPacket(destinations[d], 9);
            udp.write(pkt, sizeof(pkt));
            udp.endPacket();
            delay(60);
        }
    }
    udp.stop();
    logLine("[wol-d1] magic packet sent for bastion (broadcast + unicast)");
}

// Returns true only on an HTTP 200 whose body says wake:true.
// The TLS client and its trust anchors are created once and reused: tearing
// them down and re-parsing the anchor every poll churned the heap (measured
// ~2 KB lost and rising fragmentation per cycle), which would exhaust RAM
// in hours. The response is read into a fixed stack buffer for the same
// reason — no String reallocations in the steady-state loop.
static bool pollWakeRequested() {
    if (strlen(WOL_DEVICE_TOKEN) < 32) {
        logLine("[wol-d1] no device token in secrets.h");
        return false;
    }
    static BearSSL::WiFiClientSecure client;
    static bool clientReady = false;
    if (!clientReady) {
        client.setTrustAnchors(new BearSSL::X509List(ISRG_ROOT_X1));
        client.setBufferSizes(2048, 2048);
        clientReady = true;
    }
    time_t t0 = time(nullptr);
    client.setTimeout(15000);
    logResources("pre-TLS");
    if (!client.connect(WOL_HOST, 443)) {
        logLine("[wol-d1] TLS connect failed (cert validation or network)");
        return false;
    }
    logResources("TLS-up");
    char req[256];
    int reqLen = snprintf(req, sizeof(req),
                          "GET /poll HTTP/1.1\r\nHost: %s\r\n"
                          "X-Wake-Device-Token: %s\r\nConnection: close\r\n\r\n",
                          WOL_HOST, WOL_DEVICE_TOKEN);
    client.write((const uint8_t *)req, reqLen);

    static char resp[1024];  // traefik+python headers alone are ~530 bytes
    size_t respLen = 0;
    resp[0] = '\0';
    time_t deadline = t0 + 20;
    time_t lastRx = t0;
    while (time(nullptr) < deadline) {
        bool got = false;
        while (client.available()) {
            int c = client.read();
            if (c < 0) {
                break;
            }
            got = true;
            if (respLen < sizeof(resp) - 1) {
                resp[respLen++] = (char)c;
                resp[respLen] = '\0';
            }
        }
        if (got) {
            lastRx = time(nullptr);
        }
        // Complete only when the JSON body is fully in: the server closes
        // after the body, but client.connected() can drop before the last
        // TLS record is decrypted, so it must not end the read by itself.
        const char *wakeAt = strstr(resp, "\"wake\":");
        if (wakeAt && strchr(wakeAt, '}')) {
            break;
        }
        if (respLen > 0 && !client.connected() && !client.available() &&
            time(nullptr) - lastRx >= 2) {
            break;
        }
        delay(20);
    }
    client.stop();
    long dur = (long)(time(nullptr) - t0);
    logResources("post-poll");
    if (respLen == 0) {
        logLine("[wol-d1] empty poll response after %lds", dur);
        return false;
    }
    char firstLine[24];
    const char *eol = strstr(resp, "\r\n");
    size_t flLen = eol ? (size_t)(eol - resp) : strlen(resp);
    if (flLen >= sizeof(firstLine)) {
        flLen = sizeof(firstLine) - 1;
    }
    memcpy(firstLine, resp, flLen);
    firstLine[flLen] = '\0';
    bool wake = strstr(resp, "\"wake\":true") != nullptr;
    const char *bodyAt = strstr(resp, "\r\n\r\n");
    logLine("[wol-d1] poll response: %s -> wake=%s (tls+http %lds, %u bytes, body=%s)",
            firstLine, wake ? "true" : "false", dur, (unsigned)respLen,
            bodyAt ? bodyAt + 4 : "(none)");
    return strstr(firstLine, "200") != nullptr && wake;
}

static void idleWait() {
    logLine("[wol-d1] sleeping %lu s (light sleep)", POLL_INTERVAL_S);
    Serial.flush();
    digitalWrite(LED_BUILTIN, HIGH); // off (active-low)
    for (unsigned long i = 0; i < POLL_INTERVAL_S; i++) {
        delay(1000); // light-sleeps between DTIM wakes when enabled in setup
    }
    digitalWrite(LED_BUILTIN, LOW); // on while working
}

void setup() {
    pinMode(LED_BUILTIN, OUTPUT);
    digitalWrite(LED_BUILTIN, HIGH); // off (active-low)
    Serial.begin(115200);
    delay(200);
    logLine("[wol-d1] boot: reset=%s chip=0x%08x flash=%u mac=%s cpu=%uMHz sketch=%u freeSketch=%u",
            ESP.getResetReason().c_str(), ESP.getChipId(), ESP.getFlashChipSize(),
            WiFi.macAddress().c_str(), ESP.getCpuFreqMHz(), ESP.getSketchSize(),
            ESP.getFreeSketchSpace());
    logResources("boot");
    // Light sleep between DTIM beacons while associated: the CPU pauses
    // instead of busy-delaying, which is what makes the 30 s idle cheap
    // without needing the (unwired on this clone) deep-sleep timer.
    WiFi.setSleepMode(WIFI_LIGHT_SLEEP);
}

void loop() {
    digitalWrite(LED_BUILTIN, LOW); // on while working
    if (WiFi.status() != WL_CONNECTED && !connectWifi()) {
        idleWait();
        return;
    }
    if (!ensureTime()) {
        idleWait();
        return;
    }
    if (pollWakeRequested()) {
        sendWol();
    }
    idleWait();
}
