/*
bt_audio.h - ESPstreamer
Classic Bluetooth A2DP Source ("ESPstreamer").
Becomes connectable + discoverable once Wi-Fi connects, accepts incoming A2DP
Sink connections, and also supports scanning & connecting to Bluetooth speakers
and headsets (with EIR + HCI remote-name resolution and full CoD classification).
*/
#pragma once
#include <Arduino.h>
#include <esp_bt_defs.h>
#include <esp_a2dp_api.h>
#include <esp_gap_bt_api.h>
#include <atomic>
#include "ring_buffer.h"

struct BtDiscoveredDevice {
  uint8_t  bda[6];
  char     name[32];
  int8_t   rssi;
  uint32_t cod;
  bool     isAudio;
  bool     nameQueried;
};

class BtAudio {
public:
  static const int MAX_SCAN_DEVICES = 24;

  bool begin(SpscRingBuffer* pcmRing);
  void loop();

  bool isStarted() const { return started_; }
  bool isConnected() const { return connected_.load(std::memory_order_acquire); }
  bool isStreaming() const { return audioStarted_.load(std::memory_order_acquire); }
  bool isScanning() const {
    return scanning_.load(std::memory_order_acquire) ||
           resolvingNames_.load(std::memory_order_acquire);
  }
  bool isResolvingNames() const { return resolvingNames_.load(std::memory_order_acquire); }

  void setPrebufferReady(bool ready) { prebufReady_.store(ready, std::memory_order_release); }
  void setMuted(bool muted) { muted_.store(muted, std::memory_order_release); }
  bool isMuted() const { return muted_.load(std::memory_order_acquire); }

  // Outbound speaker/headset discovery & connection
  bool startScan();
  void stopScan();
  bool connectToMac(const char* macStr, const char* knownName = nullptr);
  bool connectToBda(const uint8_t bda[6], const char* knownName = nullptr);
  void disconnect();
  void shutdownForOta();

  // Saved peer & auto-reconnect (NVS "bt")
  bool autoReconnect() const { return autoReconnect_; }
  void setAutoReconnect(bool enabled);
  void clearSavedPeer();

  // Status snapshot helpers
  const char* stateText() const;
  void getPeerInfo(char* nameOut, size_t nameSz, char* macOut, size_t macSz) const;
  void getSavedPeerInfo(char* nameOut, size_t nameSz, char* macOut, size_t macSz) const;
  int  copyScanResults(BtDiscoveredDevice* out, int maxOut) const;
  void appendScanJson(String& out) const;

  static const char* codKindLabel(uint32_t cod, bool isAudio);

  uint32_t bytesDelivered() const { return bytesDelivered_.load(std::memory_order_relaxed); }
  uint32_t cbCount() const { return cbCount_.load(std::memory_order_relaxed); }
  uint32_t underruns() const { return underruns_.load(std::memory_order_relaxed); }
  void     resetCounters() {
    bytesDelivered_.store(0, std::memory_order_relaxed);
    cbCount_.store(0, std::memory_order_relaxed);
    underruns_.store(0, std::memory_order_relaxed);
  }

  static void formatBda(const uint8_t bda[6], char out[18]);
  static bool parseBda(const char* macStr, uint8_t out[6]);

private:
  static void gapCallback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param);
  static void a2dCallback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param);
  static int32_t dataCallback(uint8_t* buf, int32_t len);

  void onGapEvent(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param);
  void onA2dEvent(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param);
  int32_t onDataRequest(uint8_t* buf, int32_t len);

  void loadPrefs();
  void savePeer(const uint8_t bda[6], const char* name);
  void upsertDiscovered(const uint8_t bda[6], const char* name, int8_t rssi,
                        uint32_t cod, bool isAudio);
  void stepNameResolution();

  static BtAudio* s_inst_;

  SpscRingBuffer* pcmRing_ = nullptr;
  SemaphoreHandle_t lock_  = nullptr;

  bool started_ = false;
  std::atomic<bool> connected_{false};
  std::atomic<bool> connecting_{false};
  std::atomic<bool> audioStarted_{false};
  std::atomic<bool> scanning_{false};
  std::atomic<bool> resolvingNames_{false};
  std::atomic<bool> prebufReady_{false};
  std::atomic<bool> rebufHold_{false};
  std::atomic<bool> muted_{false};

  std::atomic<uint32_t> bytesDelivered_{0};
  std::atomic<uint32_t> cbCount_{0};
  std::atomic<uint32_t> underruns_{0};

  uint8_t  peerBda_[6] = {0};
  char     peerName_[48] = {0};

  bool     hasSavedPeer_ = false;
  uint8_t  savedBda_[6] = {0};
  char     savedName_[48] = {0};
  bool     autoReconnect_ = false;

  uint32_t connectedAtMs_     = 0;
  uint32_t connectStartMs_    = 0;
  uint32_t lastMediaCtrlMs_   = 0;
  uint32_t lastAutoReconnMs_  = 0;
  bool     mediaStartPending_ = false;
  bool     mediaRdyPending_   = false;

  // Remote-name resolution queue state (runs after inquiry stops)
  bool     nameReqInFlight_   = false;
  uint8_t  nameReqBda_[6]     = {0};
  uint32_t nameReqStartMs_    = 0;
  int      nameReqCount_      = 0;

  BtDiscoveredDevice scanList_[MAX_SCAN_DEVICES];
  int scanCount_ = 0;
};
