/*
bt_audio.cpp - ESPstreamer
Classic Bluetooth A2DP Source ("ESPstreamer") with broad device discovery,
headset/speaker/wearable CoD + EIR UUID detection, and HCI remote-name lookup.
*/
#include "bt_audio.h"
#include "config.h"

#include <esp_bt.h>
#include <esp_bt_main.h>
#include <esp_bt_device.h>
#include <Preferences.h>
#include <cstring>

// Override Arduino-ESP32's weak btInUse() so initArduino() does NOT release
// Classic Bluetooth controller DRAM before BtAudio::begin() runs.
extern "C" bool btInUse() { return true; }

BtAudio* BtAudio::s_inst_ = nullptr;

// ---------------------------------------------------------------------------
// MAC & CoD helpers
// ---------------------------------------------------------------------------
void BtAudio::formatBda(const uint8_t bda[6], char out[18]) {
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
           bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
}

bool BtAudio::parseBda(const char* macStr, uint8_t out[6]) {
  if (!macStr) return false;
  unsigned int b[6];
  if (sscanf(macStr, "%x:%x:%x:%x:%x:%x",
             &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
    return false;
  }
  for (int i = 0; i < 6; i++) {
    if (b[i] > 0xFF) return false;
    out[i] = static_cast<uint8_t>(b[i]);
  }
  return true;
}

const char* BtAudio::codKindLabel(uint32_t cod, bool isAudio) {
  uint32_t major = esp_bt_gap_get_cod_major_dev(cod);
  uint32_t minor = esp_bt_gap_get_cod_minor_dev(cod);
  if (major == ESP_BT_COD_MAJOR_DEV_AV) {
    switch (minor) {
      case 0x01: return "Headset";
      case 0x02: return "Hands-Free";
      case 0x04: return "Microphone";
      case 0x05: return "Speaker";
      case 0x06: return "Headphones";
      case 0x07: return "Portable Audio";
      case 0x08: return "Car Audio";
      case 0x0A: return "HiFi Audio";
      default:   return "Audio";
    }
  }
  if (major == ESP_BT_COD_MAJOR_DEV_WEARABLE) return "Wearable";
  if (isAudio) return "Audio";
  if (major == ESP_BT_COD_MAJOR_DEV_PHONE) return "Phone";
  if (major == ESP_BT_COD_MAJOR_DEV_COMPUTER) return "Computer";
  if (major == ESP_BT_COD_MAJOR_DEV_PERIPHERAL) return "Peripheral";
  return "Device";
}

static bool eirHasAudioUuid(uint8_t* eir) {
  static const esp_bt_eir_type_t types[2] = {
    ESP_BT_EIR_TYPE_CMPL_16BITS_UUID,
    ESP_BT_EIR_TYPE_INCMPL_16BITS_UUID
  };
  for (int t = 0; t < 2; t++) {
    uint8_t len = 0;
    uint8_t* data = esp_bt_gap_resolve_eir_data(eir, types[t], &len);
    if (!data || len < 2) continue;
    for (uint8_t i = 0; i + 1 < len; i += 2) {
      uint16_t uuid = (uint16_t)data[i] | ((uint16_t)data[i + 1] << 8);
      // A2DP Sink (0x110B), Headset (0x1108), Hands-Free (0x111E),
      // A2DP (0x110D), AVRCP (0x110E), Headset HS (0x1131)
      if (uuid == 0x110B || uuid == 0x1108 || uuid == 0x111E ||
          uuid == 0x110D || uuid == 0x110E || uuid == 0x1131) {
        return true;
      }
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// NVS saved peer / auto-reconnect
// ---------------------------------------------------------------------------
void BtAudio::loadPrefs() {
  Preferences prefs;
  if (!prefs.begin("bt", true)) return;
  autoReconnect_ = prefs.getBool("autorec", false);
  String mac = prefs.getString("mac", "");
  String name = prefs.getString("name", "");
  prefs.end();

  if (parseBda(mac.c_str(), savedBda_)) {
    hasSavedPeer_ = true;
    strncpy(savedName_, name.c_str(), sizeof(savedName_) - 1);
    savedName_[sizeof(savedName_) - 1] = 0;
    Serial.printf("[bt] saved peer: \"%s\" (%s) auto_reconnect=%s\n",
                  savedName_[0] ? savedName_ : "Unknown", mac.c_str(),
                  autoReconnect_ ? "on" : "off");
  }
}

void BtAudio::savePeer(const uint8_t bda[6], const char* name) {
  char mac[18];
  formatBda(bda, mac);
  xSemaphoreTake(lock_, portMAX_DELAY);
  memcpy(savedBda_, bda, 6);
  hasSavedPeer_ = true;
  if (name && name[0]) {
    strncpy(savedName_, name, sizeof(savedName_) - 1);
    savedName_[sizeof(savedName_) - 1] = 0;
  }
  xSemaphoreGive(lock_);

  Preferences prefs;
  if (prefs.begin("bt", false)) {
    prefs.putString("mac", mac);
    if (name && name[0]) prefs.putString("name", name);
    prefs.end();
  }
}

void BtAudio::setAutoReconnect(bool enabled) {
  autoReconnect_ = enabled;
  Preferences prefs;
  if (prefs.begin("bt", false)) {
    prefs.putBool("autorec", enabled);
    prefs.end();
  }
  Serial.printf("[bt] auto-reconnect -> %s\n", enabled ? "on" : "off");
}

void BtAudio::clearSavedPeer() {
  xSemaphoreTake(lock_, portMAX_DELAY);
  hasSavedPeer_ = false;
  memset(savedBda_, 0, sizeof(savedBda_));
  savedName_[0] = 0;
  xSemaphoreGive(lock_);

  Preferences prefs;
  if (prefs.begin("bt", false)) {
    prefs.remove("mac");
    prefs.remove("name");
    prefs.end();
  }
}

// ---------------------------------------------------------------------------
// Init Classic Bluetooth A2DP Source
// ---------------------------------------------------------------------------
bool BtAudio::begin(SpscRingBuffer* pcmRing) {
  if (started_) return true;
  pcmRing_ = pcmRing;
  if (!lock_) lock_ = xSemaphoreCreateMutex();
  s_inst_ = this;

  loadPrefs();

  Serial.printf("[bt] initializing Classic BT A2DP Source \"%s\" (free heap=%u)...\n",
                BT_DEVICE_NAME, (unsigned)ESP.getFreeHeap());

  // Release unused BLE controller DRAM (~35 KB) before starting Classic BT.
  esp_err_t err = esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    Serial.printf("[bt] BLE mem release note: 0x%x\n", (unsigned)err);
  }

  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE) {
    esp_bt_controller_config_t btCfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    btCfg.mode = ESP_BT_MODE_CLASSIC_BT;
    err = esp_bt_controller_init(&btCfg);
    if (err != ESP_OK) {
      Serial.printf("[bt] controller init failed: 0x%x\n", (unsigned)err);
      return false;
    }
  }
  if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED) {
    err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
    if (err != ESP_OK) {
      Serial.printf("[bt] controller enable failed: 0x%x\n", (unsigned)err);
      return false;
    }
  }

  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_UNINITIALIZED) {
    err = esp_bluedroid_init();
    if (err != ESP_OK) {
      Serial.printf("[bt] bluedroid init failed: 0x%x\n", (unsigned)err);
      return false;
    }
  }
  if (esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_ENABLED) {
    err = esp_bluedroid_enable();
    if (err != ESP_OK) {
      Serial.printf("[bt] bluedroid enable failed: 0x%x\n", (unsigned)err);
      return false;
    }
  }

  esp_bt_dev_set_device_name(BT_DEVICE_NAME);

  esp_bt_gap_register_callback(gapCallback);
  esp_bt_sp_param_t paramType = ESP_BT_SP_IOCAP_MODE;
  esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
  esp_bt_gap_set_security_param(paramType, &iocap, sizeof(iocap));

  esp_bt_pin_type_t pinType = ESP_BT_PIN_TYPE_FIXED;
  esp_bt_pin_code_t pinCode = {'0', '0', '0', '0'};
  esp_bt_gap_set_pin(pinType, 4, pinCode);

  esp_a2d_register_callback(a2dCallback);
  esp_a2d_source_register_data_callback(dataCallback);
  err = esp_a2d_source_init();
  if (err != ESP_OK) {
    Serial.printf("[bt] a2d_source_init failed: 0x%x\n", (unsigned)err);
    return false;
  }

  esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);

  started_ = true;
  lastAutoReconnMs_ = millis();
  Serial.printf("[bt] ready! Discoverable as \"%s\" (free heap=%u)\n",
                BT_DEVICE_NAME, (unsigned)ESP.getFreeHeap());
  return true;
}

