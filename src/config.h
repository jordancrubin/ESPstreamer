/*
config.h - ESPstreamer
ESP32 Wi-Fi internet radio streamer -> Classic Bluetooth A2DP Source.
*/
#pragma once
#include <Arduino.h>

#define FW_VERSION         "1.0.2"

// Default GitHub repository ("owner/repo") for online OTA release checks.
// Can also be changed and saved to NVS from the web dashboard.
#define GITHUB_REPO        "jordancrubin/ESPstreamer"

// ---------------------------------------------------------------------------
// Wi-Fi provisioning (NVS-backed, matching fanradio /cfg workflow)
// Placeholder creds: if NVS has no saved credentials and these are unchanged,
// the device boots straight into its open setup AP.
// ---------------------------------------------------------------------------
#define WIFI_SSID          "YOUR_WIFI_SSID"
#define WIFI_PASSWORD      "YOUR_WIFI_PASSWORD"
#define WIFI_HOSTNAME      "espstreamer"
#define AP_FALLBACK_SSID   "ESPstreamer-Setup"
#define AP_FALLBACK_PASS   ""   // empty => open setup AP (no password)

// ---------------------------------------------------------------------------
// Bluetooth Classic A2DP Source
// Becomes discoverable once Wi-Fi STA is connected.
// ---------------------------------------------------------------------------
#define BT_DEVICE_NAME     "ESPstreamer"

// ---------------------------------------------------------------------------
// Stream defaults
// Note: https://liveradio.swr.de/sw73hl2/swr1bw/play.m3u8 is an HTTPS HLS
// (AAC MPEG-TS) playlist. On a non-PSRAM ESP32 running Wi-Fi + BT Classic
// simultaneously, plain HTTP MP3 avoids mbedTLS RAM exhaustion (~50 KB) and
// gives a larger audio ring buffer. This is SWR1 BW's official 128 kbps MP3
// live stream; any HTTP MP3 URL can also be set from the web dashboard.
// ---------------------------------------------------------------------------
#define DEFAULT_STREAM_URL "http://liveradio.swr.de/sw282p3/swr1bw/play.mp3"

// ---------------------------------------------------------------------------
// Audio buffering (paged 32-bit IRAM ring buffers + safe DRAM spill)
// 1 KB of MP3 holds ~64 ms of audio (11x more time per KB than 44.1 kHz PCM),
// so keep PCM at 10 KB (~58 ms) in pure IRAM and give the rest of pure IRAM +
// surplus DRAM to MP3 (~16-18 KB = >1.0 full second of compressed radio!).
// ---------------------------------------------------------------------------
#define MP3_RING_SIZE      (48 * 1024)  // grabs remaining pure IRAM + surplus DRAM
#define PCM_RING_SIZE      (10 * 1024)  // 10 KB (~58 ms at 44.1 kHz stereo) in pure IRAM
#define MP3_PREBUF_BYTES   (6 * 1024)   // pre-buffer up to ~500 ms (clamped to <= half cap)
#define A2DP_SAMPLE_RATE   44100        // ESP-IDF Bluedroid A2DP Source rate

// ---------------------------------------------------------------------------
// Hardware buttons
// Hold BOOT (GPIO0) for 3 s to clear Wi-Fi credentials and enter setup AP.
// ---------------------------------------------------------------------------
#define PIN_BOOT_BTN       0
#define BOOT_RESET_HOLD_MS 3000
