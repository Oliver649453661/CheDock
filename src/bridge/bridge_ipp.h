#pragma once

#include "bridge_state.h"

namespace PrintBridge::detail {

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

}  // namespace PrintBridge::detail
