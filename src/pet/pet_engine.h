// Core-1 Desktop Pet Engine (v9.0):
// - Zero-stall full-pack esp_partition_mmap (0 esp_partition_read calls after boot)
// - Native SPI2 GDMA async display + independent 3 KB HUD DMA bar
// - Pre-decoded N+1 LZMA1 frame overlapped with N GDMA transfer
// - 12-step @ 60 Hz smoothstep SWAR crossfade transitions from PSRAM endpoints
// - Non-blocking GPIO0 button & thread-safe PetBus IPC integration
#pragma once

#include <Arduino.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <esp_psram.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "../core/lzma_stream.h"
#include "pet_assets.h"
#include "pet_display.h"
#include "../core/event_bus.h"
#include "pet_hud.h"
#include "pet_render.h"

class PetEngine {
public:
  using LogFn = void (*)(const char* line);

  static constexpr uint8_t kActionLion = 0;
  static constexpr uint8_t kActionHappy = 2;
  static constexpr uint8_t kActionAlert = 4;
  static constexpr uint16_t kPetY = PetHud::kHudHeight;  // 12
  static constexpr int kBootButtonPin = 0;
  static constexpr uint32_t kTaskStackBytes = 6144u;
  static constexpr UBaseType_t kTaskPriority = 3;
  static constexpr uint32_t kHudPrintRefreshMs = 100u;   // <=10 Hz HUD refresh during printing

  struct PackHeader {
    char magic[8];
    uint32_t version, width, height, actions, frames, length, crc32;
    uint32_t dictSize, lzmaProps, paletteMax, flags;
    uint8_t reserved[12];
  };
  static_assert(sizeof(PackHeader) == 64, "Asset header layout mismatch");

  void setLogger(LogFn fn) { logFn_ = fn; }

  bool begin(bool balanceEnabled) {
    balanceEnabled_ = balanceEnabled;
    requestedAction_ = -1;
    balance_ = -1.0f;
    btnRaw_ = true;
    btnStable_ = true;
    PetBus::init();

    // Configure BOOT button (GPIO0) non-blocking input pull-up.
    gpio_config_t btn{};
    btn.pin_bit_mask = (1ULL << kBootButtonPin);
    btn.mode = GPIO_MODE_INPUT;
    btn.pull_up_en = GPIO_PULLUP_ENABLE;
    btn.pull_down_en = GPIO_PULLDOWN_DISABLE;
    btn.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&btn);

