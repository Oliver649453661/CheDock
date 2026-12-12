#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <USB.h>
#include <USBCDC.h>
#include <atomic>
#include <esp_heap_caps.h>
#include "esp32-hal-tinyusb.h"
#include "tusb.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "lwip/tcp.h"
#include "lwip/tcpip.h"
#include "lwip/ip4_addr.h"
#include "lwip/pbuf.h"
#include "../core/event_bus.h"
#include "bridge_spool.h"
#include "bridge_relay.h"
#include "ncm_device_win11.h"

namespace PrintBridge {

constexpr const char* kFirmwareVersion = "1.0.1";
constexpr const char* kPrinterHost = "NPIA9DF0F";
constexpr uint16_t kPrinterPort = 9100;
constexpr uint16_t kIppPort = 631;
constexpr uint16_t kStatusHttpPort = 80;
constexpr uint32_t kWifiSettleMs = 600;
constexpr uint32_t kPrinterWriteTimeoutMs = 120000;  // Tolerate cold laser fuser / paper-out up to 2 min.
constexpr uint32_t kPjlLingerMs = 1200;
constexpr uint32_t kSmallQueryMaxBytes = 4096;
constexpr uint32_t kHealthProbeIntervalMs = 60000;

// Isolated /24 subnet unlikely to collide with campus (10.x), lab TP-LINK (192.168.x), or Tailscale (100.x).
constexpr uint8_t kUsbIp[4] = {172, 31, 247, 1};
constexpr uint8_t kUsbMask[4] = {255, 255, 255, 0};

struct Snapshot {
  bool usbUp;
  bool wifiReady;
  int8_t wifiRssi;
  char wifiSsid[36];
  IPAddress wifiIp;
  IPAddress wifiGw;
  IPAddress wifiMask;
  bool printerFound;
  bool printerOnline;
  bool printingNow;
  bool drainingNow;
  bool rawConnected;
  bool ippActive;
  uint8_t progressPct;
  IPAddress printerIp;
  uint16_t printerPort;
  char printerMethod[24];
  char lastError[32];
  uint32_t jobsCount;
  uint32_t jobErrors;
  uint64_t totalTxBytes;
  uint64_t totalRxBytes;
  uint32_t lastJobMs;
  uint32_t lastJobBytes;
  uint32_t lastIngestKbps;
  uint32_t spoolCap;
  uint32_t spoolUsed;
  uint32_t spoolPeak;
  uint8_t spoolQueuedJobs;
  uint16_t rxKbps;
  uint16_t txKbps;
  uint32_t ncmRxPkts;
  uint32_t ncmRxDrops;
  uint32_t ncmTxPkts;
  uint32_t ncmTxDrops;
  uint32_t ncmRxPauses;
  uint32_t freeHeapInternal;
  uint32_t freePsram;
  uint8_t resetReason;
  ncm_diag_t ncmDiag;
};

namespace detail {

// All atomics, spinlocks, and control state live strictly in internal DRAM.
inline portMUX_TYPE gStatsMux = portMUX_INITIALIZER_UNLOCKED;

inline USBCDC* gUsbCdc = nullptr;
inline esp_netif_ip_info_t gNcmIpInfo{};

// Bridge control task & discovery / override flags.
inline TaskHandle_t gCtrlTask = nullptr;
inline std::atomic<bool> gRescanRequested{false};
inline std::atomic<bool> gManualOverride{false};
inline std::atomic<bool> gManualPersist{false};
inline std::atomic<bool> gNvsDirty{false};
inline std::atomic<bool> gUsbReconnectRequested{false};
inline std::atomic<bool> gUsbCycling{false};
inline std::atomic<uint32_t> gUsbRecoveries{0};
inline std::atomic<uint32_t> gUsbManualReconnects{0};
inline std::atomic<uint32_t> gTxTimeouts{0};
inline std::atomic<uint8_t> gPendingRebootMode{0};  // 0=none, 1=normal, 2=bootloader

// Protected by gStatsMux.
inline bool gWifiReady = false;
inline int8_t gWifiRssi = 0;
inline char gWifiSsid[36] = "";
inline IPAddress gWifiIp(0, 0, 0, 0);
inline IPAddress gWifiGw(0, 0, 0, 0);
inline IPAddress gWifiMask(0, 0, 0, 0);
inline bool gPrinterFound = false;
inline bool gPrinterOnline = false;
inline bool gPrintingNow = false;
inline bool gDrainingNow = false;
inline bool gRawConnected = false;
inline bool gIppActive = false;
inline uint8_t gProgressPct = 255;
inline IPAddress gPrinterIp(0, 0, 0, 0);
inline uint16_t gPrinterPort = kPrinterPort;
inline char gPrinterMethod[24] = "none";
inline char gLastError[32] = "";
inline char gPendingNvsSsid[36] = "";
inline IPAddress gPendingNvsIp(0, 0, 0, 0);
inline uint32_t gJobsCount = 0;
inline uint32_t gJobErrors = 0;
inline uint64_t gTotalTxBytes = 0;
inline uint64_t gTotalRxBytes = 0;
inline uint32_t gLastJobMs = 0;
inline uint32_t gLastJobBytes = 0;
inline uint32_t gLastIngestKbps = 0;
inline uint32_t gNcmRxPkts = 0;
inline uint32_t gNcmRxDrops = 0;
inline uint32_t gNcmTxPkts = 0;
inline uint32_t gNcmTxDrops = 0;
inline uint16_t gRxKbps = 0;
inline uint16_t gTxKbps = 0;
inline uint32_t gSpoolCapSnapshot = 0;
inline uint32_t gSpoolUsedSnapshot = 0;
inline uint32_t gSpoolPeakSnapshot = 0;
inline uint8_t gSpoolJobsSnapshot = 0;
inline uint32_t gJobIdCounter = 0;
inline uint32_t gLastActivityMs = 0;

// Throughput rolling window accumulators (atomic, sampled by ctrl task at 5 Hz).
inline std::atomic<uint32_t> gWindowRxBytes{0};
inline std::atomic<uint32_t> gWindowTxBytes{0};

// =========================================================================
// Single-owner lwIP tiT state (ONLY accessed inside lwIP tcpip thread!)
// =========================================================================
inline PrintSpooler gSpooler{};
inline struct tcp_pcb* gListen9100 = nullptr;
inline struct tcp_pcb* gListen631 = nullptr;
inline struct tcp_pcb* gPcPcb = nullptr;
inline struct tcp_pcb* gPrnPcb = nullptr;

inline bool gPcWriteClosed = false;
inline uint32_t gPcWithheldRecv = 0;
inline uint32_t gPcHalfCloseMs = 0;
inline uint32_t gPcLastRxMs = 0;
inline PrintSpooler::JobEntry* gPcJob = nullptr;
inline TcpRelay gPjlReply{};

inline bool gPrnConnecting = false;
inline bool gPrnConnected = false;
inline bool gPrnHalfClosed = false;
inline bool gPrnRemoteClosed = false;
inline uint32_t gPrnUnackedBytes = 0;
inline uint32_t gPrnConnectStartMs = 0;
inline uint32_t gPrnLastActivityMs = 0;
inline uint32_t gPrnFinAtMs = 0;
inline uint8_t gPrnRetries = 0;
inline uint32_t gPrnRetryAfterMs = 0;

// Optional lightweight IPP (TCP:631) transparent proxy state (single session, tiT-only).
inline struct tcp_pcb* gIppPcPcb = nullptr;
inline struct tcp_pcb* gIppPrnPcb = nullptr;
inline bool gIppPrnConnected = false;
inline TcpRelay gIppRequest{}, gIppReply{};
inline bool gIppPcFin = false;
inline bool gIppFinSent = false;
inline bool gIppPrnFin = false;
inline uint32_t gIppActivityMs = 0;

inline bool isUsbSubnetIp(const IPAddress& ip) {
  return ip[0] == kUsbIp[0] && ip[1] == kUsbIp[1] && ip[2] == kUsbIp[2];
}

inline void notifyCtrlTask() {
  if (gCtrlTask) xTaskNotifyGive(gCtrlTask);
}

inline void setLastError(const char* err) {
  portENTER_CRITICAL(&gStatsMux);
  snprintf(gLastError, sizeof(gLastError), "%s", err ? err : "");
  portEXIT_CRITICAL(&gStatsMux);
}

inline void setPrinterState(bool found, bool online, const IPAddress& ip, uint16_t port, const char* method) {
  portENTER_CRITICAL(&gStatsMux);
  gPrinterFound = found;
  gPrinterOnline = online;
  gPrinterIp = ip;
  gPrinterPort = port ? port : kPrinterPort;
  snprintf(gPrinterMethod, sizeof(gPrinterMethod), "%s", method ? method : "none");
  portEXIT_CRITICAL(&gStatsMux);
}

inline void syncSpoolStatsInTcpip() {
  bool pcOpen = (gPcPcb != nullptr);
  bool hasJob = gSpooler.hasActiveJob();
  bool ipp = gIppPcPcb || gIppPrnPcb;
  bool printing = ipp || hasJob || gPrnPcb;
  bool draining = hasJob && !gSpooler.ingestJob();
  const auto* front = gSpooler.frontJob();
  uint8_t pct = 255;
  if (front && front->sealed && front->bytesRx) {
    uint32_t acked = front->bytesTx - gPrnUnackedBytes;
    pct = static_cast<uint8_t>((static_cast<uint64_t>(acked) * 100u) / front->bytesRx);
  }
  uint32_t cap = gSpooler.capacity();
  uint32_t used = gSpooler.used();
  uint32_t peak = gSpooler.peakUsed();
  uint8_t jobs = gSpooler.jobCount();
  uint32_t now = millis();

  portENTER_CRITICAL(&gStatsMux);
  gPrintingNow = printing;
  gDrainingNow = draining;
  gRawConnected = pcOpen;
  gIppActive = ipp;
  gProgressPct = pct;
  gSpoolCapSnapshot = cap;
  gSpoolUsedSnapshot = used;
  gSpoolPeakSnapshot = peak;
  gSpoolJobsSnapshot = jobs;
  if (printing) gLastActivityMs = now;
  portEXIT_CRITICAL(&gStatsMux);
  PetBus::setBridgeBusy(printing, now);
}

// Returns true iff tcp_abort() was invoked on the PCB that was in *slot.
inline bool closePcbClean(struct tcp_pcb** slot, bool abortIt) {
  struct tcp_pcb* pcb = *slot;
  if (!pcb) return false;
  *slot = nullptr;
  tcp_arg(pcb, nullptr);
  tcp_recv(pcb, nullptr);
  tcp_sent(pcb, nullptr);
  tcp_err(pcb, nullptr);
  tcp_poll(pcb, nullptr, 0);
  if (abortIt) {
    tcp_abort(pcb);
    return true;
  }
  if (tcp_close(pcb) != ERR_OK) {
    tcp_abort(pcb);
    return true;
  }
  return false;
}

}  // namespace detail
}  // namespace PrintBridge
