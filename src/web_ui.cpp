/*
web_ui.cpp - ESPstreamer
Web dashboard and JSON control API (built-in ESP32 WebServer).
*/
#include "web_ui.h"
#include "web_index_gz.h"
#include "web_logo_webp.h"
#include "config.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_coexist.h>
#include <esp_heap_caps.h>
#include <ArduinoJson.h>

void WebUi::handleIndex() {
  if (WiFi.status() != WL_CONNECTED && wifi_->isApActive() && !server_->hasArg("dash")) {
    server_->sendHeader("Location", "/cfg");
    server_->send(302, "text/plain", "");
    return;
  }
  const size_t total = sizeof(INDEX_HTML_GZ);
  server_->sendHeader("Content-Encoding", "gzip");
  server_->sendHeader("Cache-Control", "no-cache");
  server_->setContentLength(total);
  server_->send(200, "text/html; charset=utf-8", "");

  WiFiClient client = server_->client();
  size_t off = 0;
  uint32_t lastProgress = millis();
  while (off < total && client.connected()) {
    size_t chunk = (total - off) > 512 ? 512 : (total - off);
    size_t w = client.write(INDEX_HTML_GZ + off, chunk);
    if (w > 0) {
      off += w;
      lastProgress = millis();
    }
    else {
      if (millis() - lastProgress > 4000) break;
      delay(5);
    }
  }
}

static void jsonEscapeInto(char* dst, size_t dstSz, const char* src) {
  size_t j = 0;
  for (size_t i = 0; src && src[i] && j + 2 < dstSz; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c == '"' || c == '\\') { dst[j++] = '\\'; dst[j++] = (char)c; }
    else if (c >= 0x20 && c < 0x7F) { dst[j++] = (char)c; }
  }
  dst[j] = 0;
}

