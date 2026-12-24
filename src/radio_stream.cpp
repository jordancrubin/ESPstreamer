/*
radio_stream.cpp - ESPstreamer
Unified single-task HTTP MP3/AAC-LC internet radio streamer, Helix decoder,
and 44.1 kHz stereo resampler for Classic Bluetooth A2DP Source.
*/
#include "radio_stream.h"
#include "config.h"

#include <WiFi.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <fcntl.h>
#include <errno.h>
#include <Preferences.h>
#include <cstring>
#include <cstdio>

extern "C" {
#include "libhelix-mp3/mp3dec.h"
#include "libhelix-aac/aacdec.h"
}

// ---------------------------------------------------------------------------
// URL normalization: maps SWR HLS .m3u8 -> official plain-HTTP MP3 stream
// ---------------------------------------------------------------------------
void RadioStream::normalizeUrl(const char* input, char* out, size_t outSize) {
  if (!input || !input[0]) {
    strncpy(out, DEFAULT_STREAM_URL, outSize - 1);
    out[outSize - 1] = 0;
    return;
  }

  const char* hlsTag = strstr(input, "liveradio.swr.de/sw73hl2/");
  if (hlsTag) {
    const char* chStart = hlsTag + strlen("liveradio.swr.de/sw73hl2/");
    const char* chEnd = strchr(chStart, '/');
    if (chEnd && chEnd > chStart && (size_t)(chEnd - chStart) < 32) {
      char chan[32];
      size_t clen = (size_t)(chEnd - chStart);
      memcpy(chan, chStart, clen);
      chan[clen] = 0;
      snprintf(out, outSize, "http://liveradio.swr.de/sw282p3/%s/play.mp3", chan);
      return;
    }
  }

  if (strncasecmp(input, "https://", 8) == 0) {
    snprintf(out, outSize, "http://%s", input + 8);
    return;
  }

  strncpy(out, input, outSize - 1);
  out[outSize - 1] = 0;
}

void RadioStream::loadSettings() {
  Preferences prefs;
  String savedUrl = DEFAULT_STREAM_URL;
  uint8_t savedVol = 85;
  bool savedMute = false;

  if (prefs.begin("radio", true)) {
    savedUrl  = prefs.getString("url", DEFAULT_STREAM_URL);
    savedVol  = prefs.getUChar("vol", 85);
    savedMute = prefs.getBool("muted", false);
    prefs.end();
  }
  if (savedUrl.length() == 0) savedUrl = DEFAULT_STREAM_URL;
  if (savedVol > 100) savedVol = 100;

  xSemaphoreTake(mutex_, portMAX_DELAY);
  strncpy(streamUrl_, savedUrl.c_str(), sizeof(streamUrl_) - 1);
  streamUrl_[sizeof(streamUrl_) - 1] = 0;
  normalizeUrl(streamUrl_, effectiveUrl_, sizeof(effectiveUrl_));
  volume_ = savedVol;
  muted_  = savedMute;
  xSemaphoreGive(mutex_);
}

void RadioStream::setStateText(const char* txt) {
  if (!mutex_) return;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  strncpy(stateText_, txt ? txt : "", sizeof(stateText_) - 1);
  stateText_[sizeof(stateText_) - 1] = 0;
  xSemaphoreGive(mutex_);
}

void RadioStream::initConfig() {
  if (!mutex_) mutex_ = xSemaphoreCreateMutex();
  loadSettings();
  if (!started_) setStateText("standby (connect BT speaker)");
}

bool RadioStream::begin(SpscRingBuffer* pcmRing) {
  if (started_) return true;

  pcmRing_ = pcmRing;
  if (!mutex_) mutex_ = xSemaphoreCreateMutex();
  loadSettings();

  stopReq_   = false;
  buffering_ = true;
  connected_ = false;
  started_   = true;
  setStateText("connecting...");

  // Single unified network+decode task on Core 1 (priority 2, yields cleanly to IDLE1/WebServer).
  // mp3Ring_ is allocated inside streamTask() AFTER MP3InitDecoder() so Helix gets its DRAM
  // first and mp3Ring_ safely harvests all remaining IRAM + surplus DRAM.
  BaseType_t ok = xTaskCreatePinnedToCore(
      taskTrampoline, "radio_task", 4608, this, 2, &taskHandle_, 1);

  if (ok != pdPASS) {
    Serial.println("[radio] FAILED to create radio task");
    setStateText("task creation failed");
    started_ = false;
    return false;
  }

  Serial.printf("[radio] started! url=%s freeHeap=%u\n",
                effectiveUrl_, (unsigned)ESP.getFreeHeap());
  return true;
}

