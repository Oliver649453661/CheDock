// Shared thread-safe Pet <-> Print Bridge IPC contract (v9.0).
// All atomics, spinlocks, and queue storage live strictly in internal DRAM.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/portmacro.h>

namespace PetBus {

constexpr uint8_t kEventQueueDepth = 12;

enum class BridgeNetState : uint8_t {
  OFFLINE = 0,
  WIFI_CONNECTING,
  WIFI_READY,
  BRIDGE_READY,
  PRINTING,
  PRINTER_ERROR
};

struct BridgeHudStatus {
  BridgeNetState state = BridgeNetState::OFFLINE;
  bool usbNcmUp = false;
  bool wifiUp = false;
  bool printerOnline = false;
  bool printingBusy = false;  // True while ingesting OR draining PSRAM spooler
  uint8_t spoolPct = 0;       // 0..100 PSRAM spool occupancy
  uint8_t progressPct = 255;  // 0..100 or 255 = indeterminate streaming
  uint16_t rateKBps = 0;      // Current transfer speed KB/s
  uint32_t jobBytesDone = 0;
  uint32_t spoolUsedBytes = 0;
  uint32_t spoolCapBytes = 0;
  uint32_t jobsCompleted = 0;
  uint32_t lastActivityMs = 0;
  int8_t wifiRssi = 0;
  char shortLabel[16] = "INIT";
};

enum class PetEventType : uint8_t {
  NONE = 0,
  BALANCE_UPDATED,
  PRINT_STARTED,
  PRINT_COMPLETED,
  PRINT_ERROR,
  ACTION_REQUEST,
  TEST_START,
  TEST_CANCEL,
  FORCE_BALANCE_POLL
};

struct PetEvent {
  PetEventType type = PetEventType::NONE;
  uint8_t actionIndex = 0;
  bool immediate = false;
  uint8_t reserved = 0;
  union {
    float balance;
    uint32_t jobId;
    int32_t errCode;
  } u{0.0f};
  uint32_t aux = 0;
};

struct PetTelemetry {
  uint8_t activeAction = 0;
  char actionId[20] = "lion";
  char actionName[40] = "";
  uint16_t currentFrame = 0;
  uint16_t totalFrames = 0;
  uint32_t renderedFrames = 0;
  uint32_t maxRenderMs = 0;
  uint32_t lastRenderUs = 0;
  uint32_t lastDecodeUs = 0;
  uint32_t lastBlitUs = 0;
  uint32_t lastDmaSubmitUs = 0;
  uint32_t lastDmaWaitUs = 0;
  uint32_t maxTransitionStepUs = 0;
  uint32_t lastTransitionMs = 0;
  uint32_t decodeErrors = 0;
  uint32_t displayErrors = 0;
  uint32_t displayFault = 0;
  uint32_t dmaWindows = 0;
  uint32_t dmaSplits = 0;
  uint32_t hudUpdates = 0;
  uint32_t totalCycles = 0;
  float balance = -1.0f;
  bool balanceReady = false;
  bool balanceEnabled = false;
  bool playbackOk = false;
  bool mmapActive = false;
  bool psramActive = false;
  bool transitionActive = false;
  bool testMode = false;
  uint32_t freeInternalHeap = 0;
  uint32_t minFreeInternalHeap = 0;
  uint32_t freePsram = 0;
};

namespace detail {
inline portMUX_TYPE gBridgeMux = portMUX_INITIALIZER_UNLOCKED;
inline portMUX_TYPE gPetMux = portMUX_INITIALIZER_UNLOCKED;
inline BridgeHudStatus gBridgeStatus{};
inline PetTelemetry gPetTelemetry{};
inline QueueHandle_t gEventQueue = nullptr;
inline StaticQueue_t gEventQueueStruct{};
inline uint8_t gEventQueueStorage[kEventQueueDepth * sizeof(PetEvent)]{};
inline std::atomic<bool> gHudDirty{true};
inline std::atomic<bool> gBridgeBusy{false};
inline std::atomic<uint32_t> gBridgeLastBusyMs{0};
inline std::atomic<TaskHandle_t> gBalanceTask{nullptr};
inline std::atomic<TaskHandle_t> gPetTask{nullptr};
}  // namespace detail

inline bool init() {
  if (!detail::gEventQueue) {
    detail::gEventQueue = xQueueCreateStatic(
        kEventQueueDepth, sizeof(PetEvent), detail::gEventQueueStorage, &detail::gEventQueueStruct);
  }
  return detail::gEventQueue != nullptr;
}

inline void registerPetTask(TaskHandle_t handle) {
  detail::gPetTask.store(handle, std::memory_order_release);
}

inline void registerBalanceTask(TaskHandle_t handle) {
  detail::gBalanceTask.store(handle, std::memory_order_release);
}

inline void notifyBalancePoll() {
  TaskHandle_t h = detail::gBalanceTask.load(std::memory_order_acquire);
  if (h) xTaskNotifyGive(h);
}

inline bool postEvent(const PetEvent& ev) {
  if (!detail::gEventQueue) init();
  if (!detail::gEventQueue) return false;
  if (ev.type == PetEventType::FORCE_BALANCE_POLL) {
    notifyBalancePoll();
    return true;
  }
  bool ok = (xQueueSend(detail::gEventQueue, &ev, 0) == pdTRUE);
  if (ok) {
    TaskHandle_t pt = detail::gPetTask.load(std::memory_order_acquire);
    if (pt) xTaskNotifyGive(pt);
  }
  return ok;
}

inline bool postAction(uint8_t index, bool immediate = false) {
  PetEvent ev{};
  ev.type = PetEventType::ACTION_REQUEST;
  ev.actionIndex = index;
  ev.immediate = immediate;
  return postEvent(ev);
}

inline bool postPrintStarted(uint32_t jobId) {
  PetEvent ev{};
  ev.type = PetEventType::PRINT_STARTED;
  ev.u.jobId = jobId;
  return postEvent(ev);
}

inline bool postPrintCompleted(uint32_t jobId, uint32_t bytes) {
  PetEvent ev{};
  ev.type = PetEventType::PRINT_COMPLETED;
  ev.u.jobId = jobId;
  ev.aux = bytes;
  return postEvent(ev);
}

inline bool postPrintError(int32_t errCode) {
  PetEvent ev{};
  ev.type = PetEventType::PRINT_ERROR;
  ev.u.errCode = errCode;
  return postEvent(ev);
}

inline bool postBalance(float val) {
  PetEvent ev{};
  ev.type = PetEventType::BALANCE_UPDATED;
  ev.u.balance = val;
  return postEvent(ev);
}

inline bool postTestStart() {
  PetEvent ev{};
  ev.type = PetEventType::TEST_START;
  return postEvent(ev);
}

inline bool postTestCancel() {
  PetEvent ev{};
  ev.type = PetEventType::TEST_CANCEL;
  return postEvent(ev);
}

inline bool postForceBalancePoll() {
  PetEvent ev{};
  ev.type = PetEventType::FORCE_BALANCE_POLL;
  return postEvent(ev);
}

inline bool receiveEvent(PetEvent* out, TickType_t waitTicks = 0) {
  if (!detail::gEventQueue || !out) return false;
  return xQueueReceive(detail::gEventQueue, out, waitTicks) == pdTRUE;
}

// Called by the TCP/IP thread, independently of the slower 5 Hz HUD samples.
inline void setBridgeBusy(bool busy, uint32_t nowMs) {
  if (busy || detail::gBridgeBusy.load(std::memory_order_relaxed)) {
    detail::gBridgeLastBusyMs.store(nowMs, std::memory_order_release);
  }
  detail::gBridgeBusy.store(busy, std::memory_order_release);
}

inline uint8_t wifiBars(bool up, int8_t rssi) {
  if (!up) return 0;
  return rssi >= -62 ? 3 : (rssi >= -76 ? 2 : 1);
}

inline void updateBridgeStatus(const BridgeHudStatus& st) {
  portENTER_CRITICAL(&detail::gBridgeMux);
  const BridgeHudStatus& old = detail::gBridgeStatus;
  bool changed = st.printingBusy || old.state != st.state || old.wifiUp != st.wifiUp ||
                 old.usbNcmUp != st.usbNcmUp || old.printerOnline != st.printerOnline ||
                 wifiBars(old.wifiUp, old.wifiRssi) != wifiBars(st.wifiUp, st.wifiRssi) ||
                 old.jobsCompleted != st.jobsCompleted;
  detail::gBridgeStatus = st;
  detail::gBridgeStatus.shortLabel[sizeof(detail::gBridgeStatus.shortLabel) - 1] = '\0';
  portEXIT_CRITICAL(&detail::gBridgeMux);

  if (changed) detail::gHudDirty.store(true, std::memory_order_release);
}

inline void getBridgeStatus(BridgeHudStatus* out) {
  if (!out) return;
  portENTER_CRITICAL(&detail::gBridgeMux);
  *out = detail::gBridgeStatus;
  portEXIT_CRITICAL(&detail::gBridgeMux);
}

inline void markHudDirty() {
  detail::gHudDirty.store(true, std::memory_order_release);
}

inline bool consumeHudDirty() {
  return detail::gHudDirty.exchange(false, std::memory_order_acq_rel);
}

inline bool isBridgePrintingBusy(uint32_t nowMs, uint32_t postPrintGuardMs = 3000) {
  if (detail::gBridgeBusy.load(std::memory_order_acquire)) return true;
  uint32_t last = detail::gBridgeLastBusyMs.load(std::memory_order_acquire);
  if (last == 0) return false;
  return static_cast<uint32_t>(nowMs - last) < postPrintGuardMs;
}

inline void publishPetTelemetry(const PetTelemetry& t) {
  portENTER_CRITICAL(&detail::gPetMux);
  detail::gPetTelemetry = t;
  detail::gPetTelemetry.actionId[sizeof(detail::gPetTelemetry.actionId) - 1] = '\0';
  detail::gPetTelemetry.actionName[sizeof(detail::gPetTelemetry.actionName) - 1] = '\0';
  portEXIT_CRITICAL(&detail::gPetMux);
}

inline void getPetTelemetry(PetTelemetry* out) {
  if (!out) return;
  portENTER_CRITICAL(&detail::gPetMux);
  *out = detail::gPetTelemetry;
  portEXIT_CRITICAL(&detail::gPetMux);
}

}  // namespace PetBus