void WebUi::handleStatus() {
  // Transient heap scratch avoids both 2.6 KB loopTask stack usage AND 2.6 KB
  // permanent .bss DRAM consumption while streaming!
  struct StatusScratch {
    char buf[1088];
    char ssidE[40], ipE[18], apIpE[18];
    char pName[36], pMac[18], sName[36], sMac[18], pNameE[48], sNameE[48];
    char urlE[160], effE[160], staE[48], stTxtE[48], repoE[112];
    RadioStreamStatus st;
  };
  StatusScratch* sc = new (std::nothrow) StatusScratch();
  if (!sc) {
    server_->send(503, "application/json", "{\"error\":\"low memory\"}");
    return;
  }

  bool wConn = (WiFi.status() == WL_CONNECTED);
  jsonEscapeInto(sc->ssidE, sizeof(sc->ssidE), wConn ? WiFi.SSID().c_str() : "");
  jsonEscapeInto(sc->ipE, sizeof(sc->ipE), wConn ? WiFi.localIP().toString().c_str() : "");
  jsonEscapeInto(sc->apIpE, sizeof(sc->apIpE), WiFi.softAPIP().toString().c_str());

  bt_->getPeerInfo(sc->pName, sizeof(sc->pName), sc->pMac, sizeof(sc->pMac));
  bt_->getSavedPeerInfo(sc->sName, sizeof(sc->sName), sc->sMac, sizeof(sc->sMac));
  jsonEscapeInto(sc->pNameE, sizeof(sc->pNameE), sc->pName);
  jsonEscapeInto(sc->sNameE, sizeof(sc->sNameE), sc->sName);

  sc->st = radio_->getStatus();
  jsonEscapeInto(sc->urlE, sizeof(sc->urlE), sc->st.streamUrl);
  jsonEscapeInto(sc->effE, sizeof(sc->effE), sc->st.effectiveUrl);
  jsonEscapeInto(sc->staE, sizeof(sc->staE), sc->st.stationName);
  jsonEscapeInto(sc->stTxtE, sizeof(sc->stTxtE), sc->st.stateText);
  jsonEscapeInto(sc->repoE, sizeof(sc->repoE), otaRepo_);

  const esp_partition_t* runningPart = esp_ota_get_running_partition();
  const char* partLabel = runningPart ? runningPart->label : "unknown";

  int n = snprintf(
      sc->buf, sizeof(sc->buf),
      "{\"fw\":\"%s\",\"partition\":\"%s\",\"ota_repo\":\"%s\",\"uptime_s\":%lu,\"free_heap\":%u,"
      "\"wifi\":{\"connected\":%s,\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,"
      "\"ap_active\":%s,\"ap_ssid\":\"%s\",\"ap_ip\":\"%s\"},"
      "\"bt\":{\"device_name\":\"%s\",\"started\":%s,\"state\":\"%s\","
      "\"connected\":%s,\"streaming\":%s,\"scanning\":%s,"
      "\"peer_name\":\"%s\",\"peer_mac\":\"%s\",\"saved_name\":\"%s\",\"saved_mac\":\"%s\","
      "\"auto_reconnect\":%s,\"underruns\":%u,\"bytes_out\":%u},"
      "\"stream\":{\"running\":%s,\"connected\":%s,\"buffering\":%s,\"paused\":%s,"
      "\"volume\":%u,\"codec\":\"%s\",\"sample_rate\":%d,\"bitrate_kbps\":%d,\"channels\":%d,"
      "\"mp3_buf\":%u,\"mp3_cap\":%u,\"pcm_buf\":%u,\"pcm_cap\":%u,"
      "\"frames_decoded\":%u,\"reconnects\":%u,\"url\":\"%s\",\"effective_url\":\"%s\","
      "\"station\":\"%s\",\"state_text\":\"%s\"}}",
      FW_VERSION, partLabel, sc->repoE, (unsigned long)(millis() / 1000), (unsigned)ESP.getFreeHeap(),
      wConn ? "true" : "false", sc->ssidE, sc->ipE, wConn ? (int)WiFi.RSSI() : 0,
      wifi_->isApActive() ? "true" : "false", AP_FALLBACK_SSID, sc->apIpE,
      BT_DEVICE_NAME, bt_->isStarted() ? "true" : "false", bt_->stateText(),
      bt_->isConnected() ? "true" : "false", bt_->isStreaming() ? "true" : "false",
      bt_->isScanning() ? "true" : "false",
      sc->pNameE, sc->pMac, sc->sNameE, sc->sMac,
      bt_->autoReconnect() ? "true" : "false",
      (unsigned)bt_->underruns(), (unsigned)bt_->bytesDelivered(),
      sc->st.running ? "true" : "false", sc->st.connected ? "true" : "false",
      sc->st.buffering ? "true" : "false", sc->st.paused ? "true" : "false",
      (unsigned)sc->st.volume, sc->st.codec[0] ? sc->st.codec : "MP3",
      sc->st.sampleRate, sc->st.bitrateKbps, sc->st.channels,
      (unsigned)sc->st.mp3BufBytes, (unsigned)sc->st.mp3BufCap,
      (unsigned)sc->st.pcmBufBytes, (unsigned)sc->st.pcmBufCap,
      (unsigned)sc->st.framesDecoded, (unsigned)sc->st.reconnects,
      sc->urlE, sc->effE, sc->staE, sc->stTxtE);

  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(sc->buf)) n = (int)sizeof(sc->buf) - 1;
  server_->send(200, "application/json", sc->buf);
  delete sc;
}

void WebUi::handleBtDevices() {
  String out;
  out.reserve(1024);
  bt_->appendScanJson(out);
  server_->send(200, "application/json", out);
}

