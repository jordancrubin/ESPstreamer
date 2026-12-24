/*
main.cpp - ESPstreamer
ESP32 Wi-Fi internet radio streamer -> Classic Bluetooth A2DP Source ("ESPstreamer").
*/
#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <Preferences.h>
#include <nvs_flash.h>
#include <esp_heap_caps.h>
#include <esp_wifi.h>
#include <esp_coexist.h>

#include "config.h"
#include "ring_buffer.h"
#include "wifi_setup.h"
#include "bt_audio.h"
#include "radio_stream.h"
#include "web_ui.h"

static WebServer      g_server(80);
static WifiSetup      g_wifi;
static BtAudio        g_bt;
static RadioStream    g_radio;
static WebUi          g_web;
static SpscRingBuffer g_pcmRing;

// Trim Arduino loopTask stack from 8 KB -> 5 KB (+3 KB contiguous DMA DRAM).
SET_LOOP_TASK_STACK_SIZE(5120);

static bool          g_mdnsStarted   = false;
static bool          g_btStarted     = false;
static bool          g_radioStarted  = false;
static uint32_t      g_btStartedAtMs = 0;
static volatile bool g_rebootPending = false;
static uint32_t      g_rebootAtMs    = 0;

static void scheduleReboot(uint32_t delayMs) {
  g_rebootAtMs = millis() + delayMs;
  g_rebootPending = true;
}

static void printStatus() {
  RadioStreamStatus st = g_radio.getStatus();
  char pName[48], pMac[18];
  g_bt.getPeerInfo(pName, sizeof(pName), pMac, sizeof(pMac));

  Serial.printf(
      "[status] heap=%u(dma=%u,blk=%u,iram=%u) wifi=%s(%s,%ddBm) bt=%s(%s,cb=%u,out=%uKB) stream=%s %dHz/%dkbps mp3=%u/%u pcm=%u/%u frames=%u ur=%u\n",
      (unsigned)ESP.getFreeHeap(),
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT),
      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_8BIT),
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT),
      WiFi.status() == WL_CONNECTED ? WiFi.SSID().c_str() : "AP",
      WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str()
                                    : WiFi.softAPIP().toString().c_str(),
      WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0,
      g_bt.stateText(),
      pMac[0] ? pMac : BT_DEVICE_NAME,
      (unsigned)g_bt.cbCount(),
      (unsigned)(g_bt.bytesDelivered() / 1024),
      st.connected ? "OK" : "DOWN",
      st.sampleRate, st.bitrateKbps,
      (unsigned)st.mp3BufBytes, (unsigned)st.mp3BufCap,
      (unsigned)st.pcmBufBytes, (unsigned)st.pcmBufCap,
      (unsigned)st.framesDecoded, (unsigned)g_bt.underruns());
  if (st.stationName[0]) {
    Serial.printf("[status] station=\"%s\" state=\"%s\"\n", st.stationName, st.stateText);
  }
}

static void pollSerial() {
  static String line;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      line.trim();
      if (line.length() > 0) {
        if (line == "status") {
          printStatus();
        }
        else if (line == "heap") {
          heap_caps_print_heap_info(MALLOC_CAP_8BIT);
          heap_caps_print_heap_info(MALLOC_CAP_DMA);
          heap_caps_print_heap_info(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
        }
        else if (line == "coex wifi") {
          esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
          Serial.println("[coex] PREFER_WIFI");
        }
        else if (line == "coex bt") {
          esp_coex_preference_set(ESP_COEX_PREFER_BT);
          Serial.println("[coex] PREFER_BT");
        }
        else if (line == "coex bal") {
          esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
          Serial.println("[coex] PREFER_BALANCE");
        }
        else if (line == "btscan") {
          g_bt.startScan();
        }
        else if (line.startsWith("btconnect ")) {
          String mac = line.substring(10);
          mac.trim();
          g_bt.connectToMac(mac.c_str());
        }
        else if (line == "btdisc") {
          g_bt.disconnect();
        }
        else if (line.startsWith("url ")) {
          String u = line.substring(4);
          u.trim();
          g_radio.setUrl(u.c_str());
        }
        else if (line.startsWith("vol ")) {
          int v = line.substring(4).toInt();
          if (v < 0) v = 0;
          if (v > 100) v = 100;
          g_radio.setVolume((uint8_t)v);
          Serial.printf("[radio] volume=%d%%\n", v);
        }
        else if (line == "resetwifi") {
          g_wifi.clearCredsAndStartAp();
        }
        else if (line == "reboot") {
          scheduleReboot(100);
        }
        else if (line == "help") {
          Serial.println("Commands: status | btscan | btconnect <MAC> | btdisc | url <URL> | vol <0-100> | resetwifi | reboot");
        }
      }
      line = "";
    }
    else if (line.length() < 256) {
      line += c;
    }
  }
}

