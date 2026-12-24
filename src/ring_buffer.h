/*
ring_buffer.h - ESPstreamer
Lock-free single-producer / single-consumer (SPSC) paged ring buffer backed by
aligned 32-bit words, capable of living in ESP32 internal 32-bit IRAM
(MALLOC_CAP_EXEC | MALLOC_CAP_32BIT) with zero 8-bit/16-bit accesses.

Why paged 32-bit words?
- On non-PSRAM ESP32, 8-bit DMA DRAM is tight when Wi-Fi + Classic BT A2DP run
  together, while tens of KB of 32-bit-only IRAM sit unused.
- ESP32 IRAM traps on 8-bit/16-bit loads/stores (LoadStoreError), so every
  access to backing pages uses `volatile uint32_t*` aligned 32-bit reads/writes
  (preventing GCC -O2 from turning loops into byte-wise memcpy/memset).
- 4 KB paging harvests multiple non-contiguous IRAM/DRAM blocks cleanly without
  requiring one giant contiguous allocation.
*/
#pragma once
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <atomic>
#include <cstdint>
#include <cstring>

class SpscRingBuffer {
public:
  static constexpr size_t PAGE_SHIFT = 11;
  static constexpr size_t PAGE_BYTES = 1u << PAGE_SHIFT;        // 2048 bytes
  static constexpr size_t PAGE_MASK  = PAGE_BYTES - 1;          // 2047
  static constexpr size_t PAGE_WORDS = PAGE_BYTES / 4;          // 512 words
  static constexpr size_t MAX_PAGES  = 24;                      // up to 48 KB

  SpscRingBuffer() = default;
  ~SpscRingBuffer() { freeBuf(); }