void WebUi::handleOtaUpload() {
  HTTPUpload& upload = server_->upload();

  if (upload.status == UPLOAD_FILE_START) {
    otaActive_ = true;
    otaOk_     = false;
    otaBytes_  = 0;
    otaErr_[0] = 0;

    Serial.printf("[ota] upload start: \"%s\" (freeHeap=%u)\n",
                  upload.filename.c_str(), (unsigned)ESP.getFreeHeap());

    // Stop radio streaming & Bluetooth first so Wi-Fi gets full 2.4 GHz airtime
    // and ~55-60 KB of RAM stays free during flash erase/write.
    if (radio_ && radio_->isRunning()) {
      radio_->stop();
    }
    if (bt_) {
      bt_->setPrebufferReady(false);
      bt_->stopScan();
      bt_->disconnect();
    }
    esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
    delay(120);

    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      snprintf(otaErr_, sizeof(otaErr_), "Update.begin failed: %s", Update.errorString());
      Serial.printf("[ota] %s\n", otaErr_);
      return;
    }
    Serial.printf("[ota] flash slot ready (freeHeap=%u)\n", (unsigned)ESP.getFreeHeap());
  }
  else if (upload.status == UPLOAD_FILE_WRITE) {
    if (otaErr_[0] != 0) return;
    if (upload.currentSize > 0) {
      size_t written = Update.write(upload.buf, upload.currentSize);
      if (written != upload.currentSize) {
        snprintf(otaErr_, sizeof(otaErr_), "Write failed at %u B: %s",
                 (unsigned)otaBytes_, Update.errorString());
        Serial.printf("[ota] %s\n", otaErr_);
        Update.abort();
        return;
      }
      otaBytes_ += written;
      yield();
    }
  }
  else if (upload.status == UPLOAD_FILE_END) {
    if (otaErr_[0] != 0) return;
    if (otaBytes_ == 0) {
      snprintf(otaErr_, sizeof(otaErr_), "Empty firmware file");
      Update.abort();
      return;
    }
    if (Update.end(true)) {
      otaOk_ = true;
      Serial.printf("[ota] SUCCESS: wrote %u bytes — rebooting into new slot!\n",
                    (unsigned)otaBytes_);
    }
    else {
      snprintf(otaErr_, sizeof(otaErr_), "Update.end failed: %s", Update.errorString());
      Serial.printf("[ota] %s\n", otaErr_);
    }
  }
  else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    otaActive_ = false;
    otaOk_     = false;
    snprintf(otaErr_, sizeof(otaErr_), "Upload aborted");
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
    Serial.println("[ota] upload aborted by client");
  }
}

void WebUi::handleOtaDone() {
  server_->sendHeader("Connection", "close");
  if (otaOk_) {
    char resp[128];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"bytes\":%u,\"rebooting\":true}",
             (unsigned)otaBytes_);
    server_->send(200, "application/json", resp);
    if (rebootFn_) rebootFn_(800);
  }
  else {
    otaActive_ = false;
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
    char errEsc[128];
    jsonEscapeInto(errEsc, sizeof(errEsc), otaErr_[0] ? otaErr_ : "OTA update failed");
    char resp[192];
    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", errEsc);
    server_->send(400, "application/json", resp);
  }
}

void WebUi::loadOtaPrefs() {
  Preferences prefs;
  String saved = GITHUB_REPO;
  if (prefs.begin("ota", true)) {
    saved = prefs.getString("repo", GITHUB_REPO);
    prefs.end();
  }
  strncpy(otaRepo_, saved.c_str(), sizeof(otaRepo_) - 1);
  otaRepo_[sizeof(otaRepo_) - 1] = 0;
}

void WebUi::handleOtaRepo() {
  DynamicJsonDocument doc(256);
  if (deserializeJson(doc, server_->arg("plain"))) {
    server_->send(400, "application/json", "{\"ok\":false,\"error\":\"bad JSON\"}");
    return;
  }
  String r = doc["repo"] | "";
  r.trim();
  // Strip leading https://github.com/ if user pasted a full repo URL
  if (r.startsWith("https://github.com/")) r = r.substring(19);
  else if (r.startsWith("http://github.com/")) r = r.substring(18);
  while (r.endsWith("/")) r.remove(r.length() - 1);
  if (r.endsWith(".git")) r.remove(r.length() - 4);
  if (r.length() >= sizeof(otaRepo_)) {
    server_->send(400, "application/json", "{\"ok\":false,\"error\":\"repo too long\"}");
    return;
  }
  strncpy(otaRepo_, r.c_str(), sizeof(otaRepo_) - 1);
  otaRepo_[sizeof(otaRepo_) - 1] = 0;
  Preferences prefs;
  if (prefs.begin("ota", false)) {
    prefs.putString("repo", otaRepo_);
    prefs.end();
  }
  Serial.printf("[ota] GitHub repo saved: \"%s\"\n", otaRepo_);
  server_->send(200, "application/json", "{\"ok\":true}");
}

