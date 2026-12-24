/*
wifi_setup.cpp - ESPstreamer
Wi-Fi station manager with fallback AP provisioning portal.
*/
#include "wifi_setup.h"
#include "config.h"
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_coexist.h>
#include <Preferences.h>
#include <ArduinoJson.h>

static const uint32_t WIFI_TEST_TIMEOUT_MS    = 30000;
static const uint32_t AP_SHUTDOWN_GRACE_MS    = 6000;
static const uint32_t STA_DROP_AP_FALLBACK_MS = 45000;

namespace {
struct ScanEntry { char ssid[33]; int8_t rssi; uint8_t ch; };
const int SCAN_MAX = 20;
ScanEntry g_wifiScan[SCAN_MAX];
int       g_scanCount   = 0;
bool      g_scanActive  = false;
bool      g_scanEverRun = false;
uint32_t  g_scanDoneMs  = 0;

void cacheScanResults(int16_t n) {
  g_scanCount = 0;
  if (n > 0) {
    for (int i = 0; i < n; i++) {
      String s = WiFi.SSID(i);
      int l = s.length() > 32 ? 32 : s.length();
      if (l == 0) continue;
      char name[33];
      memcpy(name, s.c_str(), l);
      name[l] = 0;
      int8_t rssi = WiFi.RSSI(i);
      uint8_t ch  = WiFi.channel(i);

      int dup = -1;
      for (int j = 0; j < g_scanCount; j++) {
        if (strcmp(g_wifiScan[j].ssid, name) == 0) {
          dup = j;
          break;
        }
      }
      if (dup >= 0) {
        if (rssi > g_wifiScan[dup].rssi) {
          g_wifiScan[dup].rssi = rssi;
          g_wifiScan[dup].ch   = ch;
        }
      }
      else if (g_scanCount < SCAN_MAX) {
        memcpy(g_wifiScan[g_scanCount].ssid, name, l + 1);
        g_wifiScan[g_scanCount].rssi = rssi;
        g_wifiScan[g_scanCount].ch   = ch;
        g_scanCount++;
      }
    }
    for (int i = 1; i < g_scanCount; i++) {
      ScanEntry cur = g_wifiScan[i];
      int j = i - 1;
      while (j >= 0 && g_wifiScan[j].rssi < cur.rssi) {
        g_wifiScan[j + 1] = g_wifiScan[j];
        j--;
      }
      g_wifiScan[j + 1] = cur;
    }
  }
  g_scanDoneMs  = millis();
  g_scanEverRun = true;
  g_scanActive  = false;
  WiFi.scanDelete();
}
}  // namespace

bool WifiSetup::loadCreds(String& ssid, String& pass) {
  Preferences prefs;
  if (!prefs.begin("wifi", true)) return false;
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  prefs.end();
  return ssid.length() > 0;
}

bool WifiSetup::saveCreds(const String& ssid, const String& pass) {
  Preferences prefs;
  if (!prefs.begin("wifi", false)) return false;
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
  return true;
}

void WifiSetup::startFallbackAp() {
  if (apActive_) return;
  WiFi.mode(WIFI_AP_STA);
  if (AP_FALLBACK_PASS[0] != 0) {
    WiFi.softAP(AP_FALLBACK_SSID, AP_FALLBACK_PASS);
  }
  else {
    WiFi.softAP(AP_FALLBACK_SSID);
  }
  apActive_ = true;
  apStopAtMs_ = 0;
  Serial.printf("[wifi] setup AP \"%s\" at %s -> open http://%s/cfg\n",
                AP_FALLBACK_SSID, WiFi.softAPIP().toString().c_str(),
                WiFi.softAPIP().toString().c_str());
}

void WifiSetup::stopFallbackAp() {
  if (!apActive_) return;
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
  apActive_ = false;
  apStopAtMs_ = 0;
  Serial.println("[wifi] STA connected — closed setup AP for clean BT/Wi-Fi coexistence");
}

void WifiSetup::clearCredsAndStartAp() {
  Preferences prefs;
  if (prefs.begin("wifi", false)) {
    prefs.clear();
    prefs.end();
  }
  WiFi.disconnect(false, false);
  everConnected_ = false;
  testing_ = false;
  startFallbackAp();
  Serial.println("[wifi] credentials cleared — setup AP active");
}

void WifiSetup::begin() {
  WiFi.setHostname(WIFI_HOSTNAME);
  WiFi.setAutoReconnect(true);

  String ssid, pass;
  if (!loadCreds(ssid, pass)) {
    ssid = WIFI_SSID;
    pass = WIFI_PASSWORD;
    Serial.println("[wifi] no NVS creds — using config.h defaults");
  }
  else {
    Serial.printf("[wifi] using NVS creds for \"%s\"\n", ssid.c_str());
  }

  if (ssid.length() > 0 && ssid != WIFI_SSID) {
    WiFi.mode(WIFI_STA);
    // Required for ESP32 Wi-Fi + Classic Bluetooth coexistence.
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
    WiFi.begin(ssid.c_str(), pass.c_str());
    Serial.printf("[wifi] connecting to \"%s\"", ssid.c_str());
    for (int i = 0; i < 30 && WiFi.status() != WL_CONNECTED; i++) {
      delay(500);
      Serial.print('.');
    }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED) {
      everConnected_ = true;
      esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
      esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
      Serial.printf("[wifi] connected, ip=%s rssi=%d\n",
                    WiFi.localIP().toString().c_str(), WiFi.RSSI());
      return;
    }
    Serial.println("[wifi] STA connect failed — opening fallback setup AP");
  }

  startFallbackAp();
}

