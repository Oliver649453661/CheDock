#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <USB.h>
#include <USBCDC.h>
#include <atomic>
#include <esp_heap_caps.h>
#include "esp32-hal-tinyusb.h"
#include "tusb.h"
#include "class/net/net_device.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "dhcpserver/dhcpserver.h"
#include "lwip/tcp.h"
#include "lwip/tcpip.h"
#include "lwip/ip4_addr.h"
#include "lwip/pbuf.h"
#include "../core/event_bus.h"
#include "bridge_spool.h"
#include "bridge_relay.h"

// Device-side MAC for TinyUSB NCM & esp_netif; host-side MAC flips LSB so they never collide.
extern "C" {
typedef struct {
  uint32_t set_itf;
  uint32_t ctrl_reqs;
  uint32_t out_cb;
  uint32_t out_ok;
  uint32_t out_fail;
  uint32_t in_cb;
  uint32_t in_tx;
  uint32_t in_fail;
  uint32_t max_in_sz;
  uint16_t tx_last_len;
  int8_t tx_inf;
  int8_t tx_q;
  uint8_t tx_s0;
  uint8_t tx_s1;
  uint8_t tx_kick;
  uint8_t ep_in_busy;
  uint8_t data_active;
  uint8_t rx_armed;
} ncm_diag_t;
uint8_t tud_network_mac_address[6] = {0x02, 0x54, 0x50, 0x10, 0x20, 0x00};
bool ncm_link_active(void);
void ncm_request_rx_resume(void);
uint32_t ncm_get_rx_pause_count(void);
void ncm_get_diag(ncm_diag_t* out);
bool ncm_try_xmit(void* ref, uint16_t arg);
}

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
constexpr uint8_t kRxSlabCount = 24;                 // 24 x 1536B = 36 KB PSRAM (< TCPIP_MBOX_SIZE=32, saves 18.4 KB internal SRAM).
constexpr uint8_t kRxSlabFallbackCount = 8;
constexpr uint16_t kRxSlabStride = 1536;             // >= CFG_TUD_NET_MTU (1514), 32B aligned.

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
inline portMUX_TYPE gRxSlabMux = portMUX_INITIALIZER_UNLOCKED;

inline USBCDC* gUsbCdc = nullptr;
inline char gHostMacHex[13] = "025450102001";
inline esp_netif_t* gNcmNetif = nullptr;
inline esp_netif_ip_info_t gNcmIpInfo{};
inline esp_netif_driver_base_t gNcmDriverBase{};

inline StaticSemaphore_t gTxMutexBuf{};
inline SemaphoreHandle_t gNcmTxMutex = nullptr;
inline StaticSemaphore_t gTxSpaceSemBuf{};
inline SemaphoreHandle_t gNcmTxSpaceSem = nullptr;

// Zero-malloc PSRAM RX Ethernet slab pool (12-slot SRAM fallback).
inline uint8_t* gRxSlabMem = nullptr;
inline uint8_t gRxSlabActiveCount = 0;
inline uint8_t gRxSlabFreeStack[kRxSlabCount]{};
inline uint8_t gRxSlabFreeTop = 0;
inline bool gRxWantResume = false;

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