void RadioStream::stop() {
  if (!started_ && !taskHandle_) return;
  Serial.println("[radio] stopping stream & freeing MP3 decoder/buffer...");
  stopReq_ = true;
  uint32_t t0 = millis();
  while (taskHandle_ != nullptr && millis() - t0 < 2500) {
    delay(20);
  }
  mp3Ring_.freeBuf();
  connected_ = false;
  buffering_ = true;
  started_   = false;
  stopReq_   = false;
  setStateText("standby (connect BT speaker)");
  Serial.printf("[radio] stopped (freeHeap=%u)\n", (unsigned)ESP.getFreeHeap());
}

bool RadioStream::setUrl(const char* url) {
  if (!url || strlen(url) < 8 || strlen(url) >= sizeof(streamUrl_)) return false;
  if (strncasecmp(url, "http://", 7) != 0 && strncasecmp(url, "https://", 8) != 0) {
    return false;
  }
  if (!mutex_) mutex_ = xSemaphoreCreateMutex();

  xSemaphoreTake(mutex_, portMAX_DELAY);
  strncpy(streamUrl_, url, sizeof(streamUrl_) - 1);
  streamUrl_[sizeof(streamUrl_) - 1] = 0;
  normalizeUrl(streamUrl_, effectiveUrl_, sizeof(effectiveUrl_));
  xSemaphoreGive(mutex_);

  Preferences prefs;
  if (prefs.begin("radio", false)) {
    prefs.putString("url", streamUrl_);
    prefs.end();
  }

  Serial.printf("[radio] URL updated -> %s (effective: %s)\n", streamUrl_, effectiveUrl_);
  reconnectReq_ = true;
  return true;
}

void RadioStream::setVolume(uint8_t vol) {
  if (vol > 100) vol = 100;
  volume_ = vol;
  Preferences prefs;
  if (prefs.begin("radio", false)) {
    prefs.putUChar("vol", vol);
    prefs.end();
  }
}

void RadioStream::setMuted(bool muted) {
  muted_ = muted;
  Preferences prefs;
  if (prefs.begin("radio", false)) {
    prefs.putBool("muted", muted);
    prefs.end();
  }
}

void RadioStream::setPaused(bool paused) {
  paused_ = paused;
}

void RadioStream::forceReconnect() {
  reconnectReq_ = true;
}

RadioStreamStatus RadioStream::getStatus() const {
  RadioStreamStatus st = {};
  st.running       = started_;
  st.connected     = connected_;
  st.buffering     = buffering_;
  st.paused        = paused_;
  st.muted         = muted_;
  st.volume        = volume_;
  st.sampleRate    = sampleRate_;
  st.channels      = channels_;
  st.bitrateKbps   = bitrateKbps_;
  st.mp3BufBytes   = mp3Ring_.available();
  st.mp3BufCap     = mp3Ring_.capacity();
  st.pcmBufBytes   = pcmRing_ ? pcmRing_->available() : 0;
  st.pcmBufCap     = pcmRing_ ? pcmRing_->capacity() : 0;
  st.bytesRx       = bytesRx_;
  st.framesDecoded = framesDecoded_;
  st.reconnects    = reconnects_;

  if (mutex_) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    strncpy(st.stationName, stationName_, sizeof(st.stationName) - 1);
    strncpy(st.streamUrl, streamUrl_, sizeof(st.streamUrl) - 1);
    strncpy(st.effectiveUrl, effectiveUrl_, sizeof(st.effectiveUrl) - 1);
    strncpy(st.stateText, stateText_, sizeof(st.stateText) - 1);
    strncpy(st.codec, codec_, sizeof(st.codec) - 1);
    xSemaphoreGive(mutex_);
  }
  return st;
}

// ---------------------------------------------------------------------------
// URL parser helper
// ---------------------------------------------------------------------------
struct ParsedHttpUrl {
  char     host[96];
  uint16_t port;
  char     path[256];
};