// ---------------------------------------------------------------------------
// Sequential HCI remote-name resolution for unnamed discovered devices
// ---------------------------------------------------------------------------
void BtAudio::stepNameResolution() {
  if (!resolvingNames_.load(std::memory_order_acquire)) return;
  if (scanning_.load(std::memory_order_acquire)) return;

  uint32_t now = millis();
  if (nameReqInFlight_) {
    if (now - nameReqStartMs_ < 2500) return;
    // Timed out waiting for this device's name — move to next.
    nameReqInFlight_ = false;
  }

  // Cap at 12 remote-name queries so post-scan resolution finishes briskly.
  if (nameReqCount_ >= 12) {
    resolvingNames_.store(false, std::memory_order_release);
    Serial.println("[bt] remote name resolution complete");
    return;
  }

  // Pick next unnamed & unqueried device: audio/headset devices first, then strongest RSSI.
  uint8_t nextBda[6] = {0};
  bool found = false;
  xSemaphoreTake(lock_, portMAX_DELAY);
  int bestIdx = -1;
  for (int i = 0; i < scanCount_; i++) {
    if (scanList_[i].name[0] != 0 || scanList_[i].nameQueried) continue;
    if (bestIdx < 0) {
      bestIdx = i;
    }
    else {
      bool curAud  = scanList_[i].isAudio;
      bool bestAud = scanList_[bestIdx].isAudio;
      if ((curAud && !bestAud) ||
          (curAud == bestAud && scanList_[i].rssi > scanList_[bestIdx].rssi)) {
        bestIdx = i;
      }
    }
  }
  if (bestIdx >= 0) {
    scanList_[bestIdx].nameQueried = true;
    memcpy(nextBda, scanList_[bestIdx].bda, 6);
    found = true;
  }
  xSemaphoreGive(lock_);

  if (!found) {
    resolvingNames_.store(false, std::memory_order_release);
    Serial.println("[bt] remote name resolution complete");
    return;
  }

  memcpy(nameReqBda_, nextBda, 6);
  nameReqInFlight_ = true;
  nameReqStartMs_  = now;
  nameReqCount_++;
  esp_err_t err = esp_bt_gap_read_remote_name(nextBda);
  if (err != ESP_OK) {
    nameReqInFlight_ = false;
  }
}