static void pollBootButton() {
  static uint32_t pressStartMs = 0;
  static bool handled = false;
  if (digitalRead(PIN_BOOT_BTN) == LOW) {
    if (pressStartMs == 0) {
      pressStartMs = millis();
      handled = false;
    }
    else if (!handled && millis() - pressStartMs >= BOOT_RESET_HOLD_MS) {
      handled = true;
      Serial.println("[btn] BOOT held 3s -> clearing Wi-Fi credentials & rebooting into Setup AP");
      g_wifi.clearCredsAndStartAp();
      scheduleReboot(400);
    }
  }
  else {
    pressStartMs = 0;
    handled = false;
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n========================================");
  Serial.printf(" ESPstreamer v%s (Wi-Fi Radio -> BT A2DP)\n", FW_VERSION);
  Serial.printf(" Boot free heap: %u bytes | free IRAM: %u bytes (largest blk: %u)\n",
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT));
  Serial.println("========================================");

  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);

  esp_err_t nvsErr = nvs_flash_init();
  if (nvsErr == ESP_ERR_NVS_NO_FREE_PAGES || nvsErr == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }

  // Allocate PCM ring buffer in pure 32-bit IRAM (0 bytes DMA DRAM cost).
  // Keep 2 KB pure IRAM free at boot (mp3Ring_ can harvest another 2 KB page later).
  if (!g_pcmRing.init(PCM_RING_SIZE, /*preferIram=*/true, /*minIramReserve=*/2048,
                      /*allowDramSpill=*/true, /*minDramReserve=*/24576)) {
    Serial.println("[main] FATAL: failed to allocate PCM ring buffer!");
  }
  else {
    Serial.printf("[main] PCM ring allocated: %u B (iram=%u B, dram=%u B, freeHeap=%u, freeIram=%u)\n",
                  (unsigned)g_pcmRing.capacity(),
                  (unsigned)g_pcmRing.iramBytes(),
                  (unsigned)g_pcmRing.dramBytes(),
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT));
  }

  g_radio.initConfig();
  g_wifi.begin();
  g_wifi.attach(g_server);
  g_web.attach(g_server, g_wifi, g_bt, g_radio, scheduleReboot);
  g_server.begin();
  Serial.println("[main] HTTP server running on port 80 (type 'help' for serial commands)");
}

void loop() {
  if (g_rebootPending && (int32_t)(millis() - g_rebootAtMs) >= 0) {
    Serial.println("[main] rebooting...");
    delay(50);
    ESP.restart();
  }

  g_server.handleClient();
  if (g_web.isOtaActive()) {
    g_radioStarted = false;
    delay(2);
    return;
  }
  g_wifi.loop();
  pollBootButton();
  pollSerial();

  if (!g_mdnsStarted && !g_radioStarted && WiFi.status() == WL_CONNECTED) {
    if (MDNS.begin(WIFI_HOSTNAME)) {
      MDNS.addService("http", "tcp", 80);
      Serial.printf("[mdns] http://%s.local (http://%s)\n",
                    WIFI_HOSTNAME, WiFi.localIP().toString().c_str());
    }
    g_mdnsStarted = true;
  }

  // Stage 1: Start Classic Bluetooth ("ESPstreamer") once Wi-Fi STA is connected.
  if (!g_btStarted && g_wifi.isStaReady()) {
    g_btStarted = true;
    Serial.printf("[main] Wi-Fi connected -> starting Bluetooth (\"%s\")...\n", BT_DEVICE_NAME);
    g_bt.begin(&g_pcmRing);
    g_btStartedAtMs = millis();
  }

  // Stage 2: Start SWR1 BW MP3 streamer on-demand when a Bluetooth audio device
  // connects (and stop/free MP3 decoder when disconnected so ~45 KB DMA RAM stays
  // free for fast web dashboard access and rock-solid Bluetooth scanning).
  if (g_btStarted) {
    g_bt.loop();
    // Wait until A2DP media stream is actually started (so Bluedroid finishes
    // allocating its SBC encoder buffers) before allocating Helix MP3.
    bool wantRadio = g_bt.isStreaming() && (millis() - g_btStartedAtMs >= 800);
    if (wantRadio && !g_radioStarted) {
      g_radioStarted = true;
      // Pause mDNS during active BT streaming to reclaim ~6.5 KB DMA DRAM for Wi-Fi/TCP.
      if (g_mdnsStarted) {
        MDNS.end();
        g_mdnsStarted = false;
      }
      Serial.printf("[main] BT streaming -> starting SWR1 BW MP3 streamer (free heap=%u)...\n",
                    (unsigned)ESP.getFreeHeap());
      if (!g_radio.begin(&g_pcmRing)) {
        g_radioStarted = false;
      }
    }
    else if (!g_bt.isConnected() && g_radioStarted) {
      g_radioStarted = false;
      g_bt.setPrebufferReady(false);
      g_radio.stop();
    }
  }

  if (g_radioStarted) {
    g_radio.setScanHold(g_bt.isScanning());
    g_radio.setBtStreaming(g_bt.isStreaming());
    RadioStreamStatus st = g_radio.getStatus();
    static bool audioUngated = false;
    size_t pcmGate = st.pcmBufCap / 2;
    if (pcmGate > 8192) pcmGate = 8192;
    if (pcmGate < 3072) pcmGate = 3072;
    if (!st.connected || st.buffering || st.paused) {
      audioUngated = false;
    }
    else if (!audioUngated && st.pcmBufBytes >= pcmGate) {
      audioUngated = true;
    }
    g_bt.setPrebufferReady(audioUngated);
  }

  static uint32_t lastLogMs = 0;
  if (millis() - lastLogMs >= 10000) {
    lastLogMs = millis();
    printStatus();
  }

  delay(5);
}
