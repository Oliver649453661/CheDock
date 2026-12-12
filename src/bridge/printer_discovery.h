#pragma once

#include <ESPmDNS.h>
#include <Preferences.h>
#include "bridge_raw.h"  // kickBridgeInTcpip after printer selection

namespace PrintBridge::detail {

// Discovery, health probes and deferred NVS writes run from the control task.
// Raw TCP callbacks are always dispatched onto the lwIP thread.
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

}  // namespace PrintBridge::detail