// ---------------------------------------------------------------------------
// Periodic state management (runs in main loop)
// ---------------------------------------------------------------------------
void BtAudio::loop() {
  if (!started_) return;
  uint32_t now = millis();

  stepNameResolution();

  // Safety timeout: if an outbound A2DP connect hangs >12 s without reaching
  // CONNECTED (e.g. speaker off or out of range), cancel it and return to
  // DISCOVERABLE so scanning and future connects never get wedged.
  if (connecting_.load(std::memory_order_acquire) &&
      !connected_.load(std::memory_order_acquire) &&
      connectStartMs_ != 0 && (now - connectStartMs_ >= 12000)) {
    Serial.println("[bt] connect attempt timed out (12s) — cancelling & returning to DISCOVERABLE");
    connecting_.store(false, std::memory_order_release);
    connectStartMs_ = 0;
    lastAutoReconnMs_ = now;
    esp_a2d_source_disconnect(peerBda_);
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
  }

  if (connected_.load(std::memory_order_acquire) &&
      !audioStarted_.load(std::memory_order_acquire)) {
    if (now - connectedAtMs_ >= 250 && now - lastMediaCtrlMs_ >= 1000) {
      lastMediaCtrlMs_ = now;
      if (mediaStartPending_) {
        Serial.println("[bt] sending MEDIA_CTRL_START");
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
      }
      else {
        Serial.println("[bt] checking A2DP source ready...");
        mediaRdyPending_ = true;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
      }
    }
  }

  if (autoReconnect_ && hasSavedPeer_ &&
      !connected_.load(std::memory_order_acquire) &&
      !connecting_.load(std::memory_order_acquire) &&
      !isScanning()) {
    if (now - lastAutoReconnMs_ >= 15000) {
      lastAutoReconnMs_ = now;
      uint8_t bda[6];
      char name[48];
      xSemaphoreTake(lock_, portMAX_DELAY);
      memcpy(bda, savedBda_, 6);
      strncpy(name, savedName_, sizeof(name));
      xSemaphoreGive(lock_);
      char mac[18];
      formatBda(bda, mac);
      Serial.printf("[bt] auto-reconnecting to \"%s\" (%s)...\n",
                    name[0] ? name : "speaker", mac);
      connectToBda(bda, name);
    }
  }
}

// ---------------------------------------------------------------------------
// Discovery & Outbound Connection
// ---------------------------------------------------------------------------
bool BtAudio::startScan() {
  if (!started_) return false;
  if (scanning_.load(std::memory_order_acquire)) return true;

  // Cancel any in-flight outbound connect attempt so paging doesn't block inquiry!
  if (connecting_.load(std::memory_order_acquire)) {
    Serial.println("[bt] cancelling pending connect before scan");
    connecting_.store(false, std::memory_order_release);
    connectStartMs_ = 0;
    esp_a2d_source_disconnect(peerBda_);
    delay(200);
  }

  resolvingNames_.store(false, std::memory_order_release);
  nameReqInFlight_ = false;
  nameReqCount_ = 0;

  xSemaphoreTake(lock_, portMAX_DELAY);
  scanCount_ = 0;
  xSemaphoreGive(lock_);

  // 10 * 1.28 s = ~12.8 s general inquiry window, unlimited responses
  esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);
  if (err != ESP_OK) {
    Serial.printf("[bt] start_discovery failed: 0x%x\n", (unsigned)err);
    return false;
  }
  scanning_.store(true, std::memory_order_release);
  Serial.println("[bt] Classic BT device scan started (~13 s)...");
  return true;
}

void BtAudio::stopScan() {
  if (scanning_.load(std::memory_order_acquire)) {
    esp_bt_gap_cancel_discovery();
    scanning_.store(false, std::memory_order_release);
  }
  if (resolvingNames_.load(std::memory_order_acquire)) {
    resolvingNames_.store(false, std::memory_order_release);
    nameReqInFlight_ = false;
  }
}

bool BtAudio::connectToMac(const char* macStr, const char* knownName) {
  uint8_t bda[6];
  if (!parseBda(macStr, bda)) return false;
  return connectToBda(bda, knownName);
}