static bool parseHttpUrl(const char* url, ParsedHttpUrl& out) {
  memset(&out, 0, sizeof(out));
  out.port = 80;
  const char* p = url;
  if (strncasecmp(p, "http://", 7) == 0) p += 7;
  else if (strncasecmp(p, "https://", 8) == 0) p += 8;
  else return false;

  const char* slash = strchr(p, '/');
  size_t hostPortLen = slash ? (size_t)(slash - p) : strlen(p);
  if (hostPortLen == 0 || hostPortLen >= sizeof(out.host)) return false;

  const char* colon = (const char*)memchr(p, ':', hostPortLen);
  if (colon) {
    size_t hlen = (size_t)(colon - p);
    if (hlen == 0 || hlen >= sizeof(out.host)) return false;
    memcpy(out.host, p, hlen);
    out.host[hlen] = 0;
    out.port = (uint16_t)atoi(colon + 1);
    if (out.port == 0) out.port = 80;
  }
  else {
    memcpy(out.host, p, hostPortLen);
    out.host[hostPortLen] = 0;
  }

  if (slash && slash[0]) {
    strncpy(out.path, slash, sizeof(out.path) - 1);
    out.path[sizeof(out.path) - 1] = 0;
  }
  else {
    strcpy(out.path, "/");
  }
  return true;
}

static int openTcpSocket(const char* host, uint16_t port, uint32_t timeoutMs) {
  IPAddress ip;
  if (!WiFi.hostByName(host, ip)) return -1;

  int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0) return -1;

  int rcvBuf = 2920;  // 2 x TCP MSS (1460) — keeps lwIP DMA pbuf usage low during backpressure
  lwip_setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
  int nodelay = 1;
  lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

  // Non-blocking connect with select() timeout
  int flags = lwip_fcntl(fd, F_GETFL, 0);
  lwip_fcntl(fd, F_SETFL, flags | O_NONBLOCK);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = (uint32_t)ip;

  int rc = lwip_connect(fd, (struct sockaddr*)&addr, sizeof(addr));
  if (rc < 0 && errno != EINPROGRESS) {
    lwip_close(fd);
    return -1;
  }
  if (rc < 0) {
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    struct timeval tv;
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    int sel = lwip_select(fd + 1, nullptr, &wfds, nullptr, &tv);
    int soErr = 0;
    socklen_t errLen = sizeof(soErr);
    if (sel <= 0 || lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &errLen) < 0 || soErr != 0) {
      lwip_close(fd);
      return -1;
    }
  }
  return fd;
}

static bool sendAll(int fd, const char* data, size_t len, uint32_t timeoutMs) {
  size_t sent = 0;
  uint32_t start = millis();
  while (sent < len && millis() - start < timeoutMs) {
    int n = lwip_send(fd, data + sent, len - sent, 0);
    if (n > 0) { sent += (size_t)n; }
    else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
    else {
      return false;
    }
  }
  return sent == len;
}

static bool readHttpLineSock(int fd, char* buf, size_t maxLen, uint32_t timeoutMs) {
  size_t len = 0;
  uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    char c = 0;
    int n = lwip_recv(fd, &c, 1, MSG_DONTWAIT);
    if (n == 1) {
      if (c == '\r') continue;
      if (c == '\n') {
        buf[len] = 0;
        return true;
      }
      if (len + 1 < maxLen) buf[len++] = c;
    }
    else if (n == 0) {
      buf[len] = 0;
      return len > 0;
    }
    else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
    else {
      buf[len] = 0;
      return false;
    }
  }
  buf[len] = 0;
  return false;
}