void WebUi::handleOtaStatus() {
  char errE[144];
  jsonEscapeInto(errE, sizeof(errE), otaErr_);
  size_t w = otaBytes_;
  size_t t = otaTotal_;
  unsigned pct = (t > 0) ? (unsigned)((uint64_t)w * 100ULL / (uint64_t)t) : 0;
  if (pct > 100) pct = 100;
  char resp[320];
  snprintf(resp, sizeof(resp),
           "{\"active\":%s,\"ok\":%s,\"rebooting\":%s,\"written\":%u,\"total\":%u,\"pct\":%u,\"state\":\"%s\",\"error\":\"%s\"}",
           otaActive_ ? "true" : "false",
           otaOk_ ? "true" : "false",
           otaRebooting_ ? "true" : "false",
           (unsigned)w, (unsigned)t, pct, otaState_, errE);
  server_->send(200, "application/json", resp);
}

void WebUi::handleOtaUrl() {
  if (otaActive_) {
    server_->send(409, "application/json", "{\"ok\":false,\"error\":\"OTA already in progress\"}");
    return;
  }
  DynamicJsonDocument doc(768);
  if (deserializeJson(doc, server_->arg("plain"))) {
    server_->send(400, "application/json", "{\"ok\":false,\"error\":\"bad JSON\"}");
    return;
  }
  const char* url = doc["url"] | "";
  if (strlen(url) < 12 || strlen(url) >= sizeof(otaUrl_) ||
      (strncasecmp(url, "https://", 8) != 0 && strncasecmp(url, "http://", 7) != 0)) {
    server_->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid firmware URL\"}");
    return;
  }

  strncpy(otaUrl_, url, sizeof(otaUrl_) - 1);
  otaUrl_[sizeof(otaUrl_) - 1] = 0;
  otaActive_    = true;
  otaOk_        = false;
  otaRebooting_ = false;
  otaBytes_     = 0;
  otaTotal_     = 0;
  otaErr_[0]    = 0;
  strncpy(otaState_, "preparing", sizeof(otaState_) - 1);

  BaseType_t ok = xTaskCreatePinnedToCore(
      otaUrlTaskTrampoline, "ota_url", 8192, this, 2, &otaTask_, 1);
  if (ok != pdPASS) {
    otaActive_ = false;
    strncpy(otaState_, "error", sizeof(otaState_) - 1);
    strncpy(otaErr_, "failed to start OTA task", sizeof(otaErr_) - 1);
    server_->send(500, "application/json", "{\"ok\":false,\"error\":\"failed to start OTA task\"}");
    return;
  }

  server_->send(200, "application/json", "{\"ok\":true,\"started\":true}");
}

void WebUi::otaUrlTaskTrampoline(void* arg) {
  static_cast<WebUi*>(arg)->runOtaUrlTask();
}