bool BtAudio::connectToBda(const uint8_t bda[6], const char* knownName) {
  if (!started_) return false;
  stopScan();

  char mac[18];
  formatBda(bda, mac);

  if (connected_.load(std::memory_order_acquire) ||
      connecting_.load(std::memory_order_acquire)) {
    connecting_.store(false, std::memory_order_release);
    esp_a2d_source_disconnect(peerBda_);
    delay(250);
  }

  xSemaphoreTake(lock_, portMAX_DELAY);
  memcpy(peerBda_, bda, 6);
  if (knownName && knownName[0]) {
    strncpy(peerName_, knownName, sizeof(peerName_) - 1);
    peerName_[sizeof(peerName_) - 1] = 0;
  }
  else {
    peerName_[0] = 0;
    for (int i = 0; i < scanCount_; i++) {
      if (memcmp(scanList_[i].bda, bda, 6) == 0 && scanList_[i].name[0]) {
        strncpy(peerName_, scanList_[i].name, sizeof(peerName_) - 1);
        peerName_[sizeof(peerName_) - 1] = 0;
        break;
      }
    }
  }
  xSemaphoreGive(lock_);

  connecting_.store(true, std::memory_order_release);
  connectStartMs_ = millis();
  Serial.printf("[bt] connecting A2DP Source -> %s (%s)\n",
                mac, peerName_[0] ? peerName_ : "unnamed");
  esp_err_t err = esp_a2d_source_connect(const_cast<uint8_t*>(bda));
  if (err != ESP_OK) {
    connecting_.store(false, std::memory_order_release);
    connectStartMs_ = 0;
    Serial.printf("[bt] a2d_source_connect failed: 0x%x\n", (unsigned)err);
    return false;
  }
  return true;
}

void BtAudio::disconnect() {
  if (!started_) return;
  if (audioStarted_.load(std::memory_order_acquire)) {
    esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_STOP);
  }
  bool wasBusy = connected_.load(std::memory_order_acquire) ||
                 connecting_.load(std::memory_order_acquire);
  connecting_.store(false, std::memory_order_release);
  connectStartMs_ = 0;
  if (wasBusy) {
    esp_a2d_source_disconnect(peerBda_);
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
  }
}

void BtAudio::shutdownForOta() {
  if (!started_) return;
  Serial.println("[bt] shutting down Classic BT stack to free ~73 KB DRAM for HTTPS OTA...");
  stopScan();
  disconnect();
  started_ = false;
  connected_.store(false, std::memory_order_release);
  connecting_.store(false, std::memory_order_release);
  audioStarted_.store(false, std::memory_order_release);
  prebufReady_.store(false, std::memory_order_release);
  delay(150);
  esp_a2d_source_deinit();
  delay(50);
  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
    esp_bluedroid_disable();
  }
  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_INITIALIZED) {
    esp_bluedroid_deinit();
  }
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED) {
    esp_bt_controller_disable();
  }
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) {
    esp_bt_controller_deinit();
  }
  Serial.printf("[bt] BT stack stopped (freeHeap=%u, freeDma=%u)\n",
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
}

// ---------------------------------------------------------------------------
// Static callback trampolines
// ---------------------------------------------------------------------------
void BtAudio::gapCallback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param) {
  if (s_inst_) s_inst_->onGapEvent(event, param);
}

void BtAudio::a2dCallback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param) {
  if (s_inst_) s_inst_->onA2dEvent(event, param);
}

int32_t BtAudio::dataCallback(uint8_t* buf, int32_t len) {
  return s_inst_ ? s_inst_->onDataRequest(buf, len) : 0;
}

// ---------------------------------------------------------------------------
// GAP Events (discovery, pairing, remote names)
// ---------------------------------------------------------------------------
void BtAudio::upsertDiscovered(const uint8_t bda[6], const char* name,
                               int8_t rssi, uint32_t cod, bool isAudio) {
  bool isNew = false;
  xSemaphoreTake(lock_, portMAX_DELAY);
  int idx = -1;
  for (int i = 0; i < scanCount_; i++) {
    if (memcmp(scanList_[i].bda, bda, 6) == 0) {
      idx = i;
      break;
    }
  }
  if (idx < 0) {
    if (scanCount_ < MAX_SCAN_DEVICES) {
      idx = scanCount_++;
    }
    else {
      // Evict the weakest non-audio device so audio/headset devices are never dropped.
      int evict = -1;
      for (int i = 0; i < scanCount_; i++) {
        if (!scanList_[i].isAudio) {
          if (evict < 0 || scanList_[i].rssi < scanList_[evict].rssi) evict = i;
        }
      }
      if (evict < 0 && isAudio) {
        for (int i = 0; i < scanCount_; i++) {
          if (evict < 0 || scanList_[i].rssi < scanList_[evict].rssi) evict = i;
        }
      }
      if (evict < 0 || (!isAudio && scanList_[evict].rssi >= rssi)) {
        xSemaphoreGive(lock_);
        return;
      }
      idx = evict;
    }
    memset(&scanList_[idx], 0, sizeof(scanList_[idx]));
    memcpy(scanList_[idx].bda, bda, 6);
    scanList_[idx].rssi = -127;
    isNew = true;
  }
  if (name && name[0]) {
    strncpy(scanList_[idx].name, name, sizeof(scanList_[idx].name) - 1);
    scanList_[idx].name[sizeof(scanList_[idx].name) - 1] = 0;
  }
  if (rssi > -127) scanList_[idx].rssi = rssi;
  if (cod != 0) scanList_[idx].cod = cod;
  if (isAudio) scanList_[idx].isAudio = true;

  char macLog[18];
  char nameLog[32];
  int8_t rssiLog = scanList_[idx].rssi;
  uint32_t codLog = scanList_[idx].cod;
  bool audLog = scanList_[idx].isAudio;
  formatBda(scanList_[idx].bda, macLog);
  memcpy(nameLog, scanList_[idx].name, sizeof(nameLog));
  xSemaphoreGive(lock_);

  if (isNew || (name && name[0])) {
    Serial.printf("[bt] disc %s rssi=%d cod=0x%06x (%s) name=\"%s\"\n",
                  macLog, (int)rssiLog, (unsigned)codLog,
                  codKindLabel(codLog, audLog), nameLog);
  }
}