void WifiSetup::loop() {
  bool conn = (WiFi.status() == WL_CONNECTED);

  if (conn) {
    everConnected_ = true;
    disconnectedSinceMs_ = 0;
    if (apActive_) {
      if (apStopAtMs_ == 0) {
        apStopAtMs_ = millis() + AP_SHUTDOWN_GRACE_MS;
      }
      else if ((int32_t)(millis() - apStopAtMs_) >= 0) {
        stopFallbackAp();
      }
    }
  }
  else {
    apStopAtMs_ = 0;
    if (everConnected_ && !apActive_) {
      if (disconnectedSinceMs_ == 0) {
        disconnectedSinceMs_ = millis();
      }
      else if (millis() - disconnectedSinceMs_ > STA_DROP_AP_FALLBACK_MS) {
        Serial.println("[wifi] STA lost >45s — re-opening fallback setup AP");
        startFallbackAp();
      }
    }
  }
}

bool WifiSetup::isStaReady() const {
  return WiFi.status() == WL_CONNECTED && !apActive_;
}

void WifiSetup::handleScan() {
  if (g_scanActive) {
    int16_t n = WiFi.scanComplete();
    if (n == WIFI_SCAN_RUNNING) {
      server_->send(200, "application/json", "{\"scanning\":true}");
      return;
    }
    if (n == WIFI_SCAN_FAILED) {
      g_scanActive = false;
      WiFi.scanDelete();
      server_->send(200, "application/json",
                    "{\"scanning\":false,\"error\":\"scan failed\"}");
      return;
    }
    cacheScanResults(n);
  }
  else if (!g_scanEverRun || millis() - g_scanDoneMs > 5000) {
    int16_t r = WiFi.scanNetworks(/*async=*/true, /*showHidden=*/true);
    if (r != WIFI_SCAN_RUNNING) {
      server_->send(200, "application/json",
                    "{\"scanning\":false,\"error\":\"scan failed\"}");
      return;
    }
    g_scanActive = true;
  }

  DynamicJsonDocument doc(2048);
  doc["scanning"] = g_scanActive;
  JsonArray arr = doc.createNestedArray("networks");
  for (int i = 0; i < g_scanCount; i++) {
    JsonObject o = arr.createNestedObject();
    o["name"] = g_wifiScan[i].ssid;
    o["val"]  = g_wifiScan[i].ssid;
    o["rssi"] = g_wifiScan[i].rssi;
    o["ch"]   = g_wifiScan[i].ch;
  }
  String out;
  serializeJson(doc, out);
  server_->send(200, "application/json", out);
}

void WifiSetup::handleConnect() {
  String body = server_->arg("plain");
  DynamicJsonDocument doc(256);
  if (body.length() == 0 || deserializeJson(doc, body)) {
    server_->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"need JSON body {ssid, pass}\"}");
    return;
  }
  String ssid = doc["ssid"] | "";
  String pass = doc["pass"] | "";
  if (ssid.length() == 0 || ssid.length() > 32) {
    server_->send(400, "application/json",
                  "{\"ok\":false,\"error\":\"bad ssid length\"}");
    return;
  }
  if (!saveCreds(ssid, pass)) {
    server_->send(500, "application/json",
                  "{\"ok\":false,\"error\":\"NVS write failed\"}");
    return;
  }
  WiFi.begin(ssid.c_str(), pass.c_str());
  testing_ = true;
  testStartMs_ = millis();
  apStopAtMs_ = 0;
  Serial.printf("[wifi] provisioning -> \"%s\"\n", ssid.c_str());
  server_->send(200, "application/json", "{\"ok\":true,\"status\":\"WAIT\"}");
}

void WifiSetup::handleStatus() {
  if (testing_) {
    if (WiFi.status() == WL_CONNECTED) {
      testing_ = false;
      DynamicJsonDocument doc(256);
      doc["status"] = "SUCCESS";
      doc["ip"]     = WiFi.localIP().toString();
      doc["rssi"]   = WiFi.RSSI();
      String out;
      serializeJson(doc, out);
      server_->send(200, "application/json", out);
    }
    else if (millis() - testStartMs_ > WIFI_TEST_TIMEOUT_MS) {
      testing_ = false;
      server_->send(200, "application/json", "{\"status\":\"FAIL\"}");
    }
    else {
      server_->send(200, "application/json", "{\"status\":\"WAIT\"}");
    }
  }
  else {
    server_->send(200, "application/json",
                  WiFi.status() == WL_CONNECTED
                      ? "{\"status\":\"CONNECTED\"}"
                      : "{\"status\":\"IDLE\"}");
  }
}

