// ESP8266 D1 wake-polling firmware (deep-sleep variant, with serial logging).
//
// The board deep-sleeps between polls. Each wake it joins the home WiFi,
// syncs time by NTP (needed to validate the TLS certificate's dates), asks
// president's polling endpoint (president/wol/server.py, behind traefik TLS)
// whether a wake was requested, sends a Wake-on-LAN magic packet for bastion
// if so, and deep-sleeps again. Average draw is dominated by the ~10 s of
// WiFi+NTP+TLS per wake; at a 30 s sleep that is ~0.1 W board-level, less
// with a longer interval.
//
// HARDWARE REQUIREMENT: the deep-sleep timer wake fires only if GPIO16 (D0)
// is wired to RST. On the confirmed board that trace is absent (proven on
// the bench: exactly one poll per reset, then no wake), so a jumper wire
// D0 -> RST must be fitted for timer wake to work. Without it the board
// polls once after each power-on/reset and then stays asleep.
//
// Every wake logs its full cycle to the serial console (boot/reset reason,
// WiFi, NTP, TLS, poll result, magic packet, sleeping) and flushes before
// sleeping, so attaching USB serial at any point shows the next wake's log.
// With no serial cable attached the prints cost effectively nothing.
//
// Fail-closed throughout: no WiFi, no valid time, no validated TLS session,
// or a non-200 poll response all mean "send nothing, sleep, retry next poll".
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <WiFiClientSecureBearSSL.h>
#include <WiFiUdp.h>
#include <time.h>

#include "secrets.h"
#include "isrg_root_x1.h"

static const unsigned long long POLL_INTERVAL_US = 30ULL * 1000000ULL;

// Bastion's LAN identity (same values as the ESP32-C3 firmware's Kconfig).
static const uint8_t BASTION_MAC[6] = {0x14, 0xdd, 0xa9, 0x7c, 0x95, 0xfe};
static const char BASTION_IP[] = "172.29.155.153";
static const char BROADCAST_IP[] = "172.29.155.255";

static void logLine(const char *fmt, ...) {
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Serial.println(buf);
}

static void sleepNow(const char *why) {
    logLine("[wol-d1] sleeping %llu s (%s)", POLL_INTERVAL_US / 1000000ULL, why);
    Serial.flush();
    digitalWrite(LED_BUILTIN, HIGH); // active-low LED: off
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    delay(50);
    ESP.deepSleep(POLL_INTERVAL_US, WAKE_RF_DEFAULT);
    while (true) {
        delay(1000); // never reached: deepSleep does not return
    }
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

static bool waitForNtp() {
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
static bool pollWakeRequested() {
    if (strlen(WOL_DEVICE_TOKEN) < 32) {
        logLine("[wol-d1] no device token in secrets.h");
        return false;
    }
    BearSSL::WiFiClientSecure client;
    client.setTrustAnchors(new BearSSL::X509List(ISRG_ROOT_X1));
    client.setBufferSizes(2048, 2048);
    client.setTimeout(15000);
    logLine("[wol-d1] TLS to %s (free heap %u) ...", WOL_HOST, ESP.getFreeHeap());
    if (!client.connect(WOL_HOST, 443)) {
        logLine("[wol-d1] TLS connect failed (cert validation or network)");
        return false;
    }
    client.print(String("GET /poll HTTP/1.1\r\nHost: ") + WOL_HOST +
                 "\r\nX-Wake-Device-Token: " + WOL_DEVICE_TOKEN +
                 "\r\nConnection: close\r\n\r\n");

    String resp;
    unsigned long start = millis();
    while (millis() - start < 15000) {
        while (client.available()) {
            resp += (char)client.read();
        }
        if (!client.connected() && resp.length() > 0) {
            break;
        }
        delay(20);
    }
    client.stop();
    if (resp.length() == 0) {
        logLine("[wol-d1] empty poll response");
        return false;
    }
    String firstLine = resp.substring(0, resp.indexOf('\r'));
    bool wake = resp.indexOf("\"wake\":true") >= 0;
    logLine("[wol-d1] poll response: %s -> wake=%s", firstLine.c_str(),
            wake ? "true" : "false");
    return firstLine.indexOf("200") >= 0 && wake;
}

void setup() {
    pinMode(LED_BUILTIN, OUTPUT);
    digitalWrite(LED_BUILTIN, HIGH); // off (active-low)
    Serial.begin(115200);
    delay(200);
    logLine("[wol-d1] boot: reset=%s chip=0x%08x flash=%u mac=%s heap=%u",
            ESP.getResetReason().c_str(), ESP.getChipId(), ESP.getFlashChipSize(),
            WiFi.macAddress().c_str(), ESP.getFreeHeap());
    digitalWrite(LED_BUILTIN, LOW); // on while working

    if (!connectWifi()) {
        sleepNow("wifi failed");
    }
    if (!waitForNtp()) {
        sleepNow("ntp failed");
    }
    if (pollWakeRequested()) {
        sendWol();
        sleepNow("wake sent");
    }
    sleepNow("no wake pending");
}

void loop() {
    delay(1000); // unreachable: setup always ends in deepSleep
}