void BtAudio::onGapEvent(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param) {
  switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
      char name[36] = {0};
      int8_t rssi = -127;
      uint32_t cod = 0;
      bool isAudio = false;

      for (int i = 0; i < param->disc_res.num_prop; i++) {
        esp_bt_gap_dev_prop_t* p = &param->disc_res.prop[i];
        if (p->type == ESP_BT_GAP_DEV_PROP_RSSI) {
          rssi = *(int8_t*)p->val;
        }
        else if (p->type == ESP_BT_GAP_DEV_PROP_COD) {
          cod = *(uint32_t*)p->val;
          uint32_t major = esp_bt_gap_get_cod_major_dev(cod);
          uint32_t srvc  = esp_bt_gap_get_cod_srvc(cod);
          // Audio/Video (speakers, headsets, headphones, hands-free, car audio),
          // Wearable (earbuds/headsets), or Audio/Rendering/Capturing/Telephony service bits
          if (major == ESP_BT_COD_MAJOR_DEV_AV ||
              major == ESP_BT_COD_MAJOR_DEV_WEARABLE ||
              (srvc & (ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO |
                       ESP_BT_COD_SRVC_CAPTURING | ESP_BT_COD_SRVC_TELEPHONY))) {
            isAudio = true;
          }
        }
        else if (p->type == ESP_BT_GAP_DEV_PROP_BDNAME) {
          size_t l = p->len < sizeof(name) - 1 ? p->len : sizeof(name) - 1;
          memcpy(name, p->val, l);
          name[l] = 0;
        }
        else if (p->type == ESP_BT_GAP_DEV_PROP_EIR) {
          if (eirHasAudioUuid((uint8_t*)p->val)) {
            isAudio = true;
          }
          if (name[0] == 0) {
            uint8_t nlen = 0;
            uint8_t* eirName = esp_bt_gap_resolve_eir_data(
                (uint8_t*)p->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &nlen);
            if (!eirName) {
              eirName = esp_bt_gap_resolve_eir_data(
                  (uint8_t*)p->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &nlen);
            }
            if (eirName && nlen > 0) {
              size_t l = nlen < sizeof(name) - 1 ? nlen : sizeof(name) - 1;
              memcpy(name, eirName, l);
              name[l] = 0;
            }
          }
        }
      }
      upsertDiscovered(param->disc_res.bda, name, rssi, cod, isAudio);
      break;
    }

    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
      if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
        scanning_.store(false, std::memory_order_release);
        Serial.printf("[bt] inquiry stopped: %d device(s) found — resolving unnamed devices...\n",
                      scanCount_);
        bool anyUnnamed = false;
        xSemaphoreTake(lock_, portMAX_DELAY);
        for (int i = 0; i < scanCount_; i++) {
          if (scanList_[i].name[0] == 0 && !scanList_[i].nameQueried) {
            anyUnnamed = true;
            break;
          }
        }
        xSemaphoreGive(lock_);
        if (anyUnnamed) {
          resolvingNames_.store(true, std::memory_order_release);
        }
      }
      else if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STARTED) {
        scanning_.store(true, std::memory_order_release);
      }
      break;

    case ESP_BT_GAP_READ_REMOTE_NAME_EVT: {
      if (nameReqInFlight_ && memcmp(param->read_rmt_name.bda, nameReqBda_, 6) == 0) {
        nameReqInFlight_ = false;
      }
      if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS &&
          param->read_rmt_name.rmt_name[0]) {
        const char* rname = (const char*)param->read_rmt_name.rmt_name;
        char mac[18];
        formatBda(param->read_rmt_name.bda, mac);
        Serial.printf("[bt] resolved name %s -> \"%s\"\n", mac, rname);

        xSemaphoreTake(lock_, portMAX_DELAY);
        // Update matching entry in scanList_
        for (int i = 0; i < scanCount_; i++) {
          if (memcmp(scanList_[i].bda, param->read_rmt_name.bda, 6) == 0) {
            strncpy(scanList_[i].name, rname, sizeof(scanList_[i].name) - 1);
            scanList_[i].name[sizeof(scanList_[i].name) - 1] = 0;
            break;
          }
        }
        // Update active peer name if this is our connected peer
        if (memcmp(peerBda_, param->read_rmt_name.bda, 6) == 0) {
          strncpy(peerName_, rname, sizeof(peerName_) - 1);
          peerName_[sizeof(peerName_) - 1] = 0;
        }
        xSemaphoreGive(lock_);

        if (connected_.load(std::memory_order_acquire) &&
            memcmp(peerBda_, param->read_rmt_name.bda, 6) == 0) {
          savePeer(peerBda_, rname);
        }
      }
      break;
    }

    case ESP_BT_GAP_CFM_REQ_EVT:
      Serial.printf("[bt] SSP pairing confirm (num=%06u) -> auto-accept\n",
                    (unsigned)param->cfm_req.num_val);
      esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
      break;

    case ESP_BT_GAP_PIN_REQ_EVT: {
      Serial.println("[bt] legacy PIN request -> replying 0000");
      esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
      esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
      break;
    }

    case ESP_BT_GAP_AUTH_CMPL_EVT: {
      char mac[18];
      formatBda(param->auth_cmpl.bda, mac);
      if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
        Serial.printf("[bt] paired with \"%s\" (%s)\n",
                      (const char*)param->auth_cmpl.device_name, mac);
      }
      else {
        Serial.printf("[bt] pairing failed with %s (stat=%d)\n",
                      mac, (int)param->auth_cmpl.stat);
      }
      break;
    }

    case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT:
      if (connecting_.load(std::memory_order_acquire) &&
          !connected_.load(std::memory_order_acquire)) {
        Serial.println("[bt] ACL disconnected during connect — returning to DISCOVERABLE");
        connecting_.store(false, std::memory_order_release);
        connectStartMs_ = 0;
        lastAutoReconnMs_ = millis();
        esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
      }
      break;

    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// A2DP Source Events