void WebUi::runOtaUrlTask() {
  Serial.printf("[ota-url] starting download from: %s\n", otaUrl_);
  strncpy(otaState_, "preparing", sizeof(otaState_) - 1);

  // Stop Radio, mDNS, and Classic BT stack so Wi-Fi + mbedTLS have ~140 KB DMA DRAM!
  if (radio_ && radio_->isRunning()) {
    radio_->stop();
  }
  MDNS.end();
  if (bt_) {
    bt_->shutdownForOta();
  }
  esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
  vTaskDelay(pdMS_TO_TICKS(150));

  Serial.printf("[ota-url] ready for HTTPS (freeHeap=%u, freeDma=%u)\n",
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT));

  bool isHttps = (strncasecmp(otaUrl_, "https://", 8) == 0);
  WiFiClient* plainClient = nullptr;
  WiFiClientSecure* secClient = nullptr;
  HTTPClient http;
  http.setReuse(false);
  http.setTimeout(15000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setRedirectLimit(6);
  http.setUserAgent("ESPstreamer/" FW_VERSION);

  bool began = false;
  if (isHttps) {
    secClient = new WiFiClientSecure();
    if (secClient) {
      secClient->setInsecure();
      secClient->setHandshakeTimeout(15);
      began = http.begin(*secClient, otaUrl_);
    }
  }
  else {
    plainClient = new WiFiClient();
    if (plainClient) {
      began = http.begin(*plainClient, otaUrl_);
    }
  }

  auto failOta = [&](const char* msg) {
    Serial.printf("[ota-url] ERROR: %s\n", msg);
    strncpy(otaErr_, msg, sizeof(otaErr_) - 1);
    otaErr_[sizeof(otaErr_) - 1] = 0;
    strncpy(otaState_, "error", sizeof(otaState_) - 1);
    Update.abort();
    http.end();
    delete secClient;
    delete plainClient;
    // Reboot after 4 s so the dashboard shows the error and BT restarts cleanly.
    if (rebootFn_) rebootFn_(4000);
    otaTask_ = nullptr;
    vTaskDelete(nullptr);
  };

  if (!began) {
    failOta("HTTPClient begin failed");
    return;
  }

  strncpy(otaState_, "downloading", sizeof(otaState_) - 1);
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    char msg[96];
    snprintf(msg, sizeof(msg), "HTTP GET failed (code %d)", code);
    failOta(msg);
    return;
  }

  int contentLen = http.getSize();
  otaTotal_ = (contentLen > 0) ? (size_t)contentLen : 0;
  Serial.printf("[ota-url] HTTP 200 OK, size=%d bytes\n", contentLen);

  if (contentLen > 0 && contentLen < 65536) {
    failOta("File too small to be ESP32 firmware");
    return;
  }

  if (!Update.begin(contentLen > 0 ? (size_t)contentLen : UPDATE_SIZE_UNKNOWN, U_FLASH)) {
    char msg[96];
    snprintf(msg, sizeof(msg), "Update.begin: %s", Update.errorString());
    failOta(msg);
    return;
  }

  strncpy(otaState_, "flashing", sizeof(otaState_) - 1);
  WiFiClient* stream = http.getStreamPtr();
  uint8_t* buf = new (std::nothrow) uint8_t[2048];
  if (!buf) {
    failOta("OOM allocating OTA chunk buffer");
    return;
  }
  uint32_t lastDataMs = millis();

  while (http.connected() || stream->available() > 0) {
    size_t avail = (size_t)stream->available();
    if (avail > 0) {
      size_t toRead = avail > 2048 ? 2048 : avail;
      int n = stream->readBytes(buf, toRead);
      if (n > 0) {
        size_t w = Update.write(buf, (size_t)n);
        if (w != (size_t)n) {
          delete[] buf;
          char msg[96];
          snprintf(msg, sizeof(msg), "Flash write failed: %s", Update.errorString());
          failOta(msg);
          return;
        }
        otaBytes_ += w;
        lastDataMs = millis();
        if (otaTotal_ > 0 && otaBytes_ >= otaTotal_) break;
      }
      vTaskDelay(1);
    }
    else {
      if (otaTotal_ > 0 && otaBytes_ >= otaTotal_) break;
      if (millis() - lastDataMs > 15000) {
        delete[] buf;
        failOta("Download stalled (>15 s timeout)");
        return;
      }
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  delete[] buf;

  if (otaBytes_ == 0 || (otaTotal_ > 0 && otaBytes_ != otaTotal_)) {
    char msg[96];
    snprintf(msg, sizeof(msg), "Incomplete download (%u / %u B)",
             (unsigned)otaBytes_, (unsigned)otaTotal_);
    failOta(msg);
    return;
  }

  if (!Update.end(true)) {
    char msg[96];
    snprintf(msg, sizeof(msg), "Update.end: %s", Update.errorString());
    failOta(msg);
    return;
  }

  otaOk_        = true;
  otaRebooting_ = true;
  strncpy(otaState_, "rebooting", sizeof(otaState_) - 1);
  Serial.printf("[ota-url] SUCCESS: flashed %u bytes from GitHub — rebooting!\n",
                (unsigned)otaBytes_);

  http.end();
  delete secClient;
  delete plainClient;

  if (rebootFn_) rebootFn_(1500);
  otaTask_ = nullptr;
  vTaskDelete(nullptr);
}

void WebUi::attach(WebServer& server, WifiSetup& wifi, BtAudio& bt,
                   RadioStream& radio, void (*rebootFn)(uint32_t delayMs)) {
  server_   = &server;
  wifi_     = &wifi;
  bt_       = &bt;
  radio_    = &radio;
  rebootFn_ = rebootFn;

  loadOtaPrefs();

  server.on("/", HTTP_GET, [this]() { handleIndex(); });
  server.on("/logo.webp", HTTP_GET, [this]() {
    const size_t total = sizeof(LOGO_WEBP);
    server_->sendHeader("Cache-Control", "public, max-age=86400");
    server_->setContentLength(total);
    server_->send(200, "image/webp", "");
    WiFiClient client = server_->client();
    size_t off = 0;
    uint32_t lastProgress = millis();
    while (off < total && client.connected()) {
      size_t chunk = (total - off) > 512 ? 512 : (total - off);
      size_t w = client.write(LOGO_WEBP + off, chunk);
      if (w > 0) { off += w; lastProgress = millis(); }
      else {
        if (millis() - lastProgress > 4000) break;
        delay(5);
      }
    }
  });
  server.on("/api/v1/status", HTTP_GET, [this]() { handleStatus(); });

  server.on("/api/v1/stream/url", HTTP_POST, [this]() {
    DynamicJsonDocument doc(384);
    if (deserializeJson(doc, server_->arg("plain"))) {
      server_->send(400, "application/json", "{\"ok\":false,\"error\":\"bad JSON\"}");
      return;
    }
    const char* u = doc["url"] | "";
    if (!u[0]) {
      server_->send(400, "application/json", "{\"ok\":false,\"error\":\"empty url\"}");
      return;
    }
    radio_->setUrl(u);
    server_->send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/v1/stream/volume", HTTP_POST, [this]() {
    DynamicJsonDocument doc(128);
    if (deserializeJson(doc, server_->arg("plain"))) {
      server_->send(400, "application/json", "{\"ok\":false}");
      return;
    }
    int v = doc["volume"] | 85;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    radio_->setVolume((uint8_t)v);
    server_->send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/v1/stream/pause", HTTP_POST, [this]() {
    DynamicJsonDocument doc(128);
    if (deserializeJson(doc, server_->arg("plain"))) {
      server_->send(400, "application/json", "{\"ok\":false}");
      return;
    }
    radio_->setPaused(doc["paused"] | false);
    server_->send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/v1/bt/scan", HTTP_POST, [this]() {
    bool ok = bt_->startScan();
    server_->send(ok ? 200 : 500, "application/json",
                  ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server.on("/api/v1/bt/devices", HTTP_GET, [this]() { handleBtDevices(); });

  server.on("/api/v1/bt/connect", HTTP_POST, [this]() {
    DynamicJsonDocument doc(256);
    if (deserializeJson(doc, server_->arg("plain"))) {
      server_->send(400, "application/json", "{\"ok\":false}");
      return;
    }
    const char* mac  = doc["mac"] | "";
    const char* name = doc["name"] | "";
    bool ok = bt_->connectToMac(mac, name);
    server_->send(ok ? 200 : 400, "application/json",
                  ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server.on("/api/v1/bt/disconnect", HTTP_POST, [this]() {
    bt_->disconnect();
    server_->send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/v1/bt/autoreconnect", HTTP_POST, [this]() {
    DynamicJsonDocument doc(128);
    if (deserializeJson(doc, server_->arg("plain"))) {
      server_->send(400, "application/json", "{\"ok\":false}");
      return;
    }
    bt_->setAutoReconnect(doc["enabled"] | false);
    server_->send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/api/v1/system/reboot", HTTP_POST, [this]() {
    server_->send(200, "application/json", "{\"ok\":true}");
    if (rebootFn_) rebootFn_(400);
  });

  server.on("/api/v1/ota", HTTP_POST,
            [this]() { handleOtaDone(); },
            [this]() { handleOtaUpload(); });
  server.on("/api/v1/ota/url", HTTP_POST, [this]() { handleOtaUrl(); });
  server.on("/api/v1/ota/status", HTTP_GET, [this]() { handleOtaStatus(); });
  server.on("/api/v1/ota/repo", HTTP_POST, [this]() { handleOtaRepo(); });

  Serial.println("[web] dashboard + API + OTA (/api/v1/ota, /api/v1/ota/url) attached");
}
