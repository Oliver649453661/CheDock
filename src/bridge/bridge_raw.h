#pragma once

#include "bridge_state.h"

namespace PrintBridge::detail {

// RAW 9100 ingestion, per-job replies and printer draining on the lwIP thread.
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
    gSpooler.sealIngestJob();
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

inline void kickBridgeInTcpip(void* /*arg*/) {
  ensurePrinterConnecting();
  pumpPrinterTx();
  reopenPcWindowIfReady();
  syncSpoolStatsInTcpip();
}

}  // namespace PrintBridge::detail