// ---------------------------------------------------------------------------
void BtAudio::onA2dEvent(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param) {
  switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT: {
      char mac[18];
      formatBda(param->conn_stat.remote_bda, mac);
      switch (param->conn_stat.state) {
        case ESP_A2D_CONNECTION_STATE_CONNECTING:
          connecting_.store(true, std::memory_order_release);
          if (connectStartMs_ == 0) connectStartMs_ = millis();
          xSemaphoreTake(lock_, portMAX_DELAY);
          memcpy(peerBda_, param->conn_stat.remote_bda, 6);
          if (hasSavedPeer_ && memcmp(savedBda_, param->conn_stat.remote_bda, 6) == 0 &&
              peerName_[0] == 0 && savedName_[0] != 0) {
            strncpy(peerName_, savedName_, sizeof(peerName_) - 1);
            peerName_[sizeof(peerName_) - 1] = 0;
          }
          xSemaphoreGive(lock_);
          Serial.printf("[bt] A2DP connecting: %s\n", mac);
          break;

        case ESP_A2D_CONNECTION_STATE_CONNECTED:
          connecting_.store(false, std::memory_order_release);
          connectStartMs_ = 0;
          connected_.store(true, std::memory_order_release);
          audioStarted_.store(false, std::memory_order_release);
          mediaStartPending_ = false;
          mediaRdyPending_   = false;
          connectedAtMs_     = millis();
          lastMediaCtrlMs_   = 0;

          xSemaphoreTake(lock_, portMAX_DELAY);
          if (memcmp(peerBda_, param->conn_stat.remote_bda, 6) != 0) {
            memcpy(peerBda_, param->conn_stat.remote_bda, 6);
            peerName_[0] = 0;
          }
          xSemaphoreGive(lock_);

          Serial.printf("[bt] A2DP CONNECTED: %s\n", mac);
          savePeer(param->conn_stat.remote_bda, peerName_);
          esp_bt_gap_read_remote_name(param->conn_stat.remote_bda);
          mediaRdyPending_ = true;
          esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
          break;

        case ESP_A2D_CONNECTION_STATE_DISCONNECTED:
          connecting_.store(false, std::memory_order_release);
          connectStartMs_ = 0;
          connected_.store(false, std::memory_order_release);
          audioStarted_.store(false, std::memory_order_release);
          rebufHold_.store(false, std::memory_order_release);
          mediaStartPending_ = false;
          mediaRdyPending_   = false;
          lastAutoReconnMs_  = millis();
          Serial.printf("[bt] A2DP DISCONNECTED: %s — discoverable again as \"%s\"\n",
                        mac, BT_DEVICE_NAME);
          esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
          break;

        case ESP_A2D_CONNECTION_STATE_DISCONNECTING:
          Serial.printf("[bt] A2DP disconnecting: %s\n", mac);
          break;
      }
      break;
    }

    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
      if (param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
        mediaRdyPending_ = false;
        if (param->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
          mediaStartPending_ = true;
          Serial.println("[bt] A2DP source ready -> starting media stream");
          esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
        }
      }
      else if (param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_START) {
        if (param->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
          mediaStartPending_ = false;
          audioStarted_.store(true, std::memory_order_release);
          Serial.println("[bt] A2DP media stream STARTED!");
        }
      }
      else if (param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_STOP ||
               param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_SUSPEND) {
        audioStarted_.store(false, std::memory_order_release);
      }
      break;

    case ESP_A2D_AUDIO_STATE_EVT:
      if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
        audioStarted_.store(true, std::memory_order_release);
        // Once media is actively flowing, stop inquiry discoverability scan
        // so background discovery windows don't steal 2.4 GHz radio airtime.
        esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
        Serial.println("[bt] audio state: STARTED");
      }
      else if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_REMOTE_SUSPEND) {
        audioStarted_.store(false, std::memory_order_release);
        Serial.println("[bt] audio state: REMOTE_SUSPEND");
      }
      else if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STOPPED) {
        audioStarted_.store(false, std::memory_order_release);
        Serial.println("[bt] audio state: STOPPED");
      }
      break;

    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// A2DP Source PCM Data Callback (runs in Bluedroid BTC task on Core 0)
