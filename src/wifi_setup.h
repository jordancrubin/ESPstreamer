/*
wifi_setup.h - ESPstreamer
Wi-Fi station manager with fallback AP provisioning portal (ported from fanradio).
Uses built-in ESP32 WebServer to maximize free DRAM for Wi-Fi + BT Classic A2DP.
*/
#pragma once
// ============================================================================
// Wi-Fi provisioning (NVS-backed).
//
//   GET  /cfg                 built-in setup page (scan dropdown + password)
//   GET  /api/v1/wifi/scan    {"scanning":..,"networks":[{"name":..,"val":..,"rssi":..,"ch":..}]}
//   POST /api/v1/wifi         {"ssid":"..","pass":".."} -> save + connect
//   GET  /api/v1/wifi/status  WAIT | SUCCESS | FAIL | CONNECTED | IDLE
// ============================================================================

#include <Arduino.h>
#include <WebServer.h>

class WifiSetup {
public:
  void begin();
  void attach(WebServer& server);
  void loop();

  bool isStaReady() const;
  bool isApActive() const { return apActive_; }

  void clearCredsAndStartAp();
  void startFallbackAp();

private:
  static bool loadCreds(String& ssid, String& pass);
  static bool saveCreds(const String& ssid, const String& pass);

  void stopFallbackAp();
  void handleCfgPage();
  void handleScan();
  void handleConnect();
  void handleStatus();

  WebServer* server_ = nullptr;

  bool     testing_       = false;
  uint32_t testStartMs_   = 0;
  bool     apActive_      = false;
  uint32_t apStopAtMs_    = 0;
  uint32_t disconnectedSinceMs_ = 0;
  bool     everConnected_ = false;
};