// Zero-malloc PSRAM RX Ethernet slab pool (8-slot internal DRAM fallback if PSRAM absent).
// Safe in PSRAM: only CPU memcpy/lwIP tiT reads these slabs (USB DWC2 & Wi-Fi DMA never touch them).
inline bool initRxSlabPool() {
  if (gRxSlabMem) return true;
  gRxSlabMem = static_cast<uint8_t*>(
      heap_caps_malloc(static_cast<size_t>(kRxSlabCount) * kRxSlabStride, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (gRxSlabMem) {
    gRxSlabActiveCount = kRxSlabCount;
  } else {
    gRxSlabMem = static_cast<uint8_t*>(
        heap_caps_malloc(static_cast<size_t>(kRxSlabFallbackCount) * kRxSlabStride, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!gRxSlabMem) return false;
    gRxSlabActiveCount = kRxSlabFallbackCount;
  }
  portENTER_CRITICAL(&gRxSlabMux);
  gRxSlabFreeTop = gRxSlabActiveCount;
  for (uint8_t i = 0; i < gRxSlabActiveCount; i++) {
    gRxSlabFreeStack[i] = i;
  }
  gRxWantResume = false;
  portEXIT_CRITICAL(&gRxSlabMux);
  return true;
}

inline uint8_t* allocRxSlab() {
  if (!gRxSlabMem) return nullptr;
  uint8_t* ptr = nullptr;
  portENTER_CRITICAL(&gRxSlabMux);
  if (gRxSlabFreeTop > 0) {
    uint8_t idx = gRxSlabFreeStack[--gRxSlabFreeTop];
    ptr = gRxSlabMem + static_cast<size_t>(idx) * kRxSlabStride;
  } else {
    gRxWantResume = true;
  }
  portEXIT_CRITICAL(&gRxSlabMux);
  return ptr;
}

inline void freeRxSlab(void* buffer) {
  if (!buffer || !gRxSlabMem) return;
  const uintptr_t base = reinterpret_cast<uintptr_t>(gRxSlabMem);
  const uintptr_t addr = reinterpret_cast<uintptr_t>(buffer);
  if (addr < base) return;
  const size_t idx = (addr - base) / kRxSlabStride;
  if (idx >= gRxSlabActiveCount) return;

  bool needWake = false;
  portENTER_CRITICAL(&gRxSlabMux);
  if (gRxSlabFreeTop < gRxSlabActiveCount) {
    gRxSlabFreeStack[gRxSlabFreeTop++] = static_cast<uint8_t>(idx);
  }
  if (gRxWantResume && gRxSlabFreeTop > 0) {
    gRxWantResume = false;
    needWake = true;
  }
  portEXIT_CRITICAL(&gRxSlabMux);

  if (needWake) {
    ncm_request_rx_resume();
  }
}

// =========================================================================
// USB-NCM esp_netif glue (event-driven TX, zero vTaskDelay polling)
// =========================================================================
inline esp_err_t ncmTransmit(void* /*h*/, void* buffer, size_t len) {
  if (gUsbCycling.load() || !tud_ready() || !ncm_link_active() || len == 0 || len > CFG_TUD_NET_MTU || !gNcmTxMutex) {
    portENTER_CRITICAL(&gStatsMux);
    gNcmTxDrops++;
    portEXIT_CRITICAL(&gStatsMux);
    return ESP_FAIL;
  }
  if (xSemaphoreTake(gNcmTxMutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    portENTER_CRITICAL(&gStatsMux);
    gNcmTxDrops++;
    portEXIT_CRITICAL(&gStatsMux);
    return ESP_FAIL;
  }
  bool ok = false;
  uint32_t deadline = millis() + 120u;
  for (;;) {
    if (gUsbCycling.load() || !tud_ready() || !ncm_link_active()) break;
    if (ncm_try_xmit(buffer, static_cast<uint16_t>(len))) {
      portENTER_CRITICAL(&gStatsMux);
      gNcmTxPkts++;
      portEXIT_CRITICAL(&gStatsMux);
      ok = true;
      break;
    }
    int32_t rem = static_cast<int32_t>(deadline - millis());
    if (rem <= 0) {
      gTxTimeouts.fetch_add(1u, std::memory_order_relaxed);
      break;
    }
    xSemaphoreTake(gNcmTxSpaceSem, pdMS_TO_TICKS(rem > 25 ? 25 : rem));
  }
  xSemaphoreGive(gNcmTxMutex);
  if (!ok) {
    portENTER_CRITICAL(&gStatsMux);
    gNcmTxDrops++;
    portEXIT_CRITICAL(&gStatsMux);
    return ESP_FAIL;
  }
  return ESP_OK;
}

inline esp_err_t ncmTransmitWrap(void* h, void* buffer, size_t len, void* /*netstack_buf*/) {
  return ncmTransmit(h, buffer, len);
}

inline void ncmFreeRx(void* /*h*/, void* buffer) {
  freeRxSlab(buffer);
}

inline esp_err_t ncmPostAttach(esp_netif_t* netif, esp_netif_iodriver_handle h) {
  esp_netif_driver_ifconfig_t driverCfg{};
  driverCfg.handle = h;
  driverCfg.transmit = ncmTransmit;
  driverCfg.transmit_wrap = ncmTransmitWrap;
  driverCfg.driver_free_rx_buffer = ncmFreeRx;
  return esp_netif_set_driver_config(netif, &driverCfg);
}

inline uint16_t loadNcmDescriptor(uint8_t* dst, uint8_t* itf) {
  uint8_t epNotif = tinyusb_get_free_in_endpoint();
  uint8_t epData = tinyusb_get_free_duplex_endpoint();
  if (epNotif == 0 || epData == 0) return 0;

  uint8_t strDesc = tinyusb_add_string_descriptor("ESP32 Print Bridge NCM");
  uint8_t strMac = tinyusb_add_string_descriptor(gHostMacHex);
  // Keep epNotif at 64B: ESP32-S3 dcd_dwc2.c sizes DIEPTXF[epnum-1] by epnum while assigning
  // DIEPCTL.TXFNUM sequentially, so Bulk IN 0x81 uses DIEPTXF[2] (sized by epNotif 0x83, 194/256 words).
  uint8_t descriptor[TUD_CDC_NCM_DESC_LEN] = {
      TUD_CDC_NCM_DESCRIPTOR(*itf, strDesc, strMac,
                             static_cast<uint8_t>(0x80 | epNotif), 64,
                             epData, static_cast<uint8_t>(0x80 | epData), 64,
                             CFG_TUD_NET_MTU)};
  *itf += 2;
  memcpy(dst, descriptor, TUD_CDC_NCM_DESC_LEN);
  return TUD_CDC_NCM_DESC_LEN;
}

inline bool initNcmNetif() {
  if (gNcmNetif) return true;
  if (!gNcmTxMutex) gNcmTxMutex = xSemaphoreCreateMutexStatic(&gTxMutexBuf);
  if (!gNcmTxSpaceSem) gNcmTxSpaceSem = xSemaphoreCreateBinaryStatic(&gTxSpaceSemBuf);
  if (!gNcmTxMutex || !gNcmTxSpaceSem) return false;
  if (!initRxSlabPool()) return false;

  IP4_ADDR(&gNcmIpInfo.ip, kUsbIp[0], kUsbIp[1], kUsbIp[2], kUsbIp[3]);
  IP4_ADDR(&gNcmIpInfo.netmask, kUsbMask[0], kUsbMask[1], kUsbMask[2], kUsbMask[3]);
  IP4_ADDR(&gNcmIpInfo.gw, 0, 0, 0, 0);

  esp_netif_inherent_config_t baseCfg = ESP_NETIF_INHERENT_DEFAULT_WIFI_AP();
  baseCfg.flags = static_cast<esp_netif_flags_t>(ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP);
  memcpy(baseCfg.mac, tud_network_mac_address, 6);
  baseCfg.ip_info = &gNcmIpInfo;
  baseCfg.get_ip_event = 0;
  baseCfg.lost_ip_event = 0;
  baseCfg.if_key = "USB_NCM";
  baseCfg.if_desc = "usb_ncm";
  baseCfg.route_prio = 5;  // Lower than Wi-Fi STA (100) so ESP32 default route stays on Wi-Fi.

  esp_netif_config_t cfg{};
  cfg.base = &baseCfg;
  cfg.driver = nullptr;
  cfg.stack = ESP_NETIF_NETSTACK_DEFAULT_WIFI_AP;

  gNcmNetif = esp_netif_new(&cfg);
  if (!gNcmNetif) return false;

  gNcmDriverBase.post_attach = ncmPostAttach;
  gNcmDriverBase.netif = gNcmNetif;
  if (esp_netif_attach(gNcmNetif, &gNcmDriverBase) != ESP_OK) return false;
  esp_netif_set_mac(gNcmNetif, tud_network_mac_address);
  esp_netif_action_start(gNcmNetif, nullptr, 0, nullptr);

  esp_netif_dhcps_stop(gNcmNetif);
  esp_netif_set_ip_info(gNcmNetif, &gNcmIpInfo);

  dhcps_lease_t lease{};
  lease.enable = true;
  IP4_ADDR(&lease.start_ip, kUsbIp[0], kUsbIp[1], kUsbIp[2], 2);
  IP4_ADDR(&lease.end_ip, kUsbIp[0], kUsbIp[1], kUsbIp[2], 10);
  esp_netif_dhcps_option(gNcmNetif, ESP_NETIF_OP_SET, ESP_NETIF_REQUESTED_IP_ADDRESS, &lease, sizeof(lease));

  // Suppress router & DNS options so Windows campus Wi-Fi / FlClash / Tailscale routing stays untouched.
  dhcps_offer_t optZero = 0;
  esp_netif_dhcps_option(gNcmNetif, ESP_NETIF_OP_SET, ESP_NETIF_ROUTER_SOLICITATION_ADDRESS, &optZero, sizeof(optZero));
  esp_netif_dhcps_option(gNcmNetif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &optZero, sizeof(optZero));

  esp_netif_dhcps_start(gNcmNetif);
  esp_netif_action_connected(gNcmNetif, nullptr, 0, nullptr);
  return true;
}

// =========================================================================
// Raw lwIP TCP:9100 Spooling Engine (runs 100% inside Core 0 tiT!)
// =========================================================================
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

inline void reopenPcWindowIfReady() {
  if (!gPcPcb || gPcWithheldRecv == 0 || !gSpooler.isBelowLowWater()) return;
  uint32_t release = gPcWithheldRecv;
  gPcWithheldRecv = 0;
  while (release > 0) {
    uint16_t step = (release > 32768u) ? 32768u : static_cast<uint16_t>(release);
    tcp_recved(gPcPcb, step);
    release -= step;
  }
  tcp_output(gPcPcb);
}

inline void ensurePrinterConnecting();
inline bool pumpPrinterTx(struct tcp_pcb* callerPcb = nullptr);

inline bool pcOwnsFront() {
  return gPcJob && gPcJob == gSpooler.frontJob();
}

inline bool detachPc(bool abortIt) {
  if (gPrnPcb && gPjlReply.pending()) tcp_recved(gPrnPcb, gPjlReply.pending());
  gPjlReply.reset();
  if (gPcPcb && !abortIt && gPcWithheldRecv) tcp_recved(gPcPcb, static_cast<uint16_t>(gPcWithheldRecv));
  gPcWithheldRecv = 0;
  gPcWriteClosed = false;
  gPcJob = nullptr;
  return closePcbClean(&gPcPcb, abortIt);
}

inline void pumpPjlReply() {
  if (!pcOwnsFront()) return;
  uint16_t sent = gPjlReply.pump(gPrnPcb, gPcPcb);
  if (!sent) return;
  if (gPcWriteClosed) gPcHalfCloseMs = millis();
  gPrnLastActivityMs = millis();
  portENTER_CRITICAL(&gStatsMux);
  gTotalRxBytes += sent;
  portEXIT_CRITICAL(&gStatsMux);
}

// Returns true iff callerPcb was aborted via tcp_abort() during finalization.
inline bool finishFrontJobInTcpip(bool ok, const char* errReason, struct tcp_pcb* callerPcb = nullptr) {
  PrintSpooler::JobEntry* j = gSpooler.frontJob();
  if (!j) return false;
  uint32_t jobBytes = j->bytesTx;
  uint32_t elapsed = millis() - j->startedMs;
  uint32_t jobId = j->id;
  bool ownsPc = pcOwnsFront();
  bool callerAborted = false;

  struct tcp_pcb* prnWas = gPrnPcb;
  if (ok) {
    if (closePcbClean(&gPrnPcb, false) && prnWas == callerPcb) callerAborted = true;
    gSpooler.popFrontJob();
    portENTER_CRITICAL(&gStatsMux);
    gJobsCount++;
    gLastJobMs = elapsed;
    gLastJobBytes = jobBytes;
    gLastError[0] = '\0';
    portEXIT_CRITICAL(&gStatsMux);
    PetBus::postPrintCompleted(jobId, jobBytes);
  } else {
    if (closePcbClean(&gPrnPcb, true) && prnWas == callerPcb) callerAborted = true;
    gSpooler.abortFrontJob();
    portENTER_CRITICAL(&gStatsMux);
    gJobErrors++;
    snprintf(gLastError, sizeof(gLastError), "%s", errReason ? errReason : "tx_error");
    portEXIT_CRITICAL(&gStatsMux);
    PetBus::postPrintError(-1);
  }

  gPrnConnecting = false;
  gPrnConnected = false;
  gPrnHalfClosed = false;
  gPrnRemoteClosed = false;
  gPrnUnackedBytes = 0;
  gPrnRetries = 0;
  gPrnRetryAfterMs = 0;

  if (ownsPc) {
    struct tcp_pcb* pcWas = gPcPcb;
    if (detachPc(!ok) && pcWas == callerPcb) callerAborted = true;
  }
  gPjlReply.reset();

  reopenPcWindowIfReady();
  syncSpoolStatsInTcpip();
  notifyCtrlTask();

  // Immediately kick next queued back-to-back job if present in the 4 MB spooler.
  if (gSpooler.hasActiveJob()) {
    if (pcOwnsFront() && gPcWriteClosed) gPcHalfCloseMs = millis();
    ensurePrinterConnecting();
  }
  return callerAborted;
}

inline err_t prnRecvCb(void* /*arg*/, struct tcp_pcb* tpcb, struct pbuf* p, err_t err) {
  if (tpcb != gPrnPcb) {
    if (p) pbuf_free(p);
    return ERR_OK;
  }
  if (err != ERR_OK || !p) {
    if (p) pbuf_free(p);
    gPrnRemoteClosed = true;
    if (err != ERR_OK || !gSpooler.isFrontDrained()) {
      return finishFrontJobInTcpip(false, "printer_closed_early", tpcb) ? ERR_ABRT : ERR_OK;
    }
    if (gPrnHalfClosed && !gPrnUnackedBytes) {
      if (gPjlReply.pending()) {
        // The printer PCB can enter TIME_WAIT now. The PC ACK callback drains
        // the remaining, already copied reply before reporting completion.
        tcp_recved(tpcb, gPjlReply.pending());
        gPrnConnected = false;
        return closePcbClean(&gPrnPcb, false) ? ERR_ABRT : ERR_OK;
      }
      return finishFrontJobInTcpip(true, nullptr, tpcb) ? ERR_ABRT : ERR_OK;
    }
    return ERR_OK;
  }

  gPrnLastActivityMs = millis();
  if (pcOwnsFront()) {
    if (!gPjlReply.append(p)) return ERR_MEM;
    pumpPjlReply();
  } else {
    // A late PJL reply must never reach the next job's (different) client.
    tcp_recved(tpcb, p->tot_len);
  }
  pbuf_free(p);
  return ERR_OK;
}

inline err_t prnSentCb(void* /*arg*/, struct tcp_pcb* tpcb, u16_t acked) {
  if (tpcb != gPrnPcb) return ERR_OK;
  if (acked <= gPrnUnackedBytes) gPrnUnackedBytes -= acked;
  else gPrnUnackedBytes = 0;
  gPrnLastActivityMs = millis();

  if (pumpPrinterTx(tpcb)) return ERR_ABRT;

  if (gPrnPcb == tpcb && gPrnHalfClosed && gPrnUnackedBytes == 0) {
    if (!gPjlReply.pending() && (!pcOwnsFront() || gPrnRemoteClosed)) {
      if (finishFrontJobInTcpip(true, nullptr, tpcb)) return ERR_ABRT;
    }
  }
  return ERR_OK;
}

inline void prnErrCb(void* /*arg*/, err_t /*err*/) {
  // lwIP already freed gPrnPcb before calling errf.
  gPrnPcb = nullptr;
  gPrnConnecting = false;
  gPrnConnected = false;
  gPrnHalfClosed = false;
  gPrnRemoteClosed = false;
  gPrnUnackedBytes = 0;

  PrintSpooler::JobEntry* j = gSpooler.frontJob();
  if (!j) {
    syncSpoolStatsInTcpip();
    return;
  }

  if (!j->sentAny && gPrnRetries < 3) {
    gPrnRetries++;
    gPrnRetryAfterMs = millis() + 450u;
    if (gPrnRetries == 2 && !gManualOverride.load(std::memory_order_acquire)) {
      gRescanRequested.store(true, std::memory_order_release);
      notifyCtrlTask();
    }
    return;
  }

  finishFrontJobInTcpip(false, j->sentAny ? "printer_midstream_rst" : "printer_connect_fail", nullptr);
}

inline err_t prnPollCb(void* /*arg*/, struct tcp_pcb* tpcb) {
  if (tpcb != gPrnPcb) return ERR_OK;
  uint32_t now = millis();

  if (gPrnConnecting) {
    if (now - gPrnConnectStartMs > 4000u) {
      // Abort stuck SYN; retry logic handles pre-first-byte reconnects cleanly.
      closePcbClean(&gPrnPcb, true);
      gPrnConnecting = false;
      PrintSpooler::JobEntry* j = gSpooler.frontJob();
      if (j && !j->sentAny && gPrnRetries < 3) {
        gPrnRetries++;
        gPrnRetryAfterMs = now + 400u;
        if (gPrnRetries == 2 && !gManualOverride.load(std::memory_order_acquire)) {
          gRescanRequested.store(true, std::memory_order_release);
          notifyCtrlTask();
        }
      } else {
        finishFrontJobInTcpip(false, "printer_connect_timeout", nullptr);
      }
      return ERR_ABRT;
    }
    return ERR_OK;
  }

  if (pumpPrinterTx(tpcb)) return ERR_ABRT;
  if (gPrnPcb != tpcb) return ERR_OK;

  if (gPrnHalfClosed && gPrnUnackedBytes == 0) {
    pumpPjlReply();
    now = millis();
    if (!gPjlReply.pending() && (!pcOwnsFront() || gPrnRemoteClosed ||
        (now - gPrnFinAtMs >= kPjlLingerMs && now - gPcHalfCloseMs >= kPjlLingerMs))) {
      return finishFrontJobInTcpip(true, nullptr, tpcb) ? ERR_ABRT : ERR_OK;
    }
  }

  if (now - gPrnLastActivityMs > kPrinterWriteTimeoutMs) {
    finishFrontJobInTcpip(false, "printer_write_timeout", tpcb);
    return ERR_ABRT;
  }
  return ERR_OK;
}

inline err_t prnConnectedCb(void* /*arg*/, struct tcp_pcb* tpcb, err_t err) {
  if (tpcb != gPrnPcb) return ERR_OK;
  if (err != ERR_OK) {
    closePcbClean(&gPrnPcb, true);
    gPrnConnecting = false;
    finishFrontJobInTcpip(false, "printer_connect_err", nullptr);
    return ERR_ABRT;
  }
  gPrnConnecting = false;
  gPrnConnected = true;
  gPrnRetries = 0;
  gPrnLastActivityMs = millis();
  portENTER_CRITICAL(&gStatsMux);
  gPrinterOnline = true;
  portEXIT_CRITICAL(&gStatsMux);
  return pumpPrinterTx(tpcb) ? ERR_ABRT : ERR_OK;
}

inline void ensurePrinterConnecting() {
  if (gPrnPcb || gPrnConnecting || gPrnRemoteClosed || !gSpooler.hasActiveJob()) return;
  uint32_t now = millis();
  if (gPrnRetryAfterMs != 0 && static_cast<int32_t>(now - gPrnRetryAfterMs) < 0) return;

  bool found = false;
  IPAddress ip(0, 0, 0, 0);
  uint16_t port = kPrinterPort;
  portENTER_CRITICAL(&gStatsMux);
  found = gPrinterFound;
  ip = gPrinterIp;
  port = gPrinterPort;
  portEXIT_CRITICAL(&gStatsMux);

  if (!found || ip[0] == 0) {
    if (!gManualOverride.load(std::memory_order_acquire)) {
      gRescanRequested.store(true, std::memory_order_release);
      notifyCtrlTask();
    }
    return;
  }
  if (!isUsbSubnetIp(ip) && WiFi.status() != WL_CONNECTED) return;

  struct tcp_pcb* pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
  if (!pcb) return;

  tcp_nagle_disable(pcb);
  ip_set_option(pcb, SOF_KEEPALIVE);
  pcb->keep_idle = 15000;
  pcb->keep_intvl = 5000;
  pcb->keep_cnt = 3;
  tcp_arg(pcb, nullptr);
  tcp_recv(pcb, prnRecvCb);
  tcp_sent(pcb, prnSentCb);
  tcp_err(pcb, prnErrCb);
  tcp_poll(pcb, prnPollCb, 2);

  ip_addr_t dst{};
  dst.type = IPADDR_TYPE_V4;
  ip4_addr_set_u32(ip_2_ip4(&dst), static_cast<uint32_t>(ip));

  gPrnPcb = pcb;
  gPrnConnecting = true;
  gPrnConnected = false;
  gPrnHalfClosed = false;
  gPrnRemoteClosed = false;
  gPrnUnackedBytes = 0;
  gPrnConnectStartMs = now;
  gPrnLastActivityMs = now;

  if (tcp_connect(pcb, &dst, port, prnConnectedCb) != ERR_OK) {
    closePcbClean(&gPrnPcb, true);
    gPrnConnecting = false;
    gPrnRetryAfterMs = now + 500u;
  }
}

inline bool pumpPrinterTx(struct tcp_pcb* callerPcb) {
  if (!gPrnPcb || !gPrnConnected) return false;

  uint32_t pushedTotal = 0;
  while (gSpooler.frontAvailable() > 0) {
    uint16_t snd = tcp_sndbuf(gPrnPcb);
    uint16_t qlen = tcp_sndqueuelen(gPrnPcb);
    if (snd == 0 || qlen >= (TCP_SND_QUEUELEN - 2u)) break;

    uint32_t contig = 0;
    const uint8_t* ptr = gSpooler.peekFrontContiguous(&contig);
    if (!ptr || contig == 0) break;

    uint16_t chunk = (contig < snd) ? static_cast<uint16_t>(contig) : snd;
    uint8_t flags = TCP_WRITE_FLAG_COPY;
    if (gSpooler.frontAvailable() > chunk) flags |= TCP_WRITE_FLAG_MORE;

    err_t e = tcp_write(gPrnPcb, ptr, chunk, flags);
    if (e != ERR_OK) break;

    gSpooler.consumeFront(chunk);
    gPrnUnackedBytes += chunk;
    pushedTotal += chunk;
    gPrnLastActivityMs = millis();
  }

  if (pushedTotal > 0) {
    tcp_output(gPrnPcb);
    gWindowTxBytes.fetch_add(pushedTotal, std::memory_order_relaxed);
    portENTER_CRITICAL(&gStatsMux);
    gTotalTxBytes += pushedTotal;
    portEXIT_CRITICAL(&gStatsMux);
    reopenPcWindowIfReady();
    syncSpoolStatsInTcpip();
  }

  // Once front job is sealed & completely written into lwIP, send FIN to printer.
  if (gSpooler.isFrontDrained() && !gPrnHalfClosed) {
    if (tcp_shutdown(gPrnPcb, 0, 1) == ERR_OK) {
      gPrnHalfClosed = true;
      gPrnFinAtMs = millis();
      tcp_output(gPrnPcb);
      if (!gPrnUnackedBytes && !gPjlReply.pending() && (!pcOwnsFront() || gPrnRemoteClosed)) {
        return finishFrontJobInTcpip(true, nullptr, callerPcb);
      }
    }
  }
  return false;
}

// A TCP reset or an idle timeout before FIN must not turn a truncated job
// into a successful print. A queued sender only owns the unsealed tail.
inline bool abortPcIngest(tcp_pcb* caller, const char* reason) {
  if (pcOwnsFront() && !gPcWriteClosed) return finishFrontJobInTcpip(false, reason, caller);
  if (gPcJob && !gPcWriteClosed) {
    gSpooler.abortIngestJob();
    portENTER_CRITICAL(&gStatsMux);
    gJobErrors++;
    snprintf(gLastError, sizeof(gLastError), "%s", reason);
    portEXIT_CRITICAL(&gStatsMux);
    PetBus::postPrintError(-1);
  }
  bool aborted = detachPc(true);
  if (gPrnRemoteClosed && !gPrnPcb) finishFrontJobInTcpip(true, nullptr);
  syncSpoolStatsInTcpip();
  notifyCtrlTask();
  return aborted;
}

inline err_t pcRecvCb(void*, tcp_pcb* tpcb, pbuf* p, err_t err) {
  if (tpcb != gPcPcb) {
    if (p) pbuf_free(p);
    return ERR_OK;
  }
  if (err != ERR_OK) {
    if (p) pbuf_free(p);
    return abortPcIngest(tpcb, "pc_read_error") ? ERR_ABRT : ERR_OK;
  }

  uint32_t now = millis();
  if (!p) {
    if (!gPcJob) {
      // A TCP port check should not wake the printer or count as a job.
      bool aborted = detachPc(false);
      syncSpoolStatsInTcpip();
      return aborted ? ERR_ABRT : ERR_OK;
    }
    uint32_t bytes = gPcJob->bytesRx;
    uint32_t elapsed = now - gPcJob->startedMs;
    uint32_t rate = elapsed ? static_cast<uint32_t>((static_cast<uint64_t>(bytes) * 1000u) /
                                                    (static_cast<uint64_t>(elapsed) * 1024u)) : 0;
    portENTER_CRITICAL(&gStatsMux);
    gLastIngestKbps = rate;
    portEXIT_CRITICAL(&gStatsMux);
    gPcWriteClosed = true;
    gPcHalfCloseMs = now;
    gSpooler.sealIngestJob(now);
    // Large jobs release the Windows queue immediately. Keep short queries
    // attached to their own job even if a previous job is still draining.
    bool aborted = false;
    if (bytes > kSmallQueryMaxBytes && !gPjlReply.pending()) aborted = detachPc(false);
    ensurePrinterConnecting();
    if (pumpPrinterTx(tpcb)) aborted = true;
    syncSpoolStatsInTcpip();
    notifyCtrlTask();
    return aborted ? ERR_ABRT : ERR_OK;
  }

  uint16_t len = p->tot_len;
  if (!len) {
    pbuf_free(p);
    return ERR_OK;
  }
  if (!gPcJob) {
    gPcJob = gSpooler.beginJob(now, ++gJobIdCounter);
    if (!gPcJob) {
      pbuf_free(p);
      detachPc(true);
      syncSpoolStatsInTcpip();
      return ERR_ABRT;
    }
    PetBus::postPrintStarted(gPcJob->id);
    notifyCtrlTask();
  }
  if (!gSpooler.writePbuf(p)) return ERR_MEM;
  pbuf_free(p);
  gPcLastRxMs = now;
  gWindowRxBytes.fetch_add(len, std::memory_order_relaxed);

  // Preserve hysteresis until the queue has crossed the low watermark.
  if (gPcWithheldRecv || gSpooler.isAboveHighWater()) {
    gPcWithheldRecv += len;
    reopenPcWindowIfReady();
  } else {
    tcp_recved(tpcb, len);
  }
  ensurePrinterConnecting();
  bool aborted = pumpPrinterTx(tpcb);
  syncSpoolStatsInTcpip();
  return aborted ? ERR_ABRT : ERR_OK;
}

inline err_t pcSentCb(void*, tcp_pcb* tpcb, u16_t) {
  if (tpcb != gPcPcb) return ERR_OK;
  pumpPjlReply();
  if (gPrnRemoteClosed && !gPrnPcb && !gPjlReply.pending()) {
    return finishFrontJobInTcpip(true, nullptr, tpcb) ? ERR_ABRT : ERR_OK;
  }
  return ERR_OK;
}

inline void pcErrCb(void*, err_t) {
  gPcPcb = nullptr;  // Already freed by lwIP.
  abortPcIngest(nullptr, "pc_reset");
}

inline err_t pcPollCb(void*, tcp_pcb* tpcb) {
  if (tpcb != gPcPcb) return ERR_OK;
  uint32_t now = millis();
  if (!gPcJob) {
    if (now - gPcLastRxMs < 10000u) return ERR_OK;
    bool aborted = detachPc(false);
    syncSpoolStatsInTcpip();
    return aborted ? ERR_ABRT : ERR_OK;
  }
  reopenPcWindowIfReady();
  ensurePrinterConnecting();
  if (pumpPrinterTx(tpcb)) return ERR_ABRT;
  if (gPcPcb != tpcb) return ERR_OK;
  if (pcSentCb(nullptr, tpcb, 0) == ERR_ABRT) return ERR_ABRT;
  if (gPcPcb != tpcb) return ERR_OK;
  now = millis();
  if (gPcWriteClosed && pcOwnsFront() && gPrnHalfClosed && !gPjlReply.pending() &&
      now - gPcHalfCloseMs >= kPjlLingerMs && now - gPrnFinAtMs >= kPjlLingerMs) {
    bool aborted = detachPc(false);
    syncSpoolStatsInTcpip();
    return aborted ? ERR_ABRT : ERR_OK;
  }
  if ((!gPcWriteClosed && !gPcWithheldRecv && now - gPcLastRxMs >= kPrinterWriteTimeoutMs) ||
      (gPjlReply.pending() && now - gPrnLastActivityMs >= kPrinterWriteTimeoutMs)) {
    return abortPcIngest(tpcb, "pc_timeout") ? ERR_ABRT : ERR_OK;
  }
  return ERR_OK;
}

inline err_t pcAcceptCb(void*, tcp_pcb* newpcb, err_t err) {
  if (err != ERR_OK || !newpcb) return ERR_VAL;
  if (gUsbCycling.load() || gPcPcb || !gSpooler.canAcceptJob()) {
    tcp_abort(newpcb);
    return ERR_ABRT;
  }
  gPcPcb = newpcb;
  gPcLastRxMs = millis();
  tcp_nagle_disable(newpcb);
  ip_set_option(newpcb, SOF_KEEPALIVE);
  newpcb->keep_idle = 15000;
  newpcb->keep_intvl = 5000;
  newpcb->keep_cnt = 3;
  tcp_recv(newpcb, pcRecvCb);
  tcp_sent(newpcb, pcSentCb);
  tcp_err(newpcb, pcErrCb);
  tcp_poll(newpcb, pcPollCb, 2);
  syncSpoolStatsInTcpip();
  return ERR_OK;
}

// =========================================================================
// Lightweight Raw lwIP TCP:631 IPP Transparent Pass-Through (tiT-only)
// =========================================================================
inline bool closeIppSession(bool abortBoth, tcp_pcb* caller = nullptr) {
  tcp_pcb* pc = gIppPcPcb;
  tcp_pcb* prn = gIppPrnPcb;
  bool pcAborted = closePcbClean(&gIppPcPcb, abortBoth);
  bool prnAborted = closePcbClean(&gIppPrnPcb, abortBoth);
  gIppPrnConnected = gIppPcFin = gIppFinSent = gIppPrnFin = false;
  gIppRequest.reset();
  gIppReply.reset();
  syncSpoolStatsInTcpip();
  notifyCtrlTask();
  return (pcAborted && pc == caller) || (prnAborted && prn == caller);
}

// Called on data, connect, ACK and poll. A PC half-close must not discard
// either the buffered request or the subsequent printer response.
inline err_t pumpIpp(tcp_pcb* caller) {
  uint16_t up = gIppPrnConnected ? gIppRequest.pump(gIppPcPcb, gIppPrnPcb) : 0;
  uint16_t down = gIppReply.pump(gIppPrnPcb, gIppPcPcb);
  if (up || down) {
    gIppActivityMs = millis();
    gWindowRxBytes.fetch_add(up, std::memory_order_relaxed);
    gWindowTxBytes.fetch_add(down, std::memory_order_relaxed);
  }
  if (gIppPrnFin && !gIppRequest.pending()) {
    if (!gIppReply.pending()) return closeIppSession(false, caller) ? ERR_ABRT : ERR_OK;
    // Release the printer PCB before TIME_WAIT. Only the local copy remains.
    if (gIppPrnPcb) {
      tcp_recved(gIppPrnPcb, gIppReply.pending());
      gIppPrnConnected = false;
      bool same = caller == gIppPrnPcb;
      if (closePcbClean(&gIppPrnPcb, false) && same) return ERR_ABRT;
    }
  } else if (gIppPrnConnected && gIppPcFin && !gIppFinSent && !gIppRequest.pending()) {
    if (tcp_shutdown(gIppPrnPcb, 0, 1) == ERR_OK) gIppFinSent = true;
  }
  return ERR_OK;
}

inline err_t ippRecvCb(void*, tcp_pcb* pcb, pbuf* p, err_t err) {
  bool fromPc = pcb == gIppPcPcb;
  if (!fromPc && pcb != gIppPrnPcb) {
    if (p) pbuf_free(p);
    return ERR_OK;
  }
  if (err != ERR_OK || (fromPc && p && gIppPrnFin)) {
    if (p) pbuf_free(p);
    return closeIppSession(true, pcb) ? ERR_ABRT : ERR_OK;
  }
  gIppActivityMs = millis();
  if (p) {
    TcpRelay& relay = fromPc ? gIppRequest : gIppReply;
    if (!relay.append(p)) return ERR_MEM;
    pbuf_free(p);
  } else if (fromPc) {
    gIppPcFin = true;
  } else {
    gIppPrnFin = true;
  }
  return pumpIpp(pcb);
}

inline void ippErrCb(void* arg, err_t) {
  *static_cast<tcp_pcb**>(arg) = nullptr;  // lwIP has already freed this PCB.
  closeIppSession(true);
}

inline err_t ippSentCb(void*, tcp_pcb* pcb, u16_t) {
  gIppActivityMs = millis();
  return pumpIpp(pcb);
}

inline err_t ippPollCb(void*, tcp_pcb* pcb) {
  uint32_t limit = (!gIppPrnConnected && !gIppPrnFin) ? 8000u : kPrinterWriteTimeoutMs;
  if (millis() - gIppActivityMs >= limit) {
    return closeIppSession(true, pcb) ? ERR_ABRT : ERR_OK;
  }
  return pumpIpp(pcb);
}

inline err_t ippPrnConnectedCb(void*, tcp_pcb* pcb, err_t err) {
  if (pcb != gIppPrnPcb) return ERR_OK;
  if (err != ERR_OK) return closeIppSession(true, pcb) ? ERR_ABRT : ERR_OK;
  gIppPrnConnected = true;
  gIppActivityMs = millis();
  return pumpIpp(pcb);
}

inline void setupIppPeer(tcp_pcb** slot) {
  tcp_arg(*slot, slot);
  tcp_recv(*slot, ippRecvCb);
  tcp_sent(*slot, ippSentCb);
  tcp_poll(*slot, ippPollCb, 2);
  tcp_err(*slot, ippErrCb);
  tcp_nagle_disable(*slot);
}

inline err_t ippAcceptCb(void*, tcp_pcb* newpcb, err_t err) {
  if (err != ERR_OK || !newpcb) return ERR_VAL;
  portENTER_CRITICAL(&gStatsMux);
  bool found = gPrinterFound;
  IPAddress ip = gPrinterIp;
  portEXIT_CRITICAL(&gStatsMux);
  if (gUsbCycling.load() || !found || !ip[0] || gIppPcPcb || gIppPrnPcb) {
    tcp_abort(newpcb);
    return ERR_ABRT;
  }
  gIppPrnPcb = tcp_new_ip_type(IPADDR_TYPE_V4);
  if (!gIppPrnPcb) { tcp_abort(newpcb); return ERR_ABRT; }

  gIppPcPcb = newpcb;
  gIppActivityMs = millis();
  setupIppPeer(&gIppPcPcb);
  setupIppPeer(&gIppPrnPcb);
  ip_addr_t dst{};
  dst.type = IPADDR_TYPE_V4;
  ip4_addr_set_u32(ip_2_ip4(&dst), static_cast<uint32_t>(ip));
  if (tcp_connect(gIppPrnPcb, &dst, kIppPort, ippPrnConnectedCb) != ERR_OK) {
    closeIppSession(true, newpcb);
    return ERR_ABRT;
  }
  syncSpoolStatsInTcpip();
  notifyCtrlTask();
  return ERR_OK;
}

// =========================================================================
// tcpip_callback Commands (100% Thread-Safe Raw lwIP Entry Points)
// =========================================================================
inline struct tcp_pcb* createRawUsbListenerInTcpip(uint16_t port, tcp_accept_fn acceptCb, uint8_t backlog) {
  struct tcp_pcb* pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
  if (!pcb) return nullptr;
  ip_set_option(pcb, SOF_REUSEADDR);
  ip_addr_t bindAddr{};
  bindAddr.type = IPADDR_TYPE_V4;
  ip4_addr_set_u32(ip_2_ip4(&bindAddr), gNcmIpInfo.ip.addr);
  if (tcp_bind(pcb, &bindAddr, port) != ERR_OK) {
    tcp_close(pcb);
    return nullptr;
  }
  struct tcp_pcb* lpcb = tcp_listen_with_backlog(pcb, backlog);
  if (!lpcb) {
    tcp_close(pcb);
    return nullptr;
  }
  tcp_accept(lpcb, acceptCb);
  return lpcb;
}

inline void startBridgeListenersInTcpip(void* /*arg*/) {
  if (!gListen9100) gListen9100 = createRawUsbListenerInTcpip(kPrinterPort, pcAcceptCb, 4);
  if (!gListen631) gListen631 = createRawUsbListenerInTcpip(kIppPort, ippAcceptCb, 2);
}

inline void kickBridgeInTcpip(void* /*arg*/) {
  ensurePrinterConnecting();
  pumpPrinterTx();
  reopenPcWindowIfReady();
  syncSpoolStatsInTcpip();
}

inline void cancelAllJobsInTcpip(void* /*arg*/) {
  bool hadAny = gIppPcPcb || gPcPcb || gPrnPcb || gSpooler.hasActiveJob();
  if (gIppPcPcb || gIppPrnPcb) closeIppSession(true);
  detachPc(true);
  closePcbClean(&gPrnPcb, true);
  gSpooler.flushAll();
  gPrnConnecting = false;
  gPrnConnected = false;
  gPrnHalfClosed = false;
  gPrnRemoteClosed = false;
  gPrnUnackedBytes = 0;
  gPrnRetries = 0;
  gPrnRetryAfterMs = 0;
  if (hadAny) setLastError("cancelled");
  syncSpoolStatsInTcpip();
  notifyCtrlTask();
}

// =========================================================================
// Raw lwIP Zero-TIME_WAIT Probe & 6-Wide Subnet Scanner (via tcpip_callback)
// =========================================================================
struct RawProbeCtx {
  static constexpr uint8_t kMaxBatch = 6;
  struct Slot {
    RawProbeCtx* ctx;
    struct tcp_pcb* pcb;
    uint8_t idx;
  };
  IPAddress ips[kMaxBatch];
  Slot slots[kMaxBatch];
  uint16_t port;
  uint8_t count;
  int8_t hitIdx;
  uint8_t remaining;
  SemaphoreHandle_t doneSem;
};

inline void probeAbortAllInTcpip(void* arg) {
  auto* ctx = static_cast<RawProbeCtx*>(arg);
  for (uint8_t i = 0; i < ctx->count; i++) {
    struct tcp_pcb* pcb = ctx->slots[i].pcb;
    if (pcb) {
      ctx->slots[i].pcb = nullptr;
      tcp_arg(pcb, nullptr);
      tcp_err(pcb, nullptr);
      tcp_abort(pcb);  // Zero TIME_WAIT!
    }
  }
}

inline err_t rawProbeConnectedCb(void* arg, struct tcp_pcb* tpcb, err_t err) {
  auto* sl = static_cast<RawProbeCtx::Slot*>(arg);
  if (!sl || !sl->ctx) { tcp_abort(tpcb); return ERR_ABRT; }
  RawProbeCtx* ctx = sl->ctx;
  sl->pcb = nullptr;
  if (err == ERR_OK && ctx->hitIdx < 0) {
    ctx->hitIdx = static_cast<int8_t>(sl->idx);
  }
  tcp_arg(tpcb, nullptr);
  tcp_err(tpcb, nullptr);
  tcp_abort(tpcb);  // RST immediately -> 0 TIME_WAIT PCBs!
  if (ctx->hitIdx >= 0 || (ctx->remaining > 0 && --ctx->remaining == 0)) {
    xSemaphoreGive(ctx->doneSem);
  }
  return ERR_ABRT;
}

inline void rawProbeErrCb(void* arg, err_t /*err*/) {
  auto* sl = static_cast<RawProbeCtx::Slot*>(arg);
  if (!sl || !sl->ctx) return;
  // lwIP already freed the PCB before invoking errf; clear slot pointer to prevent use-after-free.
  sl->pcb = nullptr;
  RawProbeCtx* ctx = sl->ctx;
  if (ctx->remaining > 0 && --ctx->remaining == 0) {
    xSemaphoreGive(ctx->doneSem);
  }
}

inline void rawProbeStartInTcpip(void* arg) {
  auto* ctx = static_cast<RawProbeCtx*>(arg);
  ctx->hitIdx = -1;
  ctx->remaining = 0;
  for (uint8_t i = 0; i < ctx->count; i++) {
    ctx->slots[i].ctx = ctx;
    ctx->slots[i].pcb = nullptr;
    ctx->slots[i].idx = i;
    struct tcp_pcb* pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!pcb) continue;
    tcp_arg(pcb, &ctx->slots[i]);
    tcp_err(pcb, rawProbeErrCb);
    ip_addr_t dst{};
    dst.type = IPADDR_TYPE_V4;
    ip4_addr_set_u32(ip_2_ip4(&dst), static_cast<uint32_t>(ctx->ips[i]));
    if (tcp_connect(pcb, &dst, ctx->port, rawProbeConnectedCb) == ERR_OK) {
      ctx->slots[i].pcb = pcb;
      ctx->remaining++;
    } else {
      tcp_arg(pcb, nullptr);
      tcp_err(pcb, nullptr);
      tcp_abort(pcb);
    }
  }
  if (ctx->remaining == 0) {
    xSemaphoreGive(ctx->doneSem);
  }
}

inline bool probeBatchRawTcp(const IPAddress* ips, uint8_t count, uint16_t port, uint32_t timeoutMs, IPAddress* outHit) {
  if (count == 0 || count > RawProbeCtx::kMaxBatch) return false;
  StaticSemaphore_t semBuf{};
  RawProbeCtx ctx{};
  ctx.port = port;
  ctx.count = count;
  ctx.hitIdx = -1;
  ctx.doneSem = xSemaphoreCreateBinaryStatic(&semBuf);
  for (uint8_t i = 0; i < count; i++) ctx.ips[i] = ips[i];

  tcpip_callback_wait(rawProbeStartInTcpip, &ctx);
  xSemaphoreTake(ctx.doneSem, pdMS_TO_TICKS(timeoutMs));
  tcpip_callback_wait(probeAbortAllInTcpip, &ctx);

  if (ctx.hitIdx >= 0 && ctx.hitIdx < count) {
    if (outHit) *outHit = ctx.ips[ctx.hitIdx];
    return true;
  }
  return false;
}

inline bool probeSinglePortRaw(const IPAddress& ip, uint16_t port, uint32_t timeoutMs) {
  return probeBatchRawTcp(&ip, 1, port, timeoutMs, nullptr);
}

// =========================================================================
// NVS Cache & Printer Discovery (NVS write ONLY on change & outside active print)
// =========================================================================
inline void loadNvsPrinterCache(String& outSsid, IPAddress& outIp, IPAddress& outManualIp, uint16_t& outManualPort) {
  Preferences prefs;
  if (!prefs.begin("pbridge", true)) return;
  outSsid = prefs.getString("ssid", "");
  uint32_t ipRaw = prefs.getUInt("ip", 0);
  uint32_t manRaw = prefs.getUInt("man_ip", 0);
  uint16_t manPort = prefs.getUShort("man_port", kPrinterPort);
  prefs.end();
  outIp = IPAddress(ipRaw);
  outManualIp = IPAddress(manRaw);
  outManualPort = manPort ? manPort : kPrinterPort;
}

inline void flushPendingNvsIfIdle() {
  if (!gNvsDirty.load(std::memory_order_acquire)) return;
  if (PetBus::isBridgePrintingBusy(millis(), 3000)) return;

  char ssid[36]{};
  IPAddress ip(0, 0, 0, 0);
  bool isMan = gManualPersist.load(std::memory_order_acquire);
  uint16_t port = kPrinterPort;
  portENTER_CRITICAL(&gStatsMux);
  memcpy(ssid, gPendingNvsSsid, sizeof(ssid));
  ip = gPendingNvsIp;
  port = gPrinterPort;
  portEXIT_CRITICAL(&gStatsMux);

  Preferences prefs;
  if (prefs.begin("pbridge", false)) {
    if (isMan) {
      if (prefs.getUInt("man_ip", 0) != static_cast<uint32_t>(ip)) {
        prefs.putUInt("man_ip", static_cast<uint32_t>(ip));
      }
      if (prefs.getUShort("man_port", kPrinterPort) != port) {
        prefs.putUShort("man_port", port);
      }
    } else {
      if (prefs.getString("ssid", "") != String(ssid)) {
        prefs.putString("ssid", ssid);
      }
      if (prefs.getUInt("ip", 0) != static_cast<uint32_t>(ip)) {
        prefs.putUInt("ip", static_cast<uint32_t>(ip));
      }
    }
    prefs.end();
  }
  gNvsDirty.store(false, std::memory_order_release);
}

inline void scheduleNvsCacheUpdate(const char* ssid, const IPAddress& ip, bool manual) {
  portENTER_CRITICAL(&gStatsMux);
  snprintf(gPendingNvsSsid, sizeof(gPendingNvsSsid), "%s", ssid ? ssid : "");
  gPendingNvsIp = ip;
  portEXIT_CRITICAL(&gStatsMux);
  gManualPersist.store(manual, std::memory_order_release);
  gNvsDirty.store(true, std::memory_order_release);
}

inline bool scanSubnetRaw6Wide(IPAddress& foundIp) {
  IPAddress self = WiFi.localIP();
  IPAddress gw = WiFi.gatewayIP();
  IPAddress batch[RawProbeCtx::kMaxBatch];

  for (int base = 1; base <= 254; base += RawProbeCtx::kMaxBatch) {
    if (WiFi.status() != WL_CONNECTED || gManualOverride.load(std::memory_order_acquire)) return false;
    uint8_t n = 0;
    for (int j = 0; j < RawProbeCtx::kMaxBatch && (base + j) <= 254; j++) {
      uint8_t h = static_cast<uint8_t>(base + j);
      if (h == self[3] || h == gw[3]) continue;
      batch[n++] = IPAddress(self[0], self[1], self[2], h);
    }
    if (n > 0 && probeBatchRawTcp(batch, n, kPrinterPort, 280, &foundIp)) {
      return true;
    }
    vTaskDelay(1);
  }
  return false;
}

inline bool discoverPrinter(bool allowSubnetScan) {
  if (gManualOverride.load(std::memory_order_acquire)) return true;
  if (WiFi.status() != WL_CONNECTED) return false;

  String curSsid = WiFi.SSID();
  IPAddress ip(0, 0, 0, 0);

  // 1. NVS-cached IP fast path (<0.5s boot-to-ready).
  String cachedSsid;
  IPAddress cachedIp(0, 0, 0, 0), manIp(0, 0, 0, 0);
  uint16_t manPort = kPrinterPort;
  loadNvsPrinterCache(cachedSsid, cachedIp, manIp, manPort);

  if (manIp[0] != 0) {
    gManualOverride.store(true, std::memory_order_release);
    bool up = probeSinglePortRaw(manIp, manPort, 500);
    setPrinterState(true, up, manIp, manPort, "manual");
    tcpip_callback(kickBridgeInTcpip, nullptr);
    return true;
  }

  if (cachedSsid == curSsid && cachedIp[0] != 0 && probeSinglePortRaw(cachedIp, kPrinterPort, 450)) {
    setPrinterState(true, true, cachedIp, kPrinterPort, "nvs");
    tcpip_callback(kickBridgeInTcpip, nullptr);
    return true;
  }

  // 2. mDNS query (fast on LAN without internet DNS).
  static bool mdnsStarted = false;
  if (!mdnsStarted) {
    mdnsStarted = MDNS.begin("esp32-print-bridge");
  }
  if (mdnsStarted) {
    for (int attempt = 0; attempt < 2; attempt++) {
      ip = MDNS.queryHost(kPrinterHost, 1500);
      if (ip[0] != 0 && probeSinglePortRaw(ip, kPrinterPort, 1000)) {
        setPrinterState(true, true, ip, kPrinterPort, "mdns");
        scheduleNvsCacheUpdate(curSsid.c_str(), ip, false);
        tcpip_callback(kickBridgeInTcpip, nullptr);
        return true;
      }
      if (attempt == 0) vTaskDelay(pdMS_TO_TICKS(250));
    }
  }

  // 3. Router DNS query.
  if (WiFi.hostByName(kPrinterHost, ip) && ip[0] != 0 && probeSinglePortRaw(ip, kPrinterPort, 1000)) {
    setPrinterState(true, true, ip, kPrinterPort, "dns");
    scheduleNvsCacheUpdate(curSsid.c_str(), ip, false);
    tcpip_callback(kickBridgeInTcpip, nullptr);
    return true;
  }

  // 4. Raw lwIP 6-wide /24 TCP:9100 scan (0 TIME_WAIT PCBs).
  if (allowSubnetScan && scanSubnetRaw6Wide(ip)) {
    setPrinterState(true, true, ip, kPrinterPort, "scan9100");
    scheduleNvsCacheUpdate(curSsid.c_str(), ip, false);
    tcpip_callback(kickBridgeInTcpip, nullptr);
    return true;
  }

  setPrinterState(false, false, IPAddress(0, 0, 0, 0), kPrinterPort, "not_found");
  return false;
}

inline void publishHudStatus(uint32_t nowMs) {
  PetBus::BridgeHudStatus hud{};
  bool printing = false, draining = false, wifi = false, found = false, online = false;
  uint32_t spoolCap = 0, spoolUsed = 0, jobs = 0, lastAct = 0;
  uint16_t rxK = 0, txK = 0;
  char errCopy[32]{};

  portENTER_CRITICAL(&gStatsMux);
  wifi = gWifiReady;
  int8_t rssi = gWifiRssi;
  found = gPrinterFound;
  online = gPrinterOnline;
  printing = gPrintingNow;
  draining = gDrainingNow;
  hud.progressPct = gProgressPct;
  spoolCap = gSpoolCapSnapshot;
  spoolUsed = gSpoolUsedSnapshot;
  jobs = gJobsCount;
  lastAct = gLastActivityMs;
  rxK = gRxKbps;
  txK = gTxKbps;
  memcpy(errCopy, gLastError, sizeof(errCopy));
  portEXIT_CRITICAL(&gStatsMux);

  hud.usbNcmUp = ncm_link_active() && tud_ready();
  hud.wifiUp = wifi;
  hud.wifiRssi = rssi;
  hud.printerOnline = found && online;
  hud.printingBusy = printing || draining || spoolUsed > 0;
  hud.spoolUsedBytes = spoolUsed;
  hud.spoolCapBytes = spoolCap;
  hud.spoolPct = spoolCap ? static_cast<uint8_t>((static_cast<uint64_t>(spoolUsed) * 100u) / spoolCap) : 0;
  hud.rateKBps = (rxK >= txK) ? rxK : txK;
  hud.jobsCompleted = jobs;
  hud.lastActivityMs = lastAct ? lastAct : nowMs;

  if (printing || draining) {
    hud.state = PetBus::BridgeNetState::PRINTING;
    if (draining) {
      snprintf(hud.shortLabel, sizeof(hud.shortLabel), "DRN %uK", txK);
    } else if (rxK > 0) {
      snprintf(hud.shortLabel, sizeof(hud.shortLabel), "%uK/s", rxK);
    } else {
      snprintf(hud.shortLabel, sizeof(hud.shortLabel), "PRN*");
    }
  } else if (errCopy[0] != '\0' && (nowMs - lastAct < 10000u)) {
    hud.state = PetBus::BridgeNetState::PRINTER_ERROR;
    snprintf(hud.shortLabel, sizeof(hud.shortLabel), "ERR");
  } else if (found && online) {
    hud.state = PetBus::BridgeNetState::BRIDGE_READY;
    snprintf(hud.shortLabel, sizeof(hud.shortLabel), "PRN");
  } else if (wifi) {
    hud.state = PetBus::BridgeNetState::WIFI_READY;
    snprintf(hud.shortLabel, sizeof(hud.shortLabel), "SCAN");
  } else {
    hud.state = PetBus::BridgeNetState::WIFI_CONNECTING;
    snprintf(hud.shortLabel, sizeof(hud.shortLabel), "WIFI..");
  }

  PetBus::updateBridgeStatus(hud);
}

// =========================================================================
// USB Composite Initialization (CDC + NCM)
// =========================================================================
// Preserve 1200-baud touch bootloader recovery while disabling Arduino USBCDC's fragile
// 4-step DTR/RTS state machine that reboots when switching between RTS=1 and RTS=0 clients.
inline void onCdcLineCoding(void* /*arg*/, esp_event_base_t /*base*/, int32_t /*id*/, void* evData) {
  auto* d = static_cast<arduino_usb_cdc_event_data_t*>(evData);
  if (d && d->line_coding.bit_rate == 1200u) {
    usb_persist_restart(RESTART_BOOTLOADER);
  }
}

inline bool setupUsbImpl() {
  uint8_t baseMac[6]{};
  esp_efuse_mac_get_default(baseMac);
  tud_network_mac_address[0] = 0x02;
  tud_network_mac_address[1] = 0x54;
  tud_network_mac_address[2] = 0x50;
  tud_network_mac_address[3] = baseMac[3];
  tud_network_mac_address[4] = baseMac[4];
  tud_network_mac_address[5] = baseMac[5] & 0xFE;

  uint8_t hostMac[6];
  memcpy(hostMac, tud_network_mac_address, 6);
  hostMac[5] |= 0x01;
  snprintf(gHostMacHex, sizeof(gHostMacHex), "%02X%02X%02X%02X%02X%02X",
           hostMac[0], hostMac[1], hostMac[2], hostMac[3], hostMac[4], hostMac[5]);

  // Initialize esp_netif/event loop via Wi-Fi STA and disable modem sleep immediately.
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.setAutoReconnect(true);

  if (!gSpooler.init() || !gPjlReply.init() || !gIppRequest.init() || !gIppReply.init()) {
    Serial.println("[bridge] spooler init failed");
    return false;
  }
  portENTER_CRITICAL(&gStatsMux);
  gSpoolCapSnapshot = gSpooler.capacity();
  portEXIT_CRITICAL(&gStatsMux);

  if (!initNcmNetif()) {
    Serial.println("[bridge] initNcmNetif failed");
    return false;
  }

  if (!gUsbCdc) {
    gUsbCdc = new USBCDC(0);
    gUsbCdc->enableReboot(false);
    gUsbCdc->onEvent(ARDUINO_USB_CDC_LINE_CODING_EVENT, onCdcLineCoding);
  }
  if (tinyusb_enable_interface(USB_INTERFACE_CUSTOM, TUD_CDC_NCM_DESC_LEN, loadNcmDescriptor) != ESP_OK) {
    Serial.println("[bridge] tinyusb_enable_interface NCM failed");
    return false;
  }

  // Distinct PID 0x4006 + IAD binds usbccgp -> usbser (COM6) + inbox usbncm.sys (Win11 24H2).
  USB.VID(0x303A);
  USB.PID(0x4006);
  USB.manufacturerName("Espressif");
  USB.productName("ESP32-S3 Print Bridge");
  USB.usbClass(TUSB_CLASS_MISC);
  USB.usbSubClass(MISC_SUBCLASS_COMMON);
  USB.usbProtocol(MISC_PROTOCOL_IAD);
  bool started = USB.begin();
  if (gUsbCdc) gUsbCdc->begin();
  return started;
}

}  // namespace detail

inline Snapshot getSnapshot() {
  Snapshot s{};
  portENTER_CRITICAL(&detail::gStatsMux);
  s.usbUp = ncm_link_active() && tud_ready();
  s.wifiReady = detail::gWifiReady;
  s.wifiRssi = detail::gWifiRssi;
  memcpy(s.wifiSsid, detail::gWifiSsid, sizeof(s.wifiSsid));
  s.wifiIp = detail::gWifiIp;
  s.wifiGw = detail::gWifiGw;
  s.wifiMask = detail::gWifiMask;
  s.printerFound = detail::gPrinterFound;
  s.printerOnline = detail::gPrinterOnline;
  s.printingNow = detail::gPrintingNow;
  s.drainingNow = detail::gDrainingNow;
  s.rawConnected = detail::gRawConnected;
  s.ippActive = detail::gIppActive;
  s.progressPct = detail::gProgressPct;
  s.printerIp = detail::gPrinterIp;
  s.printerPort = detail::gPrinterPort;
  memcpy(s.printerMethod, detail::gPrinterMethod, sizeof(s.printerMethod));
  memcpy(s.lastError, detail::gLastError, sizeof(s.lastError));
  s.jobsCount = detail::gJobsCount;
  s.jobErrors = detail::gJobErrors;
  s.totalTxBytes = detail::gTotalTxBytes;
  s.totalRxBytes = detail::gTotalRxBytes;
  s.lastJobMs = detail::gLastJobMs;
  s.lastJobBytes = detail::gLastJobBytes;
  s.lastIngestKbps = detail::gLastIngestKbps;
  s.spoolCap = detail::gSpoolCapSnapshot;
  s.spoolUsed = detail::gSpoolUsedSnapshot;
  s.spoolPeak = detail::gSpoolPeakSnapshot;
  s.spoolQueuedJobs = detail::gSpoolJobsSnapshot;
  s.rxKbps = detail::gRxKbps;
  s.txKbps = detail::gTxKbps;
  s.ncmRxPkts = detail::gNcmRxPkts;
  s.ncmRxDrops = detail::gNcmRxDrops;
  s.ncmTxPkts = detail::gNcmTxPkts;
  s.ncmTxDrops = detail::gNcmTxDrops;
  portEXIT_CRITICAL(&detail::gStatsMux);

  s.ncmRxPauses = ncm_get_rx_pause_count();
  s.freeHeapInternal = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  s.freePsram = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  s.resetReason = static_cast<uint8_t>(esp_reset_reason());
  ncm_get_diag(&s.ncmDiag);
  return s;
}

inline int formatNcmDiag(char* out, size_t outSize) {
  ncm_diag_t d{};
  ncm_get_diag(&d);
  return snprintf(
      out, outSize,
      "[ncm] rst=%u set_itf=%lu ctrl=%lu out=%lu/%lu/%lu in=%lu/%lu/%lu max_in=%lu act=%u arm=%u tx=inf:%d/q:%d/s:%u,%u/k:%u/b:%u/len:%u",
      static_cast<unsigned>(esp_reset_reason()),
      static_cast<unsigned long>(d.set_itf), static_cast<unsigned long>(d.ctrl_reqs),
      static_cast<unsigned long>(d.out_cb), static_cast<unsigned long>(d.out_ok), static_cast<unsigned long>(d.out_fail),
      static_cast<unsigned long>(d.in_cb), static_cast<unsigned long>(d.in_tx), static_cast<unsigned long>(d.in_fail),
      static_cast<unsigned long>(d.max_in_sz), static_cast<unsigned>(d.data_active), static_cast<unsigned>(d.rx_armed),
      static_cast<int>(d.tx_inf), static_cast<int>(d.tx_q),
      static_cast<unsigned>(d.tx_s0), static_cast<unsigned>(d.tx_s1),
      static_cast<unsigned>(d.tx_kick), static_cast<unsigned>(d.ep_in_busy),
      static_cast<unsigned>(d.tx_last_len));
}

inline USBCDC* usbSerial() {
  return detail::gUsbCdc;
}

// Query TinyUSB directly instead of USBCDC::operator bool(), whose 4-state reboot_enable
// lineState machine skips connected=true on alternating Windows usbser.sys DTR/RTS opens.
inline bool usbSerialConnected() {
  return detail::gUsbCdc != nullptr && tud_cdc_n_connected(0);
}

inline void requestRescan() {
  detail::gManualOverride.store(false, std::memory_order_release);
  detail::gRescanRequested.store(true, std::memory_order_release);
  detail::notifyCtrlTask();
}

inline void requestCancel() {
  tcpip_callback(detail::cancelAllJobsInTcpip, nullptr);
  detail::notifyCtrlTask();
}

inline bool setManualPrinter(const IPAddress& ip, uint16_t port, bool persist) {
  uint16_t p = port ? port : kPrinterPort;
  detail::gManualOverride.store(true, std::memory_order_release);
  detail::setPrinterState(true, true, ip, p, persist ? "manual" : "override");
  if (persist) {
    detail::scheduleNvsCacheUpdate("", ip, true);
  }
  tcpip_callback(detail::kickBridgeInTcpip, nullptr);
  detail::notifyCtrlTask();
  return true;
}

inline void clearManualPrinter(bool clearNvs) {
  detail::gManualOverride.store(false, std::memory_order_release);
  if (clearNvs) {
    detail::scheduleNvsCacheUpdate("", IPAddress(0, 0, 0, 0), true);
  }
  detail::gRescanRequested.store(true, std::memory_order_release);
  detail::notifyCtrlTask();
}

inline bool requestUsbReconnect() {
  portENTER_CRITICAL(&detail::gStatsMux);
  bool busy = detail::gPrintingNow || detail::gRawConnected;
  portEXIT_CRITICAL(&detail::gStatsMux);
  if (busy || detail::gUsbCycling.load()) return false;
  detail::gUsbReconnectRequested.store(true);
  detail::notifyCtrlTask();
  return true;
}

inline void requestReboot(bool bootloader) {
  detail::gPendingRebootMode.store(bootloader ? 2u : 1u, std::memory_order_release);
  detail::notifyCtrlTask();
}

inline bool isBusy() {
  return PetBus::isBridgePrintingBusy(millis(), 3000);
}

}  // namespace PrintBridge

extern "C" void tud_network_init_cb(void) {
  PrintBridge::detail::notifyCtrlTask();
}

extern "C" void ncm_on_tx_slot_freed(void) {
  if (PrintBridge::detail::gNcmTxSpaceSem) {
    xSemaphoreGive(PrintBridge::detail::gNcmTxSpaceSem);
  }
}

extern "C" bool tud_network_recv_cb(const uint8_t* src, uint16_t size) {
  if (!PrintBridge::detail::gNcmNetif || size == 0 || size > CFG_TUD_NET_MTU) {
    return true;
  }
  uint8_t* buf = PrintBridge::detail::allocRxSlab();
  if (!buf) {
    // Signal lossless USB NAK backpressure to ncm_device_win11.c (zero packet drop!).
    return false;
  }
  memcpy(buf, src, size);
  if (esp_netif_receive(PrintBridge::detail::gNcmNetif, buf, size, buf) == ESP_OK) {
    portENTER_CRITICAL(&PrintBridge::detail::gStatsMux);
    PrintBridge::detail::gNcmRxPkts++;
    portEXIT_CRITICAL(&PrintBridge::detail::gStatsMux);
  } else {
    PrintBridge::detail::freeRxSlab(buf);
    portENTER_CRITICAL(&PrintBridge::detail::gStatsMux);
    PrintBridge::detail::gNcmRxDrops++;
    portEXIT_CRITICAL(&PrintBridge::detail::gStatsMux);
  }
  return true;
}

extern "C" uint16_t tud_network_xmit_cb(uint8_t* dst, void* ref, uint16_t arg) {
  memcpy(dst, ref, arg);
  return arg;
}