void WifiSetup::handleCfgPage() {
  static const char PAGE[] PROGMEM = R"rawliteral(<!DOCTYPE html><html><head><meta charset="utf-8"><title>ESPstreamer WiFi Setup</title><meta name="viewport" content="width=device-width, initial-scale=1">
<style>body{font-family:sans-serif;background:#f0f0f0;text-align:center;margin:0;padding:16px;}h1{color:#333;margin-top:4px;}
.card{background:white;padding:24px;border-radius:10px;box-shadow:0 2px 6px rgba(0,0,0,0.12);display:inline-block;margin-top:20px;min-width:300px;max-width:400px;width:100%;box-sizing:border-box;}
select,input,button{width:100%;padding:10px;margin:8px 0;border-radius:6px;border:1px solid #ccc;box-sizing:border-box;font-size:15px;}
button{background:#007bff;color:white;border:none;cursor:pointer;font-weight:600;}button:hover{background:#0056b3;}
#status{font-weight:bold;margin-top:15px;color:#222;}
.sub{color:#555;font-size:.9em;margin-top:-6px;}
.ftr{margin-top:20px;font-size:.85em;color:#666;}</style></head><body>
<div class="card"><h1>ESPstreamer WiFi Setup</h1>
<p class="sub">Connect ESPstreamer to your Wi-Fi network.<br>Once connected, Bluetooth will become discoverable as <b>ESPstreamer</b>.</p>
<form onsubmit="return connectWifi()">
  <select id="ssid" name="ssid"></select>
  <input type="password" id="pass" name="pass" placeholder="Wi-Fi Password">
  <button type="submit">Connect</button>
</form>
<button onclick="fetchNetworks()" style="background:#6c757d">Rescan</button>
<div id="status"></div>
<p style="margin:14px 0 0;font-size:.85em"><a href="/" style="color:#007bff;text-decoration:none;">Open Radio Dashboard</a></p>
</div>
<footer class="ftr">ESPstreamer &bull; Wi-Fi to Bluetooth Audio Streamer</footer>
<script>
let pollTimer=null;
function fetchNetworks(){
  document.getElementById('status').innerText='Scanning for networks...';
  clearTimeout(pollTimer);
  pollScan();
}
function pollScan(){
  fetch('/api/v1/wifi/scan').then(r=>r.json()).then(d=>{
    if(d.scanning){pollTimer=setTimeout(pollScan,800);return;}
    if(d.error){document.getElementById('status').innerText='Scan failed: '+d.error;return;}
    let sel=document.getElementById('ssid');sel.innerHTML='';
    (d.networks||[]).forEach(n=>{let o=document.createElement('option');o.value=n.val;o.innerText=n.name+' ('+n.rssi+' dBm)';sel.appendChild(o);});
    document.getElementById('status').innerText='Scan complete — '+sel.options.length+' networks.';
  }).catch(e=>{document.getElementById('status').innerText='Scan request failed.';});
}
function connectWifi(){
  let s=document.getElementById('ssid').value,p=document.getElementById('pass').value;
  if(!s){alert('Select a network.');return false;}
  document.getElementById('status').innerText='Connecting to '+s+'...';
  fetch('/api/v1/wifi',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:s,pass:p})})
   .then(r=>r.json()).then(()=>{
    let i=setInterval(()=>{
      fetch('/api/v1/wifi/status').then(r=>r.json()).then(st=>{
        if(st.status==='SUCCESS'){clearInterval(i);document.getElementById('status').innerHTML='<b>Connected!</b> IP '+st.ip+' — ESPstreamer is now at <a href="http://espstreamer.local">http://espstreamer.local</a> and discoverable on Bluetooth as <b>ESPstreamer</b>.';}
        else if(st.status==='FAIL'){clearInterval(i);document.getElementById('status').innerHTML='<b>Failed.</b> Check the password and retry.';}
      });
    },2000);
  }).catch(e=>{document.getElementById('status').innerText='Request failed.';});
  return false;
}
window.onload=fetchNetworks;
</script></body></html>)rawliteral";
  const size_t total = sizeof(PAGE) - 1;
  server_->setContentLength(total);
  server_->send(200, "text/html; charset=utf-8", "");
  WiFiClient client = server_->client();
  size_t off = 0;
  uint32_t lastProgress = millis();
  while (off < total && client.connected()) {
    size_t chunk = (total - off) > 1024 ? 1024 : (total - off);
    size_t w = client.write(reinterpret_cast<const uint8_t*>(PAGE + off), chunk);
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

void WifiSetup::attach(WebServer& server) {
  server_ = &server;
  server.on("/cfg", HTTP_GET, [this]() { handleCfgPage(); });
  server.on("/api/v1/wifi/scan", HTTP_GET, [this]() { handleScan(); });
  server.on("/api/v1/wifi", HTTP_POST, [this]() { handleConnect(); });
  server.on("/api/v1/wifi/status", HTTP_GET, [this]() { handleStatus(); });
  Serial.println("[wifi] setup endpoints: /cfg, /api/v1/wifi{,/scan,/status}");
}
