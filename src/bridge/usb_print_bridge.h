#pragma once

#include "bridge_net.h"
#include "bridge_web.h"
#include "ncm_recovery.h"

namespace PrintBridge {

namespace detail {

inline void startAllListenersInTcpip(void* /*arg*/) {
  startBridgeListenersInTcpip(nullptr);
  web::startHttpListenerInTcpip(nullptr);
}

// Runs on tiT with admission paused. Never replay a partial job on recovery.
// Fully spooled RAW jobs keep draining to the Wi-Fi printer independently.
inline void prepareUsbRecoveryInTcpip(void* arg) {
  bool manual = *static_cast<bool*>(arg);
  if (!manual) {
    ncm_diag_t d{};
    ncm_get_diag(&d);
    if (!tud_ready() || !d.data_active || d.tx_inf < 0 || d.tx_q < 0 || !d.ep_in_busy) return;
  }
  if (manual && (gPcPcb || gPrnPcb || gSpooler.hasActiveJob() || gIppPcPcb)) return;
  gUsbCycling.store(true);
  if (gIppPcPcb) closeIppSession(true);
  if (gPcPcb) abortPcIngest(nullptr, "usb_interrupted");
  for (auto& c : web::gHttpConns) {
    if (c.active) web::closeHttpConn(&c, true);
  }
}

inline void superviseUsbLink(NcmRecovery& monitor, uint32_t now) {
  ncm_diag_t diag{};
  ncm_get_diag(&diag);
  bool ready = tud_ready() && ncm_link_active();
  bool blocked = diag.tx_inf >= 0 && diag.tx_q >= 0 && diag.ep_in_busy;
  bool stalled = monitor.sample(now, ready, blocked, diag.in_cb, gTxTimeouts.load(), diag.set_itf);
  bool manual = gUsbReconnectRequested.exchange(false);
  if (!stalled && !manual) return;
  if (!ready || tcpip_callback_wait(prepareUsbRecoveryInTcpip, &manual) != ERR_OK || !gUsbCycling.load()) return;

  // Only re-enumerate this board. The ESP, Wi-Fi and display stay up. Never
  // wait for a USB transfer from inside a USB or lwIP callback.
  Serial.printf("[ncm] USB reconnect (%s) in=%lu timeouts=%lu\n",
                manual ? "serial" : "stalled", static_cast<unsigned long>(diag.in_cb),
                static_cast<unsigned long>(gTxTimeouts.load()));
  monitor.resetAt(now);
  if (tud_disconnect()) {
    vTaskDelay(pdMS_TO_TICKS(350));
    if (tud_connect()) {
      if (manual) gUsbManualReconnects.fetch_add(1);
      else gUsbRecoveries.fetch_add(1);
    }
  }
  gUsbCycling.store(false);
}

inline void bridgeCtrlTask(void* /*param*/) {
  PetBus::init();
  tcpip_callback_wait(startAllListenersInTcpip, nullptr);
  Serial.printf("[bridge] raw lwIP listeners 9100=%d 631=%d 80=%d on %u.%u.%u.%u (spool=%lu KB %s)\n",
                gListen9100 ? 1 : 0, gListen631 ? 1 : 0, web::gListen80 ? 1 : 0,
                kUsbIp[0], kUsbIp[1], kUsbIp[2], kUsbIp[3],
                static_cast<unsigned long>(gSpooler.capacity() / 1024u),
                gSpooler.isPsram() ? "PSRAM" : "SRAM");

  uint32_t lastWifiTry = 0;
  uint32_t lastWifiSample = 0;
  uint32_t wifiUpAt = 0;
  uint32_t lastDiscoverTry = 0;
  uint32_t lastHealthProbe = 0;
  uint32_t lastMetricsAt = millis();
  bool initialDiscoverDone = false;
  bool cdcDiagLogged = false;
  NcmRecovery usbMonitor;

  {
    char dline[224];
    formatNcmDiag(dline, sizeof(dline));
    Serial.println(dline);
  }

  while (true) {
    // Wait up to 200 ms (5 Hz metrics/HUD cadence) or wake immediately on bridge events.
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
    uint32_t now = millis();

    superviseUsbLink(usbMonitor, now);

    // Handle deferred remote reboot (after HTTP 200 response finishes flushing).
    uint8_t rebootMode = gPendingRebootMode.exchange(0u, std::memory_order_acq_rel);
    if (rebootMode != 0) {
      vTaskDelay(pdMS_TO_TICKS(150));
      if (rebootMode == 2u) {
        usb_persist_restart(RESTART_BOOTLOADER);
      } else {
        esp_restart();
      }
    }

    // Update rolling throughput metrics (KB/s) & publish HUD status to Pet Core 1.
    uint32_t dt = now - lastMetricsAt;
    if (dt >= 200u) {
      uint32_t rxB = gWindowRxBytes.exchange(0u, std::memory_order_acq_rel);
      uint32_t txB = gWindowTxBytes.exchange(0u, std::memory_order_acq_rel);
      uint16_t rxK = static_cast<uint16_t>((static_cast<uint64_t>(rxB) * 1000u) / (dt * 1024u));
      uint16_t txK = static_cast<uint16_t>((static_cast<uint64_t>(txB) * 1000u) / (dt * 1024u));
      portENTER_CRITICAL(&gStatsMux);
      gRxKbps = rxK;
      gTxKbps = txK;
      portEXIT_CRITICAL(&gStatsMux);
      lastMetricsAt = now;
    }

    // Supervise Wi-Fi STA state and cache RSSI/SSID/IP outside any spinlock or tiT callback.
    bool connected = (WiFi.status() == WL_CONNECTED);
    bool wifiChanged = (connected != gWifiReady);
    if (wifiChanged || (connected && (now - lastWifiSample >= 1000u))) {
      lastWifiSample = now;
      int8_t rssi = 0;
      char ssidBuf[36]{};
      IPAddress wip(0, 0, 0, 0), wgw(0, 0, 0, 0), wmask(0, 0, 0, 0);
      if (connected) {
        rssi = static_cast<int8_t>(WiFi.RSSI());
        String s = WiFi.SSID();
        snprintf(ssidBuf, sizeof(ssidBuf), "%s", s.c_str());
        wip = WiFi.localIP();
        wgw = WiFi.gatewayIP();
        wmask = WiFi.subnetMask();
      }
      portENTER_CRITICAL(&gStatsMux);
      gWifiReady = connected;
      gWifiRssi = rssi;
      memcpy(gWifiSsid, ssidBuf, sizeof(gWifiSsid));
      gWifiIp = wip;
      gWifiGw = wgw;
      gWifiMask = wmask;
      portEXIT_CRITICAL(&gStatsMux);

      if (wifiChanged) {
        if (connected) {
          WiFi.setSleep(false);
          esp_wifi_set_ps(WIFI_PS_NONE);
          wifiUpAt = now;
          initialDiscoverDone = false;
          Serial.printf("[bridge] WiFi up ip=%s gw=%s rssi=%d\n",
                        wip.toString().c_str(), wgw.toString().c_str(), static_cast<int>(rssi));
        } else {
          Serial.println("[bridge] WiFi disconnected");
          if (!gManualOverride.load(std::memory_order_acquire)) {
            setPrinterState(false, false, IPAddress(0, 0, 0, 0), kPrinterPort, "wifi_down");
          }
          initialDiscoverDone = false;
        }
      }
    }
    if (!connected && (now - lastWifiTry > 10000u)) {
      lastWifiTry = now;
      WiFi.reconnect();
    }

    // Mirror one-shot [ncm] reset_reason + counters when USB CDC opens (and on R rescan).
    if (usbSerialConnected() && !cdcDiagLogged) {
      cdcDiagLogged = true;
      char dline[224];
      formatNcmDiag(dline, sizeof(dline));
      gUsbCdc->println(dline);
    } else if (!usbSerialConnected()) {
      cdcDiagLogged = false;
    }

    // Printer discovery (NVS cache <0.5s -> mDNS -> DNS -> 6-wide raw TCP scan).
    bool wantRescan = gRescanRequested.exchange(false, std::memory_order_acq_rel);
    if (wantRescan) {
      char dline[224];
      formatNcmDiag(dline, sizeof(dline));
      Serial.println(dline);
      if (usbSerialConnected()) gUsbCdc->println(dline);
    }
    if (connected && wantRescan) {
      lastDiscoverTry = now;
      initialDiscoverDone = true;
      discoverPrinter(true);
    } else if (connected && !gManualOverride.load(std::memory_order_acquire)) {
      if (!initialDiscoverDone && (now - wifiUpAt >= kWifiSettleMs)) {
        initialDiscoverDone = true;
        lastDiscoverTry = now;
        discoverPrinter(false);
      } else if (initialDiscoverDone && !gPrinterFound && (now - lastDiscoverTry > 15000u)) {
        lastDiscoverTry = now;
        discoverPrinter(true);
      }
    }

    // Silent idle printer health check via TCP:80 (HP EWS; never pokes 9100 so fuser stays asleep!).
    if (connected && !gManualOverride.load(std::memory_order_acquire) && gPrinterFound &&
        !isBusy() && (now - lastHealthProbe >= kHealthProbeIntervalMs)) {
      lastHealthProbe = now;
      IPAddress ip(0, 0, 0, 0);
      portENTER_CRITICAL(&gStatsMux);
      ip = gPrinterIp;
      portEXIT_CRITICAL(&gStatsMux);
      if (ip[0] != 0 && !isUsbSubnetIp(ip)) {
        bool up = probeSinglePortRaw(ip, 80, 700);
        portENTER_CRITICAL(&gStatsMux);
        gPrinterOnline = up;
        portEXIT_CRITICAL(&gStatsMux);
      }
    }

    // Kick any pending retry in tiT and flush NVS cache strictly when idle.
    if (gSpoolJobsSnapshot > 0) {
      tcpip_callback(kickBridgeInTcpip, nullptr);
    }
    flushPendingNvsIfIdle();
    publishHudStatus(now);
  }
}

}  // namespace detail

// Initialize TinyUSB NCM + CDC directly on caller task (matches proven working scratch sequence;
// dcd_edpt_xfer dynamically binds ETS_USB_INTR_SOURCE with the TinyUSB task anyway).
inline bool setupUsb() {
  PetBus::init();
  return detail::setupUsbImpl();
}

inline bool startTask() {
  if (detail::gCtrlTask) return true;
  return xTaskCreatePinnedToCore(detail::bridgeCtrlTask, "bridge_ctrl", 6144, nullptr, 2, &detail::gCtrlTask, 0) == pdPASS;
}

inline bool begin() {
  return startTask();
}

}  // namespace PrintBridge
