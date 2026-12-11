// Stage-1 setup firmware for the ESP8266 D1 board.
//
// Purpose: prove the toolchain, flashing, serial console, and WiFi radio on
// the confirmed hardware (ESP8266EX) before the polling logic lands. On boot
// it prints the chip details and a WiFi scan, connects if credentials are set
// in secrets.h, then heartbeat-blinks so we can watch it over serial. This
// sketch deliberately does not deep-sleep: it is a bench test, not the
// deployed polling firmware.
#include <Arduino.h>
#include <ESP8266WiFi.h>

#include "secrets.h"

static unsigned long lastBlink = 0;
static unsigned long lastHeartbeat = 0;
static unsigned long lastScan = 0;
static bool ledOn = false;

static void printScan() {
    Serial.println(F("[setup] WiFi scan..."));
    int n = WiFi.scanNetworks();
    if (n <= 0) {
        Serial.println(F("[setup] no networks found"));
        return;
    }
    for (int i = 0; i < n; i++) {
        Serial.printf("[setup]  %2d  %-24s  %4d dBm  %s\n", i, WiFi.SSID(i).c_str(),
                      WiFi.RSSI(i), WiFi.encryptionType(i) == ENC_TYPE_NONE ? "open" : "secured");
    }
    Serial.printf("[setup] %d network(s) found\n", n);
    WiFi.scanDelete();
}

static void connectWifi() {
    if (strlen(WIFI_SSID) == 0) {
        Serial.println(F("[setup] no SSID in secrets.h yet — skipping connect"));
        return;
    }
    Serial.printf("[setup] connecting to '%s' ...", WIFI_SSID);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    for (int i = 0; i < 60 && WiFi.status() != WL_CONNECTED; i++) {
        delay(500);
        Serial.print(F("."));
    }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[setup] connected: IP %s, gateway %s, RSSI %d dBm\n",
                      WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(),
                      WiFi.RSSI());
    } else {
        Serial.printf("[setup] connect failed, status %d\n", (int)WiFi.status());
    }
}

void setup() {
    pinMode(LED_BUILTIN, OUTPUT);
    digitalWrite(LED_BUILTIN, HIGH); // active-low LED: off

    Serial.begin(115200);
    delay(200);
    Serial.println();
    Serial.println(F("=========================================="));
    Serial.println(F("wol-d1 setup test (stage 1)"));
    Serial.printf("chip id:     0x%08x\n", ESP.getChipId());
    Serial.printf("flash size:  %u bytes\n", ESP.getFlashChipSize());
    Serial.printf("mac address: %s\n", WiFi.macAddress().c_str());
    Serial.printf("sdk:         %s\n", ESP.getSdkVersion());
    Serial.println(F("=========================================="));

    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    delay(100);

    printScan();
    connectWifi();
    lastScan = millis();
    Serial.println(F("[setup] entering heartbeat loop (rescan every 60 s)"));
}

void loop() {
    unsigned long now = millis();

    if (now - lastBlink >= 500) {
        lastBlink = now;
        ledOn = !ledOn;
        digitalWrite(LED_BUILTIN, ledOn ? LOW : HIGH); // active-low
    }
    if (now - lastHeartbeat >= 5000) {
        lastHeartbeat = now;
        Serial.printf("[alive] uptime %lus, free heap %u, wifi %d, ip %s\n",
                      now / 1000, ESP.getFreeHeap(), (int)WiFi.status(),
                      WiFi.localIP().toString().c_str());
    }
    if (now - lastScan >= 60000) {
        lastScan = now;
        printScan();
    }
    delay(10);
}