// ---------------------------------------------------------------------------
// Fixed-point linear resampler (srcRate -> 44100 Hz stereo) + volume scaling
// ---------------------------------------------------------------------------
void RadioStream::resampleAndPush(const int16_t* inPcm, int samplesPerCh,
                                  int nChans, int srcRate) {
  if (!pcmRing_ || samplesPerCh <= 0 || srcRate <= 0) return;

  int32_t gainQ8 = 0;
  if (!muted_ && !paused_) {
    int32_t v = volume_;
    gainQ8 = (v * v * 256) / 10000;
  }

  static int16_t outBlock[256];  // 128 stereo frames
  int outIdx = 0;

  auto flushBlock = [&]() {
    if (outIdx == 0) return;
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(outBlock);
    size_t remaining = (size_t)outIdx * sizeof(int16_t);

    if (btStreaming_) {
      while (remaining >= 4 && btStreaming_ && !stopReq_) {
        // Always write whole 4-byte stereo 16-bit frames so L/R sample alignment
        // can never drift by 1-3 bytes!
        size_t availSpace = pcmRing_->freeSpace() & ~static_cast<size_t>(3);
        size_t toWrite = remaining < availSpace ? remaining : availSpace;
        if (toWrite >= 4) {
          size_t w = pcmRing_->write(ptr, toWrite);
          ptr += w;
          remaining -= w;
        }
        else {
          vTaskDelay(1);  // 1 ms yield until Bluedroid pulls next SBC chunk
        }
      }
    }
    else {
      if (pcmRing_->available() < (pcmRing_->capacity() * 3) / 4) {
        size_t availSpace = pcmRing_->freeSpace() & ~static_cast<size_t>(3);
        size_t toWrite = remaining < availSpace ? remaining : availSpace;
        if (toWrite >= 4) pcmRing_->write(ptr, toWrite);
      }
    }
    outIdx = 0;
  };

  if (srcRate == A2DP_SAMPLE_RATE) {
    for (int i = 0; i < samplesPerCh; i++) {
      int32_t l = (nChans == 2) ? inPcm[i * 2]     : inPcm[i];
      int32_t r = (nChans == 2) ? inPcm[i * 2 + 1] : inPcm[i];
      outBlock[outIdx++] = (int16_t)((l * gainQ8) >> 8);
      outBlock[outIdx++] = (int16_t)((r * gainQ8) >> 8);
      if (outIdx >= 256) flushBlock();
    }
    flushBlock();
    return;
  }

  uint32_t step = (uint32_t)(((uint64_t)srcRate << 16) / (uint64_t)A2DP_SAMPLE_RATE);

  auto getSample = [&](int idx, int16_t& l, int16_t& r) {
    if (idx < 0) { l = prevL_; r = prevR_; }
    else if (nChans == 2) { l = inPcm[idx * 2]; r = inPcm[idx * 2 + 1]; }
    else { l = r = inPcm[idx]; }
  };

  if (!hasPrev_) {
    getSample(0, prevL_, prevR_);
    hasPrev_ = true;
    resampPhase_ = 0;
  }

  uint32_t limit = (uint32_t)samplesPerCh << 16;
  while (resampPhase_ < limit) {
    int idx1 = (int)(resampPhase_ >> 16);
    int idx0 = idx1 - 1;
    uint32_t frac = resampPhase_ & 0xFFFF;

    int16_t l0, r0, l1, r1;
    getSample(idx0, l0, r0);
    getSample(idx1, l1, r1);

    int32_t l = l0 + (((int32_t)(l1 - l0) * (int32_t)frac) >> 16);
    int32_t r = r0 + (((int32_t)(r1 - r0) * (int32_t)frac) >> 16);
    l = (l * gainQ8) >> 8;
    r = (r * gainQ8) >> 8;
    if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
    if (r > 32767) r = 32767; else if (r < -32768) r = -32768;

    outBlock[outIdx++] = (int16_t)l;
    outBlock[outIdx++] = (int16_t)r;
    if (outIdx >= 256) flushBlock();

    resampPhase_ += step;
  }

  resampPhase_ -= limit;
  getSample(samplesPerCh - 1, prevL_, prevR_);
  flushBlock();
}

// ---------------------------------------------------------------------------
// Unified Task (Core 1): HTTP MP3 Reader + Helix MP3 Decoder + 44.1 kHz Resampler
// ---------------------------------------------------------------------------
void RadioStream::taskTrampoline(void* arg) {
  static_cast<RadioStream*>(arg)->streamTask();
}