    // Allocate persistent 32-byte aligned internal DMA buffers (40 KB total).
    petDmaBuf_ = static_cast<uint16_t*>(
        heap_caps_aligned_alloc(32, PetRender::kPetBytes,
                                MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    hudDmaBuf_ = static_cast<uint16_t*>(
        heap_caps_aligned_alloc(32, PetHud::kHudBytes,
                                MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!petDmaBuf_ || !hudDmaBuf_) {
      logf("[error] failed to allocate internal DMA framebuffers");
      return false;
    }

    // Allocate PSRAM endpoints for 60 Hz SWAR crossfade transitions (74 KB PSRAM).
    if (esp_psram_is_initialized() && esp_psram_get_size() > 0u) {
      transFromLE_ = static_cast<uint16_t*>(
          heap_caps_aligned_alloc(32, PetRender::kPetBytes,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      transToLE_ = static_cast<uint16_t*>(
          heap_caps_aligned_alloc(32, PetRender::kPetBytes,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    psramActive_ = (transFromLE_ != nullptr && transToLE_ != nullptr);

    if (!display_.begin()) return displayFault();

    // Crisp splash screen without Adafruit_GFX.
    memset(hudDmaBuf_, 0, PetHud::kHudBytes);
    memset(petDmaBuf_, 0, PetRender::kPetBytes);
    PetHud::drawCenteredTextBE(petDmaBuf_, PetRender::kPetWidth, PetRender::kPetHeight,
                               64, "waking up...", PetHud::kColNormal);
    if (!display_.pushWindowAsync(0, 0, PetHud::kHudWidth, PetHud::kHudHeight,
                                  hudDmaBuf_, PetHud::kHudBytes) ||
        !display_.pushWindowAsync(0, kPetY, PetRender::kPetWidth, PetRender::kPetHeight,
                                  petDmaBuf_, PetRender::kPetBytes)) return displayFault();
    display_.waitDone();
    if (!display_.isReady()) return displayFault();

    playbackOk_ = loadAssets();
    if (!playbackOk_) {
      memset(petDmaBuf_, 0, PetRender::kPetBytes);
      PetHud::drawCenteredTextBE(petDmaBuf_, PetRender::kPetWidth, PetRender::kPetHeight,
                                 58, "assets not ready", PetHud::kColCrit);
      if (!display_.pushWindowAsync(0, kPetY, PetRender::kPetWidth, PetRender::kPetHeight,
                                    petDmaBuf_, PetRender::kPetBytes)) return displayFault();
      display_.waitDone();
      if (!display_.isReady()) return displayFault();
    }

    fillBag(kActionLion);
    publishTelemetry();

    TaskHandle_t handle = nullptr;
    BaseType_t ok = xTaskCreatePinnedToCore(
        taskEntry, "pet_engine", kTaskStackBytes, this, kTaskPriority, &handle, 1);
    if (ok != pdPASS || !handle) {
      logf("[error] pet_engine task failed to start");
      return false;
    }
    PetBus::registerPetTask(handle);
    return true;
  }

  void formatPerfLine(char* dst, size_t dstLen) const {
    PetBus::PetTelemetry t{};
    PetBus::getPetTelemetry(&t);
    snprintf(dst, dstLen,
             "[perf] decode_us=%lu blit_us=%lu dma_sub_us=%lu dma_wait_us=%lu render_us=%lu "
             "max_render_ms=%lu trans_step_us=%lu mmap=%d psram=%d heap_int=%lu heap_min=%lu "
             "psram_free=%lu spi_errors=%lu hud_updates=%lu dma_windows=%lu dma_splits=%lu",
             static_cast<unsigned long>(t.lastDecodeUs),
             static_cast<unsigned long>(t.lastBlitUs),
             static_cast<unsigned long>(t.lastDmaSubmitUs),
             static_cast<unsigned long>(t.lastDmaWaitUs),
             static_cast<unsigned long>(t.lastRenderUs),
             static_cast<unsigned long>(t.maxRenderMs),
             static_cast<unsigned long>(t.maxTransitionStepUs),
             t.mmapActive ? 1 : 0,
             t.psramActive ? 1 : 0,
             static_cast<unsigned long>(t.freeInternalHeap),
             static_cast<unsigned long>(t.minFreeInternalHeap),
             static_cast<unsigned long>(t.freePsram),
             static_cast<unsigned long>(t.displayErrors),
             static_cast<unsigned long>(t.hudUpdates),
             static_cast<unsigned long>(t.dmaWindows),
             static_cast<unsigned long>(t.dmaSplits));
  }

private:
  // Internal DRAM hot working set (~69 KB static inside PetEngine).
  LzmaStreamDecoder lzma_{};
  uint8_t frameIdxBuf_[PET_FRAME_WIDTH * PET_FRAME_HEIGHT]{};
  uint16_t palLE_[256]{};
  uint16_t palBE_[256]{};
  PetDisplay display_{};

  // Heap-allocated once at boot (never reallocated).
  uint16_t* petDmaBuf_ = nullptr;
  uint16_t* hudDmaBuf_ = nullptr;
  uint16_t* transFromLE_ = nullptr;
  uint16_t* transToLE_ = nullptr;

  // Partition / mmap state.
  const esp_partition_t* assetPart_ = nullptr;
  const uint8_t* mmapPtr_ = nullptr;
  esp_partition_mmap_handle_t mmapHandle_ = 0;
  bool mmapActive_ = false;
  bool psramActive_ = false;

  // Playback state.
  LogFn logFn_ = nullptr;
  bool playbackOk_ = false;
  bool hasDisplayedFrame_ = false;
  bool transitionActive_ = false;
  uint8_t transitionStep_ = 0;
  int64_t transitionStartedAtUs_ = 0;
  uint32_t maxTransitionStepUs_ = 0;
  uint32_t lastTransitionMs_ = 0;

  uint8_t activeAction_ = kActionLion;
  uint16_t displayedFrame_ = 0;
  uint16_t renderedFrames_ = 0;
  bool preDecodedValid_ = false;
  uint16_t decodedFrameIdx_ = 0;
  uint32_t preDecodedUs_ = 0;

  int64_t nextFrameDueUs_ = 0;
  uint32_t cycleStartedAtMs_ = 0;
  uint32_t maxRenderMs_ = 0;
  uint32_t lastRenderUs_ = 0;
  uint32_t lastDecodeUs_ = 0;
  uint32_t lastBlitUs_ = 0;
  uint32_t lastDmaSubUs_ = 0;
  uint32_t lastDmaWaitUs_ = 0;
  uint32_t decodeErrors_ = 0;
  uint32_t displayErrors_ = 0;
  uint32_t totalCycles_ = 0;

  // Action bag / queue / test mode (all zero-initialized so gPetEngine stays in .bss, 0 B in Flash).
  int requestedAction_ = 0;
  uint8_t actionBag_[PET_ACTION_COUNT]{};
  uint8_t bagRemaining_ = 0;
  bool testPending_ = false;
  bool testMode_ = false;
  uint8_t testIndex_ = 0;
  uint8_t testedActions_ = 0;

  // Balance & HUD state.
  float balance_ = 0.0f;
  bool balanceEnabled_ = false;
  uint32_t lastHudPushMs_ = 0;
  uint32_t hudAnimPhase_ = 0;
  bool hudEverPushed_ = false;

  // Non-blocking GPIO0 button debounce state.
  bool btnRaw_ = false;
  bool btnStable_ = false;
  uint32_t btnChangedAtMs_ = 0;
  uint32_t btnPressedAtMs_ = 0;

  static bool partitionReadFallback(void* ctx, uint32_t offset, uint8_t* dst, size_t len) {
    auto* part = static_cast<const esp_partition_t*>(ctx);
    return esp_partition_read(part, offset, dst, len) == ESP_OK;
  }

  static void taskEntry(void* arg) {
    static_cast<PetEngine*>(arg)->runLoop();
  }

  void logf(const char* fmt, ...) const {
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (logFn_) logFn_(buf);
    else Serial.println(buf);
  }

  bool loadAssets() {
    assetPart_ = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, static_cast<esp_partition_subtype_t>(0x40), "pet_assets");
    if (!assetPart_ || PET_PACK_BYTES > assetPart_->size) {
      logf("[error] asset pack missing or partition too small");
      return false;
    }

    // Map full 15.02 MB pack once into DROM (230/512 MMU pages) -> ZERO esp_partition_read stalls!
    const void* mapped = nullptr;
    if (esp_partition_mmap(assetPart_, 0, PET_PACK_BYTES, ESP_PARTITION_MMAP_DATA,
                           &mapped, &mmapHandle_) == ESP_OK && mapped != nullptr) {
      mmapPtr_ = static_cast<const uint8_t*>(mapped);
      mmapActive_ = true;
    } else {
      mmapPtr_ = nullptr;
      mmapActive_ = false;
    }

    PackHeader header{};
    if (mmapActive_) {
      memcpy(&header, mmapPtr_, sizeof(header));
    } else if (esp_partition_read(assetPart_, 0, &header, sizeof(header)) != ESP_OK) {
      logf("[error] failed to read asset header");
      return false;
    }

    if (memcmp(header.magic, "PETLZMA9", 8) != 0 || header.version != 9u ||
        header.width != PET_FRAME_WIDTH || header.height != PET_FRAME_HEIGHT ||
        header.actions != PET_ACTION_COUNT || header.frames != PET_FRAME_COUNT ||
        header.length != PET_PACK_BYTES || header.crc32 != PET_PACK_CRC32 ||
        header.dictSize != LzmaStreamDecoder::kDictSize || header.lzmaProps != PET_LZMA_PROPS ||
        header.paletteMax > PET_MAX_PALETTE) {
      logf("[error] asset pack missing or does not match this firmware");
      return false;
    }

    logf("[assets] codec=PETLZMA9 actions=%u frames=%u bytes=%lu colors=%lu mode=%s",
         PET_ACTION_COUNT, PET_FRAME_COUNT, static_cast<unsigned long>(PET_PACK_BYTES),
         static_cast<unsigned long>(header.paletteMax), mmapActive_ ? "mmap" : "fallback");
    return true;
  }

  void fillBag(uint8_t skip) {
    bagRemaining_ = 0;
    for (uint8_t i = 0; i < PET_ACTION_COUNT; i++) {
      if (i != skip) actionBag_[bagRemaining_++] = i;
    }
    for (int i = bagRemaining_ - 1; i > 0; i--) {
      int j = static_cast<int>(esp_random() % static_cast<uint32_t>(i + 1));
      uint8_t tmp = actionBag_[i];
      actionBag_[i] = actionBag_[j];
      actionBag_[j] = tmp;
    }
  }

  uint8_t pickNext() {
    if (!bagRemaining_) fillBag(255u);
    if (bagRemaining_ > 1u && actionBag_[bagRemaining_ - 1u] == activeAction_) {
      uint8_t tmp = actionBag_[0];
      actionBag_[0] = actionBag_[bagRemaining_ - 1u];
      actionBag_[bagRemaining_ - 1u] = tmp;
    }
    return actionBag_[--bagRemaining_];
  }

  bool decodeFrameIntoIdx(uint16_t frameIdx, uint32_t* outDecodeUs) {
    const PetAction& act = petActions[activeAction_];
    const PetFrame& frm = petFrames[act.firstFrame + frameIdx];
    const size_t cropBytes = static_cast<size_t>(act.w) * act.h;
    if (cropBytes == 0u || cropBytes > sizeof(frameIdxBuf_) ||
        act.x + act.w > PET_FRAME_WIDTH || act.y + act.h > PET_FRAME_HEIGHT) {
      decodeErrors_++;
      logf("[error] invalid crop action=%s frame=%u", act.id, frameIdx);
      return false;
    }

    int64_t t0 = esp_timer_get_time();
    bool ok = lzma_.decode(frameIdxBuf_, cropBytes);
    uint32_t crc = ok ? esp_rom_crc32_le(0, frameIdxBuf_, static_cast<uint32_t>(cropBytes)) : 0u;
    int64_t dt = esp_timer_get_time() - t0;
    if (outDecodeUs) *outDecodeUs = dt > 0 ? static_cast<uint32_t>(dt) : 0u;

    if (!ok) {
      decodeErrors_++;
      logf("[error] LZMA decode action=%s frame=%u", act.id, frameIdx);
      return false;
    }
    if (crc != frm.crc32) {
      decodeErrors_++;
      logf("[error] frame CRC action=%s frame=%u", act.id, frameIdx);
      return false;
    }
    return true;
  }

  bool displayFault() {
    displayErrors_++;
    playbackOk_ = transitionActive_ = false;
    logf("[error] ST7735S SPI2 fault=%08lx", static_cast<unsigned long>(display_.fault()));
    publishTelemetry();
    return false;
  }

  bool startAction(uint8_t index) {
    if (index >= PET_ACTION_COUNT) return false;

    const bool doTransition = hasDisplayedFrame_ && psramActive_;
    if (doTransition) {
      // Snapshot current visual (in frameIdxBuf_ with OLD action geometry & native LE palette).
      const PetAction& prevAct = petActions[activeAction_];
      PetRender::expandFullFrameLE(frameIdxBuf_, transFromLE_,
                                   prevAct.x, prevAct.y, prevAct.w, prevAct.h, palLE_);
    }

    const PetAction& act = petActions[index];
    activeAction_ = index;
    displayedFrame_ = 0;
    renderedFrames_ = 0;
    preDecodedValid_ = false;
    decodedFrameIdx_ = 0;
    maxRenderMs_ = 0;

    if (act.paletteCount == 0u || act.paletteCount > PET_MAX_PALETTE ||
        act.paletteOffset + act.paletteCount * sizeof(uint16_t) != act.streamOffset ||
        act.streamOffset + act.streamLength > PET_PACK_BYTES) {
      decodeErrors_++;
      playbackOk_ = false;
      logf("[error] action metadata invalid id=%s", act.id);
      return false;
    }

    uint16_t rawPal[PET_MAX_PALETTE];
    if (mmapActive_) {
      memcpy(rawPal, mmapPtr_ + act.paletteOffset, act.paletteCount * sizeof(uint16_t));
    } else if (esp_partition_read(assetPart_, act.paletteOffset, rawPal,
                                  act.paletteCount * sizeof(uint16_t)) != ESP_OK) {
      decodeErrors_++;
      playbackOk_ = false;
      logf("[error] palette read failed id=%s", act.id);
      return false;
    }
    PetRender::buildPalettes(rawPal, act.paletteCount, palLE_, palBE_);

    bool initOk = mmapActive_
                      ? lzma_.initMemory(mmapPtr_ + act.streamOffset, act.streamLength)
                      : lzma_.init(partitionReadFallback,
                                   const_cast<esp_partition_t*>(assetPart_),
                                   act.streamOffset, act.streamLength);
    if (!initOk) {
      decodeErrors_++;
      playbackOk_ = false;
      logf("[error] action init failed id=%s", act.id);
      return false;
    }

    logf("[action] index=%u id=%s frames=%u duration=%lu",
         index, act.id, act.frameCount, static_cast<unsigned long>(act.durationMs));

    uint32_t decUs = 0;
    if (!decodeFrameIntoIdx(0u, &decUs)) {
      playbackOk_ = false;
      return false;
    }
    lastDecodeUs_ = decUs;
    decodedFrameIdx_ = 0;

    if (doTransition) {
      PetRender::expandFullFrameLE(frameIdxBuf_, transToLE_,
                                   act.x, act.y, act.w, act.h, palLE_);
      transitionActive_ = true;
      transitionStep_ = 0;
      transitionStartedAtUs_ = esp_timer_get_time();
      maxTransitionStepUs_ = 0;
      // Record frame 0 decode time cleanly; step 0 will run immediately on next tick.
      uint32_t decMs = (decUs + 500u) / 1000u;
      if (decMs > maxRenderMs_) maxRenderMs_ = decMs;
    } else {
      // Boot frame 0 (or non-PSRAM fallback): push full black-padded 128x148 before dirty-rect.
      uint32_t waitUs = display_.waitDone();
      if (!display_.isReady()) return displayFault();
      int64_t b0 = esp_timer_get_time();
      PetRender::blitFullFrameBE(frameIdxBuf_, petDmaBuf_, act.x, act.y, act.w, act.h, palBE_);
      uint32_t blitUs = static_cast<uint32_t>(esp_timer_get_time() - b0);
      uint32_t w2 = 0, subUs = 0;
      if (!display_.pushWindowAsync(0, kPetY, PetRender::kPetWidth, PetRender::kPetHeight,
                                    petDmaBuf_, PetRender::kPetBytes, &w2, &subUs)) return displayFault();
      recordFrameTimings(decUs, blitUs, waitUs + w2, subUs);

      hasDisplayedFrame_ = true;
      displayedFrame_ = 0;
      renderedFrames_ = 1;
      cycleStartedAtMs_ = millis();
      nextFrameDueUs_ = esp_timer_get_time() +
                        static_cast<int64_t>(petFrames[act.firstFrame].delayMs) * 1000LL;

      // Overlap frame 1 LZMA decode with frame 0 background GDMA.
      if (act.frameCount > 1u) {
        if (!decodeFrameIntoIdx(1u, &preDecodedUs_)) {
          playbackOk_ = false;
          return false;
        }
        preDecodedValid_ = true;
        decodedFrameIdx_ = 1;
      }
    }

    publishTelemetry();
    return true;
  }

  void recordFrameTimings(uint32_t decUs, uint32_t blitUs, uint32_t waitUs, uint32_t subUs) {
    lastDecodeUs_ = decUs;
    lastBlitUs_ = blitUs;
    lastDmaWaitUs_ = waitUs;
    lastDmaSubUs_ = subUs;
    lastRenderUs_ = decUs + blitUs + waitUs + subUs;
    uint32_t ms = (lastRenderUs_ + 500u) / 1000u;
    if (ms > maxRenderMs_) maxRenderMs_ = ms;
  }

  void stepTransition(int64_t nowUs) {
    int64_t dueUs = transitionStartedAtUs_ +
                    static_cast<int64_t>(transitionStep_) * PetRender::kTransitionStepUs;
    if (nowUs < dueUs) return;

    int64_t s0 = esp_timer_get_time();
    uint32_t waitUs = display_.waitDone();
    if (!display_.isReady()) { displayFault(); return; }
    uint8_t alpha = PetRender::kTransitionAlpha[transitionStep_];
    PetRender::blendFullFrameSwarToBE(transFromLE_, transToLE_, petDmaBuf_, alpha);
    uint32_t w2 = 0, subUs = 0;
    if (!display_.pushWindowAsync(0, kPetY, PetRender::kPetWidth, PetRender::kPetHeight,
                                  petDmaBuf_, PetRender::kPetBytes, &w2, &subUs)) {
      displayFault();
      return;
    }
    uint32_t stepUs = static_cast<uint32_t>(esp_timer_get_time() - s0);
    if (stepUs > maxTransitionStepUs_) maxTransitionStepUs_ = stepUs;
    lastDmaWaitUs_ = waitUs + w2;
    lastDmaSubUs_ = subUs;

    transitionStep_++;
    if (transitionStep_ >= PetRender::kTransitionSteps) {
      transitionActive_ = false;
      renderedFrames_ = 1;
      displayedFrame_ = 0;
      hasDisplayedFrame_ = true;
      const PetAction& act = petActions[activeAction_];

      int64_t endUs = esp_timer_get_time();
      lastTransitionMs_ = static_cast<uint32_t>((endUs - transitionStartedAtUs_) / 1000LL);
      uint32_t maxStepMs = (maxTransitionStepUs_ + 500u) / 1000u;

      cycleStartedAtMs_ = millis();
      nextFrameDueUs_ = endUs + static_cast<int64_t>(petFrames[act.firstFrame].delayMs) * 1000LL;

      logf("[transition] index=%u steps=%u elapsed=%lu max_step=%lu",
           activeAction_, PetRender::kTransitionSteps,
           static_cast<unsigned long>(lastTransitionMs_),
           static_cast<unsigned long>(maxStepMs));

      // Overlap frame 1 LZMA decode while final full-frame step 11 GDMA pushes in background!
      if (act.frameCount > 1u) {
        if (!decodeFrameIntoIdx(1u, &preDecodedUs_)) {
          playbackOk_ = false;
        } else {
          preDecodedValid_ = true;
          decodedFrameIdx_ = 1;
        }
      }
      publishTelemetry();
    }
  }

  void stepAnimation(int64_t nowUs) {
    const PetAction& act = petActions[activeAction_];
    if (nowUs < nextFrameDueUs_) return;

    if (displayedFrame_ + 1u < act.frameCount) {
      uint16_t nextIdx = displayedFrame_ + 1u;
      uint32_t decUs = 0;
      if (preDecodedValid_ && decodedFrameIdx_ == nextIdx) {
        decUs = preDecodedUs_;
      } else {
        if (!decodeFrameIntoIdx(nextIdx, &decUs)) {
          playbackOk_ = false;
          return;
        }
      }

      const size_t cropBytes = static_cast<size_t>(act.w) * act.h;
      uint32_t waitUs = display_.waitDone();
      if (!display_.isReady()) { displayFault(); return; }
      int64_t b0 = esp_timer_get_time();
      PetRender::blitCropPackedBE(frameIdxBuf_, petDmaBuf_, cropBytes, palBE_);
      uint32_t blitUs = static_cast<uint32_t>(esp_timer_get_time() - b0);

      uint32_t w2 = 0, subUs = 0;
      if (!display_.pushWindowAsync(act.x, kPetY + act.y, act.w, act.h,
                                    petDmaBuf_, cropBytes * sizeof(uint16_t), &w2, &subUs)) {
        displayFault();
        return;
      }

      displayedFrame_ = nextIdx;
      renderedFrames_++;
      preDecodedValid_ = false;

      // Exact drift-free frame scheduler (clamped if stalled >120ms).
      int64_t delayUs = static_cast<int64_t>(petFrames[act.firstFrame + displayedFrame_].delayMs) * 1000LL;
      nextFrameDueUs_ += delayUs;
      if (nowUs - nextFrameDueUs_ > 120000LL) nextFrameDueUs_ = nowUs + delayUs;

      recordFrameTimings(decUs, blitUs, waitUs + w2, subUs);

      // Immediately pre-decode frame N+1 while GDMA pushes frame N in background!
      if (displayedFrame_ + 1u < act.frameCount) {
        if (!decodeFrameIntoIdx(displayedFrame_ + 1u, &preDecodedUs_)) {
          playbackOk_ = false;
          return;
        }
        preDecodedValid_ = true;
        decodedFrameIdx_ = displayedFrame_ + 1u;
      }

      if ((displayedFrame_ & 7u) == 0u || displayedFrame_ + 1u == act.frameCount) {
        publishTelemetry();
      }
      return;
    }

    // End of action: guarantee elapsed >= target_ms (never 1 ms short of 10040 ms).
    uint32_t elapsedMs = static_cast<uint32_t>(millis() - cycleStartedAtMs_);
    if (elapsedMs < act.durationMs) {
      nextFrameDueUs_ = nowUs + static_cast<int64_t>(act.durationMs - elapsedMs) * 1000LL;
      return;
    }

    totalCycles_++;
    logf("[cycle] index=%u id=%s rendered=%u/%u elapsed=%lu target=%lu max_render=%lu errors=%lu",
         activeAction_, act.id, renderedFrames_, act.frameCount,
         static_cast<unsigned long>(elapsedMs), static_cast<unsigned long>(act.durationMs),
         static_cast<unsigned long>(maxRenderMs_), static_cast<unsigned long>(decodeErrors_));

    if (testPending_) {
      testPending_ = false;
      testMode_ = true;
      testIndex_ = 0;
      testedActions_ = 0;
      requestedAction_ = -1;
      logf("[test] begin actions=%u", PET_ACTION_COUNT);
      startAction(0u);
    } else if (testMode_) {
      testedActions_++;
      if (++testIndex_ < PET_ACTION_COUNT) {
        startAction(testIndex_);
      } else {
        testMode_ = false;
        logf("[test] complete actions=%u errors=%lu",
             testedActions_, static_cast<unsigned long>(decodeErrors_));
        fillBag(kActionLion);
        startAction(kActionLion);
      }
    } else if (requestedAction_ >= 0) {
      uint8_t next = static_cast<uint8_t>(requestedAction_);
      requestedAction_ = -1;
      startAction(next);
    } else {
      startAction(pickNext());
    }
  }

  void maybePushHud(uint32_t nowMs) {
    if (displayErrors_) return;
    const bool dirty = PetBus::consumeHudDirty();
    PetBus::BridgeHudStatus br{};
    PetBus::getBridgeStatus(&br);
    const bool isPrinting = br.printingBusy || br.state == PetBus::BridgeNetState::PRINTING;

    bool shouldDraw = !hudEverPushed_;
    if (dirty) {
      if (!isPrinting || static_cast<uint32_t>(nowMs - lastHudPushMs_) >= kHudPrintRefreshMs) {
        shouldDraw = true;
      } else {
        // Re-arm dirty flag until 100 ms rate-limit elapses.
        PetBus::markHudDirty();
      }
    } else if (isPrinting && static_cast<uint32_t>(nowMs - lastHudPushMs_) >= kHudPrintRefreshMs) {
      shouldDraw = true;
    }

    if (!shouldDraw) return;

    display_.waitDone();
    if (!display_.isReady()) { displayFault(); return; }
    PetHud::render(hudDmaBuf_, balance_, br, hudAnimPhase_);
    if (!display_.pushWindowAsync(0, 0, PetHud::kHudWidth, PetHud::kHudHeight,
                                  hudDmaBuf_, PetHud::kHudBytes)) {
      displayFault();
      return;
    }
    hudAnimPhase_++;
    lastHudPushMs_ = nowMs;
    hudEverPushed_ = true;
  }

  void pollButton(uint32_t nowMs) {
    bool raw = (gpio_get_level(static_cast<gpio_num_t>(kBootButtonPin)) != 0);
    if (raw != btnRaw_) {
      btnRaw_ = raw;
      btnChangedAtMs_ = nowMs;
    }
    if (raw == btnStable_ || static_cast<uint32_t>(nowMs - btnChangedAtMs_) < 25u) return;
    btnStable_ = raw;
    if (!raw) {
      btnPressedAtMs_ = nowMs;
    } else {
      if (testMode_ || testPending_) {
        logf("[test] cancelled by button");
        testMode_ = testPending_ = false;
      }
      uint8_t target = (static_cast<uint32_t>(nowMs - btnPressedAtMs_) >= 800u)
                           ? kActionLion
                           : kActionHappy;
      if (playbackOk_) {
        transitionActive_ = false;
        startAction(target);
      }
    }
  }

  void drainEvents() {
    PetBus::PetEvent ev{};
    while (PetBus::receiveEvent(&ev, 0)) {
      switch (ev.type) {
        case PetBus::PetEventType::BALANCE_UPDATED: {
          float nextBal = ev.u.balance;
          if (balance_ >= 0.0f && requestedAction_ < 0 && !testMode_ && !testPending_) {
            if (nextBal > balance_ + 0.01f) requestedAction_ = kActionHappy;
            else if (nextBal < balance_ - 0.01f) requestedAction_ = kActionAlert;
          }
          balance_ = nextBal;
          PetBus::markHudDirty();
          logf("[balance] updated");
          publishTelemetry();
          break;
        }
        case PetBus::PetEventType::PRINT_STARTED:
          PetBus::markHudDirty();
          break;
        case PetBus::PetEventType::PRINT_COMPLETED:
          PetBus::markHudDirty();
          if (playbackOk_ && !testMode_ && !testPending_) {
            transitionActive_ = false;
            startAction(kActionHappy);
          }
          break;
        case PetBus::PetEventType::PRINT_ERROR:
          PetBus::markHudDirty();
          if (playbackOk_ && !testMode_ && !testPending_) {
            transitionActive_ = false;
            startAction(kActionAlert);
          }
          break;
        case PetBus::PetEventType::ACTION_REQUEST:
          if (ev.actionIndex < PET_ACTION_COUNT) {
            testMode_ = testPending_ = false;
            if (ev.immediate && playbackOk_) {
              transitionActive_ = false;
              startAction(ev.actionIndex);
            } else {
              requestedAction_ = ev.actionIndex;
              logf("[queued] %s after current action", petActions[ev.actionIndex].id);
            }
          }
          break;
        case PetBus::PetEventType::TEST_START:
          testPending_ = true;
          logf("[test] queued after current action");
          break;
        case PetBus::PetEventType::TEST_CANCEL:
          testMode_ = testPending_ = false;
          requestedAction_ = -1;
          logf("[test] cancelled");
          break;
        default:
          break;
      }
    }
  }

  void publishTelemetry() {
    PetBus::PetTelemetry t{};
    const PetAction& act = petActions[activeAction_];
    t.activeAction = activeAction_;
    snprintf(t.actionId, sizeof(t.actionId), "%s", act.id);
    snprintf(t.actionName, sizeof(t.actionName), "%s", act.name);
    t.currentFrame = displayedFrame_;
    t.totalFrames = act.frameCount;
    t.renderedFrames = renderedFrames_;
    t.maxRenderMs = maxRenderMs_;
    t.lastRenderUs = lastRenderUs_;
    t.lastDecodeUs = lastDecodeUs_;
    t.lastBlitUs = lastBlitUs_;
    t.lastDmaSubmitUs = lastDmaSubUs_;
    t.lastDmaWaitUs = lastDmaWaitUs_;
    t.maxTransitionStepUs = maxTransitionStepUs_;
    t.lastTransitionMs = lastTransitionMs_;
    t.decodeErrors = decodeErrors_;
    t.displayErrors = displayErrors_;
    t.displayFault = display_.fault();
    t.dmaWindows = display_.completedWindows();
    t.dmaSplits = display_.completedSplits();
    t.hudUpdates = hudAnimPhase_;
    t.totalCycles = totalCycles_;
    t.balance = balance_;
    t.balanceReady = (balance_ >= 0.0f);
    t.balanceEnabled = balanceEnabled_;
    t.playbackOk = playbackOk_;
    t.mmapActive = mmapActive_;
    t.psramActive = psramActive_;
    t.transitionActive = transitionActive_;
    t.testMode = testMode_;
    t.freeInternalHeap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    t.minFreeInternalHeap = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    t.freePsram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    PetBus::publishPetTelemetry(t);
  }

  void runLoop() {
    if (playbackOk_) startAction(kActionLion);
    maybePushHud(millis());

    while (true) {
      uint32_t nowMs = millis();
      pollButton(nowMs);
      drainEvents();
      maybePushHud(nowMs);

      int64_t nowUs = esp_timer_get_time();
      if (playbackOk_) {
        if (transitionActive_) {
          stepTransition(nowUs);
        } else {
          stepAnimation(nowUs);
        }
      }

      // Compute exact sleep until next frame/transition deadline (capped at 10ms for responsive UI/BTN).
      int64_t wakeUs = 10000LL;
      if (playbackOk_) {
        int64_t curUs = esp_timer_get_time();
        int64_t targetUs = transitionActive_
                               ? (transitionStartedAtUs_ +
                                  static_cast<int64_t>(transitionStep_) * PetRender::kTransitionStepUs)
                               : nextFrameDueUs_;
        int64_t remUs = targetUs - curUs;
        if (remUs <= 500LL) wakeUs = 0LL;
        else if (remUs < wakeUs) wakeUs = remUs;
      }

      uint32_t sleepTicks = static_cast<uint32_t>(wakeUs / 1000LL);
      if (sleepTicks > 0u) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(sleepTicks));
      } else {
        taskYIELD();
      }
    }
  }
};