  // Allocate up to `targetBytes` (rounded up to 4 KB pages, max 64 KB):
  // 1) Grabs 4 KB pages from 32-bit IRAM first (keeping `minIramReserve` free).
  // 2) If still below `targetBytes` and `allowDramSpill` is true, grabs 4 KB
  //    pages from 8-bit internal DRAM while keeping `minDramReserve` DMA DRAM free.
  bool init(size_t targetBytes,
            bool   preferIram     = true,
            size_t minIramReserve = 4096,
            bool   allowDramSpill = true,
            size_t minDramReserve = 24576) {
    freeBuf();

    size_t targetPages = (targetBytes + PAGE_BYTES - 1) / PAGE_BYTES;
    if (targetPages == 0) targetPages = 1;
    if (targetPages > MAX_PAGES) targetPages = MAX_PAGES;

    if (preferIram) {
      // On ESP32, SRAM1 D/IRAM advertises MALLOC_CAP_EXEC | MALLOC_CAP_32BIT
      // AND aliases into 0x400A0000+ when allocated as EXEC, while still
      // consuming 8-bit DMA DRAM! Measure MALLOC_CAP_DMA | MALLOC_CAP_8BIT
      // before and after each alloc: only keep pages that cost 0 DMA DRAM
      // (true pure 32-bit IRAM in 0x40080000..0x4009FFFF).
      while (numPages_ < targetPages) {
        size_t dmaBefore = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        void* p = heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
        if (!p) break;
        size_t dmaAfter = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        if (dmaAfter + 256 < dmaBefore) {
          // Pure IRAM is exhausted; allocator dipped into D/IRAM (DMA DRAM).
          heap_caps_free(p);
          break;
        }
        // Check we didn't drop pure IRAM below minIramReserve.
        if (minIramReserve > 0) {
          size_t rBefore = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
          void* probe = heap_caps_malloc(minIramReserve, MALLOC_CAP_EXEC | MALLOC_CAP_32BIT);
          size_t rAfter = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
          bool pureReserveOk = (probe != nullptr && rAfter + 256 >= rBefore);
          if (probe) heap_caps_free(probe);
          if (!pureReserveOk) {
            heap_caps_free(p);
            break;
          }
        }
        zeroPage32(static_cast<volatile uint32_t*>(p));
        pages_[numPages_++] = static_cast<volatile uint32_t*>(p);
        iramPages_++;
      }
    }

    if (allowDramSpill) {
      while (numPages_ < targetPages) {
        size_t freeDma = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        size_t blkDma  = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        // Always ensure at least 1 page if IRAM gave 0, otherwise honor minDramReserve.
        if (numPages_ > 0 && (freeDma < PAGE_BYTES + minDramReserve || blkDma < PAGE_BYTES)) {
          break;
        }
        void* p = heap_caps_malloc(PAGE_BYTES, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        if (!p) break;
        zeroPage32(static_cast<volatile uint32_t*>(p));
        pages_[numPages_++] = static_cast<volatile uint32_t*>(p);
        dramPages_++;
      }
    }

    if (numPages_ == 0) {
      capBytes_ = 0;
      return false;
    }

    capBytes_ = numPages_ * PAGE_BYTES;
    head_.store(0, std::memory_order_relaxed);
    tail_.store(0, std::memory_order_relaxed);
    return true;
  }

  void freeBuf() {
    for (size_t i = 0; i < numPages_; i++) {
      if (pages_[i]) {
        heap_caps_free(const_cast<uint32_t*>(pages_[i]));
        pages_[i] = nullptr;
      }
    }
    numPages_  = 0;
    iramPages_ = 0;
    dramPages_ = 0;
    capBytes_  = 0;
    head_.store(0, std::memory_order_relaxed);
    tail_.store(0, std::memory_order_relaxed);
  }

  void clear() {
    tail_.store(head_.load(std::memory_order_acquire), std::memory_order_release);
  }

  // Keep 4 bytes (1 full 32-bit word) guard between head and tail so full/empty
  // are unambiguous and head/tail never collide in the same 32-bit word when full.
  size_t capacity() const { return capBytes_ >= 4 ? capBytes_ - 4 : 0; }
  size_t iramBytes() const { return iramPages_ * PAGE_BYTES; }
  size_t dramBytes() const { return dramPages_ * PAGE_BYTES; }

  size_t available() const {
    if (capBytes_ == 0) return 0;
    size_t h = head_.load(std::memory_order_acquire);
    size_t t = tail_.load(std::memory_order_acquire);
    return (h >= t) ? (h - t) : (capBytes_ - t + h);
  }

  size_t freeSpace() const {
    if (capBytes_ < 4) return 0;
    return (capBytes_ - 4) - available();
  }

  // Producer: write up to `len` bytes. Returns actual bytes written.
  size_t write(const uint8_t* data, size_t len) {
    if (capBytes_ < 4 || !data || len == 0) return 0;
    size_t h = head_.load(std::memory_order_relaxed);
    size_t t = tail_.load(std::memory_order_acquire);
    size_t used  = (h >= t) ? (h - t) : (capBytes_ - t + h);
    size_t space = (capBytes_ - 4) - used;
    if (len > space) len = space;
    if (len == 0) return 0;

    size_t rem = len;
    const uint8_t* src = data;

    // 1) Align `h` to a 4-byte word boundary (0..3 bytes)
    while (rem > 0 && (h & 3u) != 0) {
      writeByteAt(h, *src++);
      h++;
      if (h == capBytes_) h = 0;
      rem--;
    }

    // 2) Bulk 32-bit word copy page-by-page (strictly aligned 32-bit stores)
    while (rem >= 4) {
      size_t pageIdx = h >> PAGE_SHIFT;
      size_t pageOff = h & PAGE_MASK;
      size_t wordsAvailInPage = (PAGE_BYTES - pageOff) >> 2;
      size_t wordsToCopy = rem >> 2;
      if (wordsToCopy > wordsAvailInPage) wordsToCopy = wordsAvailInPage;

      volatile uint32_t* dst = pages_[pageIdx] + (pageOff >> 2);
      for (size_t i = 0; i < wordsToCopy; i++) {
        uint32_t w = static_cast<uint32_t>(src[0]) |
                     (static_cast<uint32_t>(src[1]) << 8) |
                     (static_cast<uint32_t>(src[2]) << 16) |
                     (static_cast<uint32_t>(src[3]) << 24);
        dst[i] = w;
        src += 4;
      }

      size_t bytesDone = wordsToCopy << 2;
      h += bytesDone;
      if (h == capBytes_) h = 0;
      rem -= bytesDone;
    }

    // 3) Trailing 1..3 bytes
    while (rem > 0) {
      writeByteAt(h, *src++);
      h++;
      if (h == capBytes_) h = 0;
      rem--;
    }

    head_.store(h, std::memory_order_release);
    return len;
  }

  // Consumer: read up to `len` bytes. Returns actual bytes read.
  size_t read(uint8_t* out, size_t len) {
    if (capBytes_ < 4 || !out || len == 0) return 0;
    size_t t = tail_.load(std::memory_order_relaxed);
    size_t h = head_.load(std::memory_order_acquire);
    size_t avail = (h >= t) ? (h - t) : (capBytes_ - t + h);
    if (len > avail) len = avail;
    if (len == 0) return 0;

    size_t rem = len;
    uint8_t* dst = out;

    // 1) Align `t` to a 4-byte word boundary (0..3 bytes)
    while (rem > 0 && (t & 3u) != 0) {
      *dst++ = readByteAt(t);
      t++;
      if (t == capBytes_) t = 0;
      rem--;
    }

    // 2) Bulk 32-bit word read page-by-page (strictly aligned 32-bit loads)
    while (rem >= 4) {
      size_t pageIdx = t >> PAGE_SHIFT;
      size_t pageOff = t & PAGE_MASK;
      size_t wordsAvailInPage = (PAGE_BYTES - pageOff) >> 2;
      size_t wordsToCopy = rem >> 2;
      if (wordsToCopy > wordsAvailInPage) wordsToCopy = wordsAvailInPage;

      const volatile uint32_t* src = pages_[pageIdx] + (pageOff >> 2);
      for (size_t i = 0; i < wordsToCopy; i++) {
        uint32_t w = src[i];
        dst[0] = static_cast<uint8_t>(w & 0xFFu);
        dst[1] = static_cast<uint8_t>((w >> 8) & 0xFFu);
        dst[2] = static_cast<uint8_t>((w >> 16) & 0xFFu);
        dst[3] = static_cast<uint8_t>((w >> 24) & 0xFFu);
        dst += 4;
      }

      size_t bytesDone = wordsToCopy << 2;
      t += bytesDone;
      if (t == capBytes_) t = 0;
      rem -= bytesDone;
    }

    // 3) Trailing 1..3 bytes
    while (rem > 0) {
      *dst++ = readByteAt(t);
      t++;
      if (t == capBytes_) t = 0;
      rem--;
    }

    tail_.store(t, std::memory_order_release);
    return len;
  }

  // Consumer: discard up to `len` oldest bytes.
  size_t discard(size_t len) {
    if (capBytes_ < 4 || len == 0) return 0;
    size_t t = tail_.load(std::memory_order_relaxed);
    size_t h = head_.load(std::memory_order_acquire);
    size_t avail = (h >= t) ? (h - t) : (capBytes_ - t + h);
    if (len > avail) len = avail;
    if (len == 0) return 0;
    t += len;
    if (t >= capBytes_) t -= capBytes_;
    tail_.store(t, std::memory_order_release);
    return len;
  }

private:
  static void zeroPage32(volatile uint32_t* p) {
    for (size_t i = 0; i < PAGE_WORDS; i++) p[i] = 0;
  }

  inline void writeByteAt(size_t pos, uint8_t b) {
    volatile uint32_t* p = pages_[pos >> PAGE_SHIFT] + ((pos & PAGE_MASK) >> 2);
    uint32_t shift = (pos & 3u) * 8u;
    uint32_t w = *p;
    w = (w & ~(0xFFu << shift)) | (static_cast<uint32_t>(b) << shift);
    *p = w;
  }

  inline uint8_t readByteAt(size_t pos) const {
    const volatile uint32_t* p = pages_[pos >> PAGE_SHIFT] + ((pos & PAGE_MASK) >> 2);
    uint32_t shift = (pos & 3u) * 8u;
    return static_cast<uint8_t>((*p >> shift) & 0xFFu);
  }

  volatile uint32_t* pages_[MAX_PAGES] = {nullptr};
  size_t numPages_  = 0;
  size_t iramPages_ = 0;
  size_t dramPages_ = 0;
  size_t capBytes_  = 0;
  std::atomic<size_t> head_{0};
  std::atomic<size_t> tail_{0};
};