void RadioStream::streamTask() {
  enum class CodecKind : uint8_t { NONE = 0, MP3, AAC };
  CodecKind   activeCodec = CodecKind::NONE;
  HMP3Decoder mp3Dec      = nullptr;
  HAACDecoder aacDec      = nullptr;
  size_t      prebufTarget = MP3_PREBUF_BYTES;

  auto releaseCodecAndRing = [&]() {
    mp3Ring_.freeBuf();
    if (mp3Dec) { MP3FreeDecoder(mp3Dec); mp3Dec = nullptr; }
    if (aacDec) { AACFreeDecoder(aacDec); aacDec = nullptr; }
    activeCodec = CodecKind::NONE;
  };

  auto ensureCodecAndRing = [&](CodecKind want) -> bool {
    if (activeCodec == want && mp3Ring_.capacity() > 0) {
      mp3Ring_.clear();
      return true;
    }
    releaseCodecAndRing();

    if (want == CodecKind::AAC) {
      aacDec = AACInitDecoder();
      if (!aacDec) {
        Serial.printf("[radio] AACInitDecoder FAILED (OOM, freeHeap=%u)\n",
                      (unsigned)ESP.getFreeHeap());
        setStateText("AAC decoder OOM");
        return false;
      }
    }
    else {
      mp3Dec = MP3InitDecoder();
      if (!mp3Dec) {
        Serial.printf("[radio] MP3InitDecoder FAILED (OOM, freeHeap=%u)\n",
                      (unsigned)ESP.getFreeHeap());
        setStateText("MP3 decoder OOM");
        return false;
      }
    }
    activeCodec = want;

    xSemaphoreTake(mutex_, portMAX_DELAY);
    strncpy(codec_, (want == CodecKind::AAC) ? "AAC" : "MP3", sizeof(codec_) - 1);
    codec_[sizeof(codec_) - 1] = 0;
    xSemaphoreGive(mutex_);

    // Allocate stream ring buffer AFTER decoder: grabs 2 KB pages from unused
    // pure 32-bit IRAM first (keeping 1 KB pure IRAM free), then safely spills
    // into surplus 8-bit DRAM while preserving an 18 KB DMA DRAM floor.
    if (!mp3Ring_.init(MP3_RING_SIZE, /*preferIram=*/true, /*minIramReserve=*/1024,
                       /*allowDramSpill=*/true, /*minDramReserve=*/18432)) {
      Serial.printf("[radio] FAILED to allocate stream ring buffer (freeHeap=%u)\n",
                    (unsigned)ESP.getFreeHeap());
      releaseCodecAndRing();
      setStateText("OOM allocating stream buffer");
      return false;
    }

    prebufTarget = MP3_PREBUF_BYTES;
    size_t halfCap = mp3Ring_.capacity() / 2;
    if (prebufTarget > halfCap) prebufTarget = halfCap;
    if (prebufTarget < 1024) prebufTarget = 1024;
    size_t maxPrebuf = (mp3Ring_.capacity() * 3) / 4;
    if (prebufTarget > maxPrebuf) prebufTarget = maxPrebuf;

    Serial.printf("[radio] %s decoder ready + ring=%u B (iram=%u B, dram=%u B, prebuf=%u B, freeDma=%u, freeHeap=%u)\n",
                  (want == CodecKind::AAC) ? "AAC" : "MP3",
                  (unsigned)mp3Ring_.capacity(),
                  (unsigned)mp3Ring_.iramBytes(),
                  (unsigned)mp3Ring_.dramBytes(),
                  (unsigned)prebufTarget,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT),
                  (unsigned)ESP.getFreeHeap());
    return true;
  };

  static uint8_t  rxBuf[512];
  static uint8_t  inBuf[MAINBUF_SIZE + 64];
  static int16_t  pcmOut[MAX_NGRAN * MAX_NCHAN * MAX_NSAMP];
  static char     currentUrl[320];
  static char     line[320];
  static char     reqBuf[384];
  static ParsedHttpUrl u;

  int sock = -1;
  uint32_t backoffMs = 1000;

  while (!stopReq_) {
    if (WiFi.status() != WL_CONNECTED || scanHold_) {
      connected_ = false;
      setStateText(scanHold_ ? "paused for BT scan" : "waiting for Wi-Fi");
      vTaskDelay(pdMS_TO_TICKS(150));
      continue;
    }

    reconnectReq_ = false;

    xSemaphoreTake(mutex_, portMAX_DELAY);
    strncpy(currentUrl, effectiveUrl_, sizeof(currentUrl) - 1);
    currentUrl[sizeof(currentUrl) - 1] = 0;
    xSemaphoreGive(mutex_);

    int icyMetaInt = 0;
    int icyBrKbps  = 0;
    char contentType[48] = {0};
    bool gotStream = false;

    // Follow up to 6 HTTP redirects
    for (int hop = 0; hop < 6 && !stopReq_; hop++) {
      if (!parseHttpUrl(currentUrl, u)) {
        setStateText("invalid URL");
        break;
      }

      setStateText("connecting...");
      Serial.printf("[radio] connecting (%d): http://%s:%u%s\n",
                    hop + 1, u.host, (unsigned)u.port, u.path);

      if (sock >= 0) { lwip_close(sock); sock = -1; }
      sock = openTcpSocket(u.host, u.port, 6000);
      if (sock < 0) {
        Serial.printf("[radio] TCP connect failed to %s:%u (errno=%d)\n",
                      u.host, (unsigned)u.port, errno);
        setStateText("connect failed");
        break;
      }

      int rlen = snprintf(reqBuf, sizeof(reqBuf),
                          "GET %s HTTP/1.0\r\n"
                          "Host: %s\r\n"
                          "User-Agent: ESPstreamer/1.0\r\n"
                          "Accept: */*\r\n"
                          "Connection: close\r\n\r\n",
                          u.path, u.host);
      if (rlen <= 0 || !sendAll(sock, reqBuf, (size_t)rlen, 4000)) {
        setStateText("HTTP send failed");
        lwip_close(sock); sock = -1;
        break;
      }

      if (!readHttpLineSock(sock, line, sizeof(line), 6000)) {
        Serial.println("[radio] HTTP status timeout");
        setStateText("HTTP timeout");
        lwip_close(sock); sock = -1;
        break;
      }

      int statusCode = 0;
      const char* sp = strchr(line, ' ');
      if (sp) statusCode = atoi(sp + 1);

      char location[320] = {0};
      icyMetaInt = 0;
      icyBrKbps  = 0;
      contentType[0] = 0;

      while (readHttpLineSock(sock, line, sizeof(line), 4000)) {
        if (line[0] == 0) break;
        if (strncasecmp(line, "Location:", 9) == 0) {
          const char* v = line + 9;
          while (*v == ' ' || *v == '\t') v++;
          strncpy(location, v, sizeof(location) - 1);
          location[sizeof(location) - 1] = 0;
        }
        else if (strncasecmp(line, "Content-Type:", 13) == 0) {
          const char* v = line + 13;
          while (*v == ' ' || *v == '\t') v++;
          strncpy(contentType, v, sizeof(contentType) - 1);
          contentType[sizeof(contentType) - 1] = 0;
        }
        else if (strncasecmp(line, "icy-name:", 9) == 0) {
          const char* v = line + 9;
          while (*v == ' ' || *v == '\t') v++;
          xSemaphoreTake(mutex_, portMAX_DELAY);
          strncpy(stationName_, v, sizeof(stationName_) - 1);
          stationName_[sizeof(stationName_) - 1] = 0;
          xSemaphoreGive(mutex_);
        }
        else if (strncasecmp(line, "icy-metaint:", 12) == 0) {
          icyMetaInt = atoi(line + 12);
        }
        else if (strncasecmp(line, "icy-br:", 7) == 0) {
          icyBrKbps = atoi(line + 7);
        }
      }

      if ((statusCode == 301 || statusCode == 302 || statusCode == 303 ||
           statusCode == 307 || statusCode == 308) && location[0]) {
        Serial.printf("[radio] HTTP %d -> %s\n", statusCode, location);
        if (location[0] == '/') {
          snprintf(currentUrl, sizeof(currentUrl), "http://%s:%u%s",
                   u.host, (unsigned)u.port, location);
        }
        else {
          normalizeUrl(location, currentUrl, sizeof(currentUrl));
        }
        lwip_close(sock); sock = -1;
        continue;
      }

      if (statusCode == 200) {
        gotStream = true;
        Serial.printf("[radio] HTTP 200 OK! station=\"%s\" type=\"%s\" br=%d metaint=%d\n",
                      stationName_, contentType, icyBrKbps, icyMetaInt);
        break;
      }

      Serial.printf("[radio] unexpected HTTP %d\n", statusCode);
      lwip_close(sock); sock = -1;
      break;
    }

    if (!gotStream) {
      if (sock >= 0) { lwip_close(sock); sock = -1; }
      connected_ = false;
      if (stopReq_) break;
      reconnects_++;
      vTaskDelay(pdMS_TO_TICKS(backoffMs));
      if (backoffMs < 4000) backoffMs += 1000;
      continue;
    }

    // Auto-detect AAC vs MP3 from Content-Type or URL path
    bool isAac = (strcasestr(contentType, "aac") != nullptr) ||
                 (strcasestr(currentUrl, ".aac") != nullptr) ||
                 (strcasestr(currentUrl, "/aac/") != nullptr);
    if (!ensureCodecAndRing(isAac ? CodecKind::AAC : CodecKind::MP3)) {
      if (sock >= 0) { lwip_close(sock); sock = -1; }
      connected_ = false;
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }

    if (icyBrKbps > 0) bitrateKbps_ = icyBrKbps;
    connected_ = true;
    buffering_ = true;
    backoffMs  = 1000;
    setStateText("streaming");

    int bytesUntilMeta = icyMetaInt;
    int metaBytesLeft  = 0;
    uint32_t lastRxMs  = millis();

    int bytesLeft = 0;
    uint8_t* readPtr = inBuf;
    hasPrev_ = false;
    resampPhase_ = 0;

    // Interleaved non-blocking lwIP recv + MP3/AAC decode loop!
    while (sock >= 0 && WiFi.status() == WL_CONNECTED &&
           !reconnectReq_ && !scanHold_ && !stopReq_) {
      bool didWork = false;
      bool sockClosed = false;

      // 1) Aggressively drain available TCP bytes out of lwIP DMA pbufs into
      //    our large IRAM/DRAM stream ring (up to 4 x 512 B per pass).
      for (int burst = 0; burst < 4; burst++) {
        size_t space = mp3Ring_.freeSpace();
        if (space < 64) {
          lastRxMs = millis();  // intentional backpressure
          break;
        }
        size_t toRead = sizeof(rxBuf);
        if (toRead > space) toRead = space;
        int n = lwip_recv(sock, rxBuf, toRead, MSG_DONTWAIT);
        if (n > 0) {
          didWork = true;
          lastRxMs = millis();
          bytesRx_ += (uint32_t)n;
          if (icyMetaInt <= 0) {
            mp3Ring_.write(rxBuf, (size_t)n);
          }
          else {
            int pos = 0;
            while (pos < n) {
              if (metaBytesLeft > 0) {
                int skip = (n - pos) < metaBytesLeft ? (n - pos) : metaBytesLeft;
                pos += skip;
                metaBytesLeft -= skip;
                if (metaBytesLeft == 0) bytesUntilMeta = icyMetaInt;
              }
              else if (bytesUntilMeta == 0) {
                metaBytesLeft = (int)rxBuf[pos++] * 16;
                if (metaBytesLeft == 0) bytesUntilMeta = icyMetaInt;
              }
              else {
                int chunk = (n - pos) < bytesUntilMeta ? (n - pos) : bytesUntilMeta;
                mp3Ring_.write(rxBuf + pos, (size_t)chunk);
                pos += chunk;
                bytesUntilMeta -= chunk;
              }
            }
          }
          if ((size_t)n < toRead) break;  // socket buffer drained for now
        }
        else if (n == 0) {
          Serial.println("[radio] remote closed stream");
          sockClosed = true;
          break;
        }
        else if (errno != EAGAIN && errno != EWOULDBLOCK) {
          Serial.printf("[radio] recv error errno=%d\n", errno);
          sockClosed = true;
          break;
        }
        else {
          if (millis() - lastRxMs > 8000) {
            Serial.println("[radio] stream stalled >8s — reconnecting");
            sockClosed = true;
          }
          break;
        }
      }
      if (sockClosed) break;

      // 2) Pre-buffer check before decoding
      if (buffering_) {
        if (mp3Ring_.available() >= prebufTarget) {
          buffering_ = false;
          Serial.printf("[radio] pre-buffer ready (%u B / %u B) — playing %s to BT!\n",
                        (unsigned)mp3Ring_.available(), (unsigned)mp3Ring_.capacity(),
                        (activeCodec == CodecKind::AAC) ? "AAC" : "MP3");
        }
        else {
          if (!didWork) vTaskDelay(pdMS_TO_TICKS(4));
          continue;
        }
      }

      // 3) Decode one full frame (MP3 or AAC) whenever PCM ring has room for an
      //    entire resampled frame (~4,236 B for MP3, ~3,764 B for AAC) so
      //    resampleAndPush() never blocks mid-frame!
      size_t pcmNeed = (activeCodec == CodecKind::AAC) ? 3840 : 4352;
      if (pcmRing_ && pcmRing_->capacity() < 6144) pcmNeed = 512;
      if (pcmRing_ && pcmRing_->freeSpace() >= pcmNeed) {
        if (readPtr > inBuf && bytesLeft > 0) {
          memmove(inBuf, readPtr, (size_t)bytesLeft);
        }
        readPtr = inBuf;

        size_t want = sizeof(inBuf) - (size_t)bytesLeft;
        if (want > 0) {
          bytesLeft += (int)mp3Ring_.read(inBuf + bytesLeft, want);
        }

        if (activeCodec == CodecKind::AAC) {
          if (bytesLeft >= 64) {
            int offset = AACFindSyncWord(readPtr, bytesLeft);
            if (offset < 0) {
              inBuf[0] = readPtr[bytesLeft - 1];
              readPtr = inBuf;
              bytesLeft = 1;
            }
            else {
              readPtr += offset;
              bytesLeft -= offset;
              if (bytesLeft < AAC_MAINBUF_SIZE && mp3Ring_.available() > 0) {
                if (readPtr > inBuf) {
                  memmove(inBuf, readPtr, (size_t)bytesLeft);
                  readPtr = inBuf;
                }
                bytesLeft += (int)mp3Ring_.read(inBuf + bytesLeft, sizeof(inBuf) - (size_t)bytesLeft);
              }

              int err = AACDecode(aacDec, &readPtr, &bytesLeft, pcmOut);
              if (err == ERR_AAC_NONE) {
                didWork = true;
                AACFrameInfo info;
                AACGetLastFrameInfo(aacDec, &info);
                int sr = info.sampRateOut > 0 ? info.sampRateOut : info.sampRateCore;
                if (sr > 0 && info.nChans > 0 && info.outputSamps > 0) {
                  sampleRate_  = sr;
                  channels_    = info.nChans;
                  if (info.bitRate > 0) bitrateKbps_ = info.bitRate / 1000;
                  else if (icyBrKbps > 0) bitrateKbps_ = icyBrKbps;
                  framesDecoded_++;
                  int samplesPerCh = info.outputSamps / info.nChans;
                  resampleAndPush(pcmOut, samplesPerCh, info.nChans, sr);
                }
              }
              else if (err == ERR_AAC_INDATA_UNDERFLOW) {
                if (mp3Ring_.available() == 0) buffering_ = true;
              }
              else {
                if (bytesLeft > 1) { readPtr++; bytesLeft--; }
                else bytesLeft = 0;
              }
            }
          }
          else if (mp3Ring_.available() == 0) {
            buffering_ = true;
          }
        }
        else {
          if (bytesLeft >= 128) {
            int offset = MP3FindSyncWord(readPtr, bytesLeft);
            if (offset < 0) {
              inBuf[0] = readPtr[bytesLeft - 1];
              readPtr = inBuf;
              bytesLeft = 1;
            }
            else {
              readPtr += offset;
              bytesLeft -= offset;
              if (bytesLeft < MAINBUF_SIZE && mp3Ring_.available() > 0) {
                if (readPtr > inBuf) {
                  memmove(inBuf, readPtr, (size_t)bytesLeft);
                  readPtr = inBuf;
                }
                bytesLeft += (int)mp3Ring_.read(inBuf + bytesLeft, sizeof(inBuf) - (size_t)bytesLeft);
              }

              int err = MP3Decode(mp3Dec, &readPtr, &bytesLeft, pcmOut, 0);
              if (err == ERR_MP3_NONE) {
                didWork = true;
                MP3FrameInfo info;
                MP3GetLastFrameInfo(mp3Dec, &info);
                if (info.samprate > 0 && info.nChans > 0 && info.outputSamps > 0) {
                  sampleRate_  = info.samprate;
                  channels_    = info.nChans;
                  bitrateKbps_ = info.bitrate / 1000;
                  framesDecoded_++;
                  int samplesPerCh = info.outputSamps / info.nChans;
                  resampleAndPush(pcmOut, samplesPerCh, info.nChans, info.samprate);
                }
              }
              else if (err == ERR_MP3_INDATA_UNDERFLOW || err == ERR_MP3_MAINDATA_UNDERFLOW) {
                if (mp3Ring_.available() == 0) buffering_ = true;
              }
              else {
                if (bytesLeft > 1) { readPtr++; bytesLeft--; }
                else bytesLeft = 0;
              }
            }
          }
          else if (mp3Ring_.available() == 0) {
            buffering_ = true;
          }
        }
      }

      // Only sleep 1 ms when neither network nor decode had work to do, or when
      // PCM is already nearly full (< 1 frame of space left).
      if (!didWork || (pcmRing_ && pcmRing_->freeSpace() < pcmNeed)) {
        vTaskDelay(1);
      }
      else {
        taskYIELD();
      }
    }

    if (sock >= 0) { lwip_close(sock); sock = -1; }
    connected_ = false;
    if (stopReq_) break;
    if (scanHold_) {
      setStateText("paused for BT scan");
      continue;
    }
    if (!reconnectReq_) {
      reconnects_++;
      setStateText("reconnecting...");
      Serial.println("[radio] stream closed — reconnecting in 1s");
      vTaskDelay(pdMS_TO_TICKS(1000));
    }
    else {
      Serial.println("[radio] switching stream immediately...");
    }
  }

  if (sock >= 0) { lwip_close(sock); sock = -1; }
  releaseCodecAndRing();
  connected_  = false;
  taskHandle_ = nullptr;
  vTaskDelete(nullptr);
}
