/*
web_ui.h - ESPstreamer
Web dashboard and JSON control API (built-in ESP32 WebServer for low DRAM footprint).
*/
#pragma once
#include <Arduino.h>
#include <WebServer.h>
#include "bt_audio.h"
#include "radio_stream.h"
#include "wifi_setup.h"

class WebUi {
public:
  void attach(WebServer& server, WifiSetup& wifi, BtAudio& bt, RadioStream& radio,
              void (*rebootFn)(uint32_t delayMs));
  bool isOtaActive() const { return otaActive_; }

private:
  void handleIndex();
  void handleStatus();
  void handleBtDevices();
  void handleOtaUpload();
  void handleOtaDone();
  void handleOtaUrl();
  void handleOtaStatus();
  void handleOtaRepo();
  void loadOtaPrefs();
  static void otaUrlTaskTrampoline(void* arg);
  void runOtaUrlTask();

  WebServer*   server_   = nullptr;
  WifiSetup*   wifi_     = nullptr;
  BtAudio*     bt_       = nullptr;
  RadioStream* radio_    = nullptr;
  void (*rebootFn_)(uint32_t) = nullptr;

  volatile bool   otaActive_    = false;
  volatile bool   otaOk_        = false;
  volatile bool   otaRebooting_ = false;
  volatile size_t otaBytes_     = 0;
  volatile size_t otaTotal_     = 0;
  char            otaState_[24] = "idle";
  char            otaErr_[112]  = {0};
  char            otaRepo_[96]  = {0};
  char            otaUrl_[512]  = {0};
  TaskHandle_t    otaTask_      = nullptr;
};
