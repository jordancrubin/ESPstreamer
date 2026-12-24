/*
radio_stream.h - ESPstreamer
Single-task HTTP MP3/AAC-LC streamer + Helix decoder + 44.1 kHz stereo resampler.
Unified Core 1 task saves ~4.6 KB DMA RAM while streaming alongside Wi-Fi + BT A2DP.
*/
#pragma once
#include <Arduino.h>
#include "ring_buffer.h"

struct RadioStreamStatus {
  bool     running;
  bool     connected;
  bool     buffering;
  bool     paused;
  bool     muted;
  uint8_t  volume;           // 0..100
  int      sampleRate;       // source MP3 sample rate (e.g. 48000)
  int      channels;         // 1 or 2
  int      bitrateKbps;      // e.g. 128
  size_t   mp3BufBytes;
  size_t   mp3BufCap;
  size_t   pcmBufBytes;
  size_t   pcmBufCap;
  uint32_t bytesRx;
  uint32_t framesDecoded;
  uint32_t reconnects;
  char     stationName[64];
  char     streamUrl[192];
  char     effectiveUrl[192];
  char     stateText[48];
  char     codec[8];
};

class RadioStream {
public:
  void initConfig();
  bool begin(SpscRingBuffer* pcmRing);
  void stop();
  bool isRunning() const { return started_; }

  void setBtStreaming(bool active) { btStreaming_ = active; }
  void setScanHold(bool hold) { scanHold_ = hold; }

  bool setUrl(const char* url);
  void setVolume(uint8_t vol);   // 0..100
  void setMuted(bool muted);
  void setPaused(bool paused);
  void forceReconnect();

  RadioStreamStatus getStatus() const;

  static void normalizeUrl(const char* input, char* out, size_t outSize);

private:
  static void taskTrampoline(void* arg);
  void streamTask();

  void loadSettings();
  void setStateText(const char* txt);
  void resampleAndPush(const int16_t* inPcm, int samplesPerCh, int nChans, int srcRate);

  SpscRingBuffer  mp3Ring_;
  SpscRingBuffer* pcmRing_ = nullptr;
  SemaphoreHandle_t mutex_ = nullptr;

  TaskHandle_t taskHandle_ = nullptr;

  volatile bool started_       = false;
  volatile bool stopReq_       = false;
  volatile bool btStreaming_   = false;
  volatile bool scanHold_      = false;
  volatile bool connected_     = false;
  volatile bool buffering_     = true;
  volatile bool paused_        = false;
  volatile bool muted_         = false;
  volatile bool reconnectReq_  = false;
  volatile uint8_t volume_     = 85;

  volatile int      sampleRate_    = 0;
  volatile int      channels_      = 0;
  volatile int      bitrateKbps_   = 0;
  volatile uint32_t bytesRx_       = 0;
  volatile uint32_t framesDecoded_ = 0;
  volatile uint32_t reconnects_    = 0;

  char stationName_[64]   = {0};
  char streamUrl_[192]    = {0};
  char effectiveUrl_[192] = {0};
  char stateText_[48]     = {0};
  char codec_[8]          = "MP3";

  // Resampler state (owned exclusively by streamTask on Core 1)
  uint32_t resampPhase_ = 0;
  int16_t  prevL_       = 0;
  int16_t  prevR_       = 0;
  bool     hasPrev_     = false;
};
