#pragma once

#include "bridge_raw.h"
#include "bridge_ipp.h"
#include "printer_discovery.h"

namespace PrintBridge {
namespace detail {

// USB-bound listeners, cross-session commands and status publication.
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
  hud.spoolPct = spoolCap ? static_cast<uint8_t>((static_cast<uint64_t>(spoolUsed) * 100u) / spoolCap) : 0;
  hud.rateKBps = (rxK >= txK) ? rxK : txK;
  hud.jobsCompleted = jobs;

  if (printing || draining) {
    hud.state = PetBus::BridgeNetState::PRINTING;
  } else if (errCopy[0] != '\0' && (nowMs - lastAct < 10000u)) {
    hud.state = PetBus::BridgeNetState::PRINTER_ERROR;
  } else if (found && online) {
    hud.state = PetBus::BridgeNetState::BRIDGE_READY;
  } else if (wifi) {
    hud.state = PetBus::BridgeNetState::WIFI_READY;
  } else {
    hud.state = PetBus::BridgeNetState::WIFI_CONNECTING;
  }

  PetBus::updateBridgeStatus(hud);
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
