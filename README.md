<p align="center">
  <img src="docs/logo.png" alt="ESPstreamer" width="380">
</p>

# ESPstreamer

Wi-Fi internet radio streamer for **ESP32** that decodes live **MP3** and **AAC-LC** streams and plays them directly to **Classic Bluetooth A2DP** speakers and headsets — complete with a built-in web dashboard and Wi-Fi provisioning portal.

## Features

- **Wi-Fi Setup Portal (`/cfg`):** Stores Wi-Fi credentials in NVS. If unconfigured (or if you hold `BOOT` / GPIO0 for 3 seconds), opens the `ESPstreamer-Setup` fallback AP.
- **Classic Bluetooth A2DP Source (`ESPstreamer`):**
  - Discoverable over Classic Bluetooth once Wi-Fi connects.
  - Built-in Classic BT scanner with Class-of-Device + EIR UUID audio/headset detection, sequential HCI remote-name lookup, search/filter pills, and optional NVS-persisted auto-reconnect.
- **MP3 & AAC-LC Streaming:**
  - Powered by fixed-point `DevLab_LibHelix` (MP3 + AAC-LC without the 50 KB SBR overhead).
  - Live **Stream Rate** dropdown (`128 kbps MP3`, `96 kbps AAC`, or any custom HTTP MP3/AAC URL) — hot-swaps decoders on the fly without rebooting.
  - Fixed-point stereo resampler (e.g. `48 kHz → 44.1 kHz` for A2DP) and volume control.
- **Paged 32-bit IRAM Ring Buffers:**
  - Uses unused ESP32 pure 32-bit IRAM (`0x40080000–0x4009FFFF`) with strict 32-bit aligned word accesses for the PCM & stream buffers, freeing DMA DRAM for Wi-Fi and Bluedroid.
- **Web Dashboard (`http://espstreamer.local`):**
  - Live codec/bitrate, stream & PCM buffer meters, free heap & underrun counters, volume slider, pause/resume, stream rate selector, and Bluetooth device manager.
- **Web OTA Updates (GitHub Releases + Manual `.bin`):**
  - Dual-OTA 4 MB partition layout (`ota_0` + `ota_1`, 1.94 MB per slot).
  - **GitHub Releases:** Click **Check for Latest Release** in the dashboard's **Firmware Update (OTA)** card, then **Update from GitHub** for one-click HTTPS flashing from `jordancrubin/ESPstreamer` (configurable via `GITHUB_REPO` in [src/config.h](src/config.h)). Pushing a `v*` git tag automatically builds and attaches `ESPstreamer-vX.Y.Z.bin` via [.github/workflows/release.yml](.github/workflows/release.yml).
  - **Manual file upload:** Upload `.pio/build/esp32dev/firmware.bin` directly from the dashboard or via `curl`:
    ```bash
    curl -F "file=@.pio/build/esp32dev/firmware.bin" http://espstreamer.local/api/v1/ota
    ```

## Hardware Requirements

- **Original ESP32** (ESP32-D0WD / WROOM / **WROVER** recommended) — Classic Bluetooth A2DP is **not** supported on ESP32-S2, S3, C3, or C6 (BLE only).
- **Wi-Fi Tip:** Because ESP32 shares a single 2.4 GHz radio between Wi-Fi and Classic Bluetooth, keeping Wi-Fi RSSI strong (`-50` to `-65 dBm`) gives the cleanest playback. Boards with PSRAM (ESP32-WROVER) or an external antenna provide extra margin.

## Build & Flash (PlatformIO)

```bash
# Build
pio run -e esp32dev

# Flash over USB serial (adjust upload_port in platformio.ini if needed)
pio run -e esp32dev -t upload

# Serial monitor (115200 baud)
pio device monitor -e esp32dev
```

### Serial Console Commands

`status` | `heap` | `btscan` | `btconnect <MAC>` | `btdisc` | `url <URL>` | `vol <0-100>` | `resetwifi` | `reboot`

## Configuration

Edit defaults in [src/config.h](src/config.h):

- `WIFI_HOSTNAME` — mDNS hostname (`espstreamer` → `http://espstreamer.local`)
- `AP_FALLBACK_SSID` — fallback setup AP (`ESPstreamer-Setup`)
- `BT_DEVICE_NAME` — Bluetooth Classic device name (`ESPstreamer`)
- `DEFAULT_STREAM_URL` — initial radio stream URL

## License

This project is licensed under the **GNU General Public License v3.0** — see [LICENSE](LICENSE) for details.