// ---------------------------------------------------------------------------
int32_t BtAudio::onDataRequest(uint8_t* buf, int32_t len) {
  if (len < 0 || !buf) return 0;
  if (len == 0) return 0;
  cbCount_.fetch_add(1, std::memory_order_relaxed);

  if (!pcmRing_ || muted_.load(std::memory_order_relaxed) ||
      !prebufReady_.load(std::memory_order_relaxed)) {
    memset(buf, 0, (size_t)len);
    return len;
  }

  // Align read strictly to 4-byte stereo 16-bit sample frames so L/R channel
  // and byte boundaries can NEVER shift on partial reads!
  size_t want = static_cast<size_t>(len) & ~static_cast<size_t>(3);
  size_t avail = pcmRing_->available() & ~static_cast<size_t>(3);

  // Hysteresis on underrun: if we ran dry, stay smoothly muted until PCM refills
  // to half capacity (~45 ms) instead of buzzing on tiny 1-2 ms fragments.
  bool justResumed = false;
  if (rebufHold_.load(std::memory_order_relaxed)) {
    size_t refillTarget = pcmRing_->capacity() / 2;
    if (refillTarget > 8192) refillTarget = 8192;
    if (refillTarget < want) refillTarget = want;
    if (avail < refillTarget) {
      memset(buf, 0, (size_t)len);
      return len;
    }
    rebufHold_.store(false, std::memory_order_relaxed);
    justResumed = true;
  }

  size_t toRead = avail < want ? avail : want;
  size_t got = (toRead >= 4) ? pcmRing_->read(buf, toRead) : 0;

  // Smooth 16-frame fade-in after a rebuffer pause to prevent any click
  if (justResumed && got >= 64) {
    int16_t* s = reinterpret_cast<int16_t*>(buf);
    for (int i = 0; i < 16; i++) {
      s[i * 2]     = (int16_t)(((int32_t)s[i * 2] * i) / 16);
      s[i * 2 + 1] = (int16_t)(((int32_t)s[i * 2 + 1] * i) / 16);
    }
  }

  if (got < static_cast<size_t>(len)) {
    // Smooth short fade-out on underrun to avoid harsh digital click/pop, then
    // hold silence until PCM refills cleanly.
    if (got >= 4) {
      int16_t* samples = reinterpret_cast<int16_t*>(buf + got - 4);
      int16_t lastL = samples[0], lastR = samples[1];
      int16_t* pad = reinterpret_cast<int16_t*>(buf + got);
      size_t padFrames = (static_cast<size_t>(len) - got) / 4;
      size_t ramp = padFrames < 16 ? padFrames : 16;
      for (size_t i = 0; i < ramp; i++) {
        int32_t scale = (int32_t)(ramp - 1 - i);
        pad[i * 2]     = (int16_t)((lastL * scale) / (int32_t)ramp);
        pad[i * 2 + 1] = (int16_t)((lastR * scale) / (int32_t)ramp);
      }
      if (padFrames > ramp) {
        memset(buf + got + ramp * 4, 0, static_cast<size_t>(len) - (got + ramp * 4));
      }
    }
    else {
      memset(buf + got, 0, static_cast<size_t>(len) - got);
    }
    underruns_.fetch_add(1, std::memory_order_relaxed);
    rebufHold_.store(true, std::memory_order_relaxed);
  }
  bytesDelivered_.fetch_add((uint32_t)got, std::memory_order_relaxed);
  return len;
}

// ---------------------------------------------------------------------------
// Status snapshot helpers
// ---------------------------------------------------------------------------
const char* BtAudio::stateText() const {
  if (!started_) return "WAITING_WIFI";
  if (audioStarted_.load(std::memory_order_acquire)) return "STREAMING";
  if (connected_.load(std::memory_order_acquire)) return "CONNECTED";
  if (connecting_.load(std::memory_order_acquire)) return "CONNECTING";
  if (scanning_.load(std::memory_order_acquire)) return "SCANNING";
  if (resolvingNames_.load(std::memory_order_acquire)) return "RESOLVING";
  return "DISCOVERABLE";
}

void BtAudio::getPeerInfo(char* nameOut, size_t nameSz, char* macOut, size_t macSz) const {
  if (!lock_) {
    if (nameOut && nameSz) nameOut[0] = 0;
    if (macOut && macSz) macOut[0] = 0;
    return;
  }
  xSemaphoreTake(lock_, portMAX_DELAY);
  if (connected_.load(std::memory_order_acquire) ||
      connecting_.load(std::memory_order_acquire)) {
    if (nameOut && nameSz) {
      strncpy(nameOut, peerName_, nameSz - 1);
      nameOut[nameSz - 1] = 0;
    }
    if (macOut && macSz >= 18) formatBda(peerBda_, macOut);
  }
  else {
    if (nameOut && nameSz) nameOut[0] = 0;
    if (macOut && macSz) macOut[0] = 0;
  }
  xSemaphoreGive(lock_);
}

void BtAudio::getSavedPeerInfo(char* nameOut, size_t nameSz, char* macOut, size_t macSz) const {
  if (!lock_) {
    if (nameOut && nameSz) nameOut[0] = 0;
    if (macOut && macSz) macOut[0] = 0;
    return;
  }
  xSemaphoreTake(lock_, portMAX_DELAY);
  if (hasSavedPeer_) {
    if (nameOut && nameSz) {
      strncpy(nameOut, savedName_, nameSz - 1);
      nameOut[nameSz - 1] = 0;
    }
    if (macOut && macSz >= 18) formatBda(savedBda_, macOut);
  }
  else {
    if (nameOut && nameSz) nameOut[0] = 0;
    if (macOut && macSz) macOut[0] = 0;
  }
  xSemaphoreGive(lock_);
}

int BtAudio::copyScanResults(BtDiscoveredDevice* out, int maxOut) const {
  if (!lock_ || !out || maxOut <= 0) return 0;
  xSemaphoreTake(lock_, portMAX_DELAY);
  int n = scanCount_ < maxOut ? scanCount_ : maxOut;
  for (int i = 0; i < n; i++) out[i] = scanList_[i];
  xSemaphoreGive(lock_);

  // Sort: audio/headset devices first, then named devices, then strongest RSSI.
  for (int i = 1; i < n; i++) {
    BtDiscoveredDevice cur = out[i];
    int j = i - 1;
    while (j >= 0) {
      bool curAud = cur.isAudio, prevAud = out[j].isAudio;
      bool curNamed = cur.name[0] != 0, prevNamed = out[j].name[0] != 0;
      bool better = false;
      if (curAud != prevAud) better = curAud;
      else if (curNamed != prevNamed) better = curNamed;
      else better = (cur.rssi > out[j].rssi);
      if (!better) break;
      out[j + 1] = out[j];
      j--;
    }
    out[j + 1] = cur;
  }
  return n;
}

void BtAudio::appendScanJson(String& out) const {
  out += "{\"scanning\":";
  out += isScanning() ? "true" : "false";
  out += ",\"resolving\":";
  out += isResolvingNames() ? "true" : "false";
  out += ",\"devices\":[";

  if (!lock_) {
    out += "]}";
    return;
  }

  // Build sorted index order on stack (24 bytes!) without copying scanList_.
  uint8_t order[MAX_SCAN_DEVICES];
  xSemaphoreTake(lock_, portMAX_DELAY);
  int n = scanCount_;
  for (int i = 0; i < n; i++) order[i] = (uint8_t)i;
  for (int i = 1; i < n; i++) {
    uint8_t curIdx = order[i];
    const auto& cur = scanList_[curIdx];
    int j = i - 1;
    while (j >= 0) {
      const auto& prev = scanList_[order[j]];
      bool curNamed = cur.name[0] != 0, prevNamed = prev.name[0] != 0;
      bool better = false;
      if (cur.isAudio != prev.isAudio) better = cur.isAudio;
      else if (curNamed != prevNamed) better = curNamed;
      else better = (cur.rssi > prev.rssi);
      if (!better) break;
      order[j + 1] = order[j];
      j--;
    }
    order[j + 1] = curIdx;
  }

  for (int k = 0; k < n; k++) {
    const auto& d = scanList_[order[k]];
    char mac[18];
    formatBda(d.bda, mac);
    if (k > 0) out += ',';
    out += "{\"mac\":\"";
    out += mac;
    out += "\",\"name\":\"";
    for (const char* p = d.name; *p; p++) {
      unsigned char c = (unsigned char)*p;
      if (c == '"' || c == '\\') { out += '\\'; out += (char)c; }
      else if (c >= 0x20 && c < 0x7F) { out += (char)c; }
    }
    out += "\",\"rssi\":";
    out += String((int)d.rssi);
    out += ",\"audio\":";
    out += d.isAudio ? "true" : "false";
    out += ",\"kind\":\"";
    out += codKindLabel(d.cod, d.isAudio);
    out += "\"}";
  }
  xSemaphoreGive(lock_);
  out += "]}";
}
