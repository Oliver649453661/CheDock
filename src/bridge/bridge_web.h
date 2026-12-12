#pragma once

#include <Arduino.h>
#include <ctype.h>
#include <esp_app_desc.h>
#include <stdlib.h>
#include <string.h>
#include "bridge_net.h"
#include "../pet/pet_assets.h"
#include "../pet/pet_balance.h"

namespace PrintBridge {
namespace web {

// Offline dark-mode Dashboard WebUI served on GET / when Accept includes text/html.
inline const char kDashboardHtml[] = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>CheDock — ESP32-S3 Pet &amp; Print Bridge</title>
<style>
:root{--bg:#0d1117;--card:#161b22;--bd:#30363d;--fg:#e6edf3;--mut:#8b949e;--ok:#3fb950;--warn:#d29922;--err:#f85149;--acc:#58a6ff}
*{box-sizing:border-box}body{margin:0;padding:16px;font:14px/1.5 ui-sans-serif,system-ui,sans-serif;background:var(--bg);color:var(--fg)}
h1{font-size:18px;margin:0 0 12px;display:flex;align-items:center;gap:10px}.pill{font-size:12px;padding:2px 8px;border-radius:99px;background:#21262d;border:1px solid var(--bd)}
.ok{color:var(--ok);border-color:#238636}.warn{color:var(--warn);border-color:#9e6a03}.err{color:var(--err);border-color:#da3633}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(270px,1fr));gap:12px;max-width:1040px}
.card{background:var(--card);border:1px solid var(--bd);border-radius:10px;padding:14px}
.card h2{font-size:13px;text-transform:uppercase;letter-spacing:.06em;color:var(--mut);margin:0 0 10px}
.kv{display:flex;justify-content:space-between;gap:8px;padding:3px 0;border-bottom:1px solid #21262d}
.kv:last-child{border-bottom:0}.v{font-family:ui-monospace,Consolas,monospace;text-align:right}
.bar{height:10px;border-radius:6px;background:#21262d;overflow:hidden;margin:8px 0}.fill{height:100%;background:linear-gradient(90deg,var(--acc),var(--ok));width:0%;transition:width .25s}
.row{display:flex;flex-wrap:wrap;gap:8px;margin-top:10px}
button,input{background:#21262d;color:var(--fg);border:1px solid var(--bd);border-radius:6px;padding:6px 10px;font:inherit}
button{cursor:pointer}button:hover{border-color:var(--acc)}button.danger:hover{border-color:var(--err);color:var(--err)}
#msg{margin-top:10px;font-family:ui-monospace,Consolas,monospace;font-size:12px;color:var(--mut)}
</style></head><body>
<h1>CheDock <span id="st" class="pill">...</span></h1>
<div class="grid">
 <div class="card"><h2>Network &amp; Printer</h2>
  <div class="kv"><span>USB-NCM</span><span class="v" id="usb">-</span></div>
  <div class="kv"><span>Wi-Fi</span><span class="v" id="wifi">-</span></div>
  <div class="kv"><span>Printer</span><span class="v" id="prn">-</span></div>
  <div class="kv"><span>Method / Online</span><span class="v" id="pm">-</span></div>
  <div class="row">
   <button onclick="act('/api/rescan')">Rescan</button>
   <button class="danger" onclick="act('/api/cancel')">Cancel Job</button>
  </div>
 </div>
 <div class="card"><h2>4 MB PSRAM Spooler</h2>
  <div class="kv"><span>State / Jobs</span><span class="v" id="jobs">-</span></div>
  <div class="kv"><span>Rate (RX / TX)</span><span class="v" id="rate">-</span></div>
  <div class="kv"><span>Last Job / Ingest</span><span class="v" id="last">-</span></div>
  <div class="bar"><div id="sfill" class="fill"></div></div>
  <div class="kv"><span>Buffer (Used / Peak)</span><span class="v" id="sp">-</span></div>
  <div class="kv"><span>NCM Drops / Pauses</span><span class="v" id="ncm">-</span></div>
 </div>
 <div class="card"><h2>Desktop Pet &amp; System</h2>
  <div class="kv"><span>Firmware / HUD updates</span><span class="v" id="fw">-</span></div>
  <div class="kv"><span>Action / Frame</span><span class="v" id="pet">-</span></div>
  <div class="kv"><span>Max Render / Errors</span><span class="v" id="perf">-</span></div>
  <div class="kv"><span>Balance / Uptime</span><span class="v" id="bal">-</span></div>
  <div class="kv"><span>SRAM / PSRAM Free</span><span class="v" id="mem">-</span></div>
  <div class="row">
   <input id="actIdx" type="number" min="0" max="29" value="2" style="width:66px">
   <button onclick="petAct()">Play</button>
   <button onclick="act('/api/pet?cmd=test')">30-Test</button>
   <button onclick="act('/api/pet?cmd=cancel')">Stop</button>
   <button onclick="act('/api/pet?cmd=balance')">Poll $</button>
   <button class="danger" onclick="if(confirm('Reboot to ROM bootloader?'))act('/api/reboot?mode=bootloader')">Bootloader</button>
  </div>
 </div>
</div>
<div id="msg"></div>
<script>
const $=id=>document.getElementById(id);
const kb=b=>(b/1024).toFixed(1)+' KB';
async function act(u){try{const r=await fetch(u,{method:'POST'});$('msg').textContent=u+' -> '+r.status;poll();}catch(e){$('msg').textContent=e;}}
function petAct(){act('/api/pet?action='+encodeURIComponent($('actIdx').value)+'&immediate=1');}
async function poll(){
 try{
  const d=await (await fetch('/api/status')).json();
  const st=$('st');
  const ready=d.printer_found&&d.printer_online;
  st.textContent=d.printing?(d.ipp_active?'IPP':(d.draining?'DRAINING '+d.progress_pct+'%':'PRINTING')):(ready?'READY':(d.printer_found?'OFFLINE':'SCANNING'));
  st.className='pill '+(d.printing?'warn':(ready?'ok':'err'));
  $('fw').textContent=d.firmware+' '+d.build_id+' / '+d.hud_updates;
  $('usb').textContent=d.usb_ip+(d.usb_up?' (UP)':' (DOWN)');
  $('wifi').textContent=(d.wifi_connected?d.wifi_ssid+' '+d.wifi_ip+' ('+d.wifi_rssi+'dBm)':'offline');
  $('prn').textContent=d.printer_found?(d.printer_ip+':'+d.printer_port):'not found';
  $('pm').textContent=d.printer_method+' / '+(d.printer_online?'online':'offline');
  $('jobs').textContent=d.jobs+' ok / '+d.job_errors+' err (q='+d.spool_queued_jobs+')';
  $('rate').textContent=d.rx_kbps+' / '+d.tx_kbps+' KB/s';
  $('last').textContent=kb(d.last_job_bytes)+' in '+d.last_job_ms+'ms ('+d.last_ingest_kbps+' KB/s)';
  const pct=d.spool_cap?Math.min(100,(d.spool_used*100/d.spool_cap)):0;
  $('sfill').style.width=pct.toFixed(1)+'%';
  $('sp').textContent=kb(d.spool_used)+' / '+kb(d.spool_peak)+' ('+kb(d.spool_cap)+')';
  $('ncm').textContent='rx='+d.ncm_rx_drops+' tx='+d.ncm_tx_drops+' p='+d.ncm_rx_pauses;
  $('pet').textContent=d.pet_action+' (#'+d.pet_action_idx+') '+(d.pet_frame+1)+'/'+d.pet_frames;
  $('perf').textContent=d.pet_max_render_ms+' ms / decode='+d.pet_decode_errors+' spi='+d.display_errors;
  $('bal').textContent=(d.balance>=0?d.balance.toFixed(2)+' ':'')+d.balance_state+' / '+d.uptime_s+'s';
  $('mem').textContent=kb(d.free_heap_internal)+' / '+(d.free_psram/1048576).toFixed(2)+' MB';
 }catch(e){$('st').textContent='OFFLINE';$('st').className='pill err';}
}
poll();setInterval(poll,1000);
</script></body></html>)HTML";

inline struct tcp_pcb* gListen80 = nullptr;

struct HttpConn {
  static constexpr uint16_t kReqBufSize = 1024;
  static constexpr uint16_t kRespBufSize = 1792;
  bool active;
  struct tcp_pcb* pcb;
  char req[kReqBufSize];
  uint16_t reqLen;
  bool headerDone;
  uint16_t headerEnd;
  uint32_t contentLength;
  uint32_t createdMs;
  bool sending;
  char respHdr[192];
  uint16_t respHdrLen;
  uint16_t respHdrOff;
  const char* bodyPtr;      // Either respBody (copy) or kDashboardHtml (static Flash).
  bool bodyIsStatic;
  uint32_t bodyLen;
  uint32_t bodyOff;
  char respBody[kRespBufSize];
};

inline HttpConn gHttpConns[3]{};

inline void jsonEscape(const char* src, char* dst, size_t dstSize) {
  if (!dst || dstSize == 0) return;
  size_t j = 0;
  if (src) {
    for (size_t i = 0; src[i] != '\0' && j + 2 < dstSize; i++) {
      char c = src[i];
      if (c == '"' || c == '\\') {
        dst[j++] = '\\';
        dst[j++] = c;
      } else if (static_cast<unsigned char>(c) >= 0x20) {
        dst[j++] = c;
      }
    }
  }
  dst[j] = '\0';
}

inline int formatStatusJson(char* out, size_t outSize, const char* extraPrefix = nullptr) {
  Snapshot s = getSnapshot();
  PetBus::PetTelemetry pt{};
  PetBus::getPetTelemetry(&pt);

  char ssidEsc[72], errEsc[68], actEsc[44];
  jsonEscape(s.wifiSsid, ssidEsc, sizeof(ssidEsc));
  jsonEscape(s.lastError, errEsc, sizeof(errEsc));
  jsonEscape(pt.actionId, actEsc, sizeof(actEsc));

  const char* prefix = extraPrefix ? extraPrefix : "";
  const uint8_t* build = esp_app_get_description()->app_elf_sha256;
  int n = snprintf(
      out, outSize,
      "{%s\"firmware\":\"%s\",\"build_id\":\"%02x%02x%02x%02x%02x%02x\",\"usb_ip\":\"%u.%u.%u.%u\",\"usb_up\":%s,"
      "\"raw_connected\":%s,\"ipp_active\":%s,\"progress_pct\":%d,"
      "\"display_errors\":%lu,\"display_fault\":%lu,\"playback_ok\":%s,\"hud_updates\":%lu,\"balance_state\":\"%s\","
      "\"dma_windows\":%lu,\"dma_splits\":%lu,"
      "\"ncm_tx_timeouts\":%lu,\"ncm_recoveries\":%lu,\"usb_manual_reconnects\":%lu,"
      "\"ncm_out_fail\":%lu,\"ncm_in_fail\":%lu,\"ncm_active\":%s,"
      "\"wifi_connected\":%s,\"wifi_ssid\":\"%s\",\"wifi_rssi\":%d,"
      "\"wifi_ip\":\"%u.%u.%u.%u\",\"wifi_gw\":\"%u.%u.%u.%u\",\"wifi_mask\":\"%u.%u.%u.%u\","
      "\"printer_found\":%s,\"printer_online\":%s,\"printer_ip\":\"%u.%u.%u.%u\","
      "\"printer_port\":%u,\"printer_method\":\"%s\","
      "\"printing\":%s,\"draining\":%s,\"jobs\":%lu,\"job_errors\":%lu,\"last_error\":\"%s\","
      "\"tx_bytes\":%llu,\"rx_bytes\":%llu,\"last_job_ms\":%lu,\"last_job_bytes\":%lu,\"last_ingest_kbps\":%lu,"
      "\"spool_cap\":%lu,\"spool_used\":%lu,\"spool_peak\":%lu,\"spool_queued_jobs\":%u,"
      "\"rx_kbps\":%u,\"tx_kbps\":%u,"
      "\"ncm_rx_pkts\":%lu,\"ncm_rx_drops\":%lu,\"ncm_tx_pkts\":%lu,\"ncm_tx_drops\":%lu,\"ncm_rx_pauses\":%lu,"
      "\"free_heap\":%lu,\"free_heap_internal\":%lu,\"free_psram\":%lu,"
      "\"pet_action\":\"%s\",\"pet_action_idx\":%u,\"pet_frame\":%u,\"pet_frames\":%u,"
      "\"pet_max_render_ms\":%lu,\"pet_decode_errors\":%lu,\"balance\":%.2f,\"uptime_s\":%lu,"
      "\"rst_reason\":%u,\"ncm_set_itf\":%lu,\"ncm_out_cb\":%lu,\"ncm_in_cb\":%lu}\n",
      prefix, kFirmwareVersion, build[0], build[1], build[2], build[3], build[4], build[5],
      kUsbIp[0], kUsbIp[1], kUsbIp[2], kUsbIp[3], s.usbUp ? "true" : "false",
      s.rawConnected ? "true" : "false", s.ippActive ? "true" : "false",
      s.progressPct <= 100 ? static_cast<int>(s.progressPct) : -1,
      static_cast<unsigned long>(pt.displayErrors), static_cast<unsigned long>(pt.displayFault),
      pt.playbackOk ? "true" : "false", static_cast<unsigned long>(pt.hudUpdates),
      PetBalance::pollState(),
      static_cast<unsigned long>(pt.dmaWindows), static_cast<unsigned long>(pt.dmaSplits),
      static_cast<unsigned long>(detail::gTxTimeouts.load()),
      static_cast<unsigned long>(detail::gUsbRecoveries.load()),
      static_cast<unsigned long>(detail::gUsbManualReconnects.load()),
      static_cast<unsigned long>(s.ncmDiag.out_fail), static_cast<unsigned long>(s.ncmDiag.in_fail),
      s.ncmDiag.data_active ? "true" : "false",
      s.wifiReady ? "true" : "false", ssidEsc, static_cast<int>(s.wifiRssi),
      s.wifiIp[0], s.wifiIp[1], s.wifiIp[2], s.wifiIp[3],
      s.wifiGw[0], s.wifiGw[1], s.wifiGw[2], s.wifiGw[3],
      s.wifiMask[0], s.wifiMask[1], s.wifiMask[2], s.wifiMask[3],
      s.printerFound ? "true" : "false", s.printerOnline ? "true" : "false",
      s.printerIp[0], s.printerIp[1], s.printerIp[2], s.printerIp[3],
      static_cast<unsigned>(s.printerPort), s.printerMethod,
      s.printingNow ? "true" : "false", s.drainingNow ? "true" : "false",
      static_cast<unsigned long>(s.jobsCount), static_cast<unsigned long>(s.jobErrors), errEsc,
      static_cast<unsigned long long>(s.totalTxBytes), static_cast<unsigned long long>(s.totalRxBytes),
      static_cast<unsigned long>(s.lastJobMs), static_cast<unsigned long>(s.lastJobBytes),
      static_cast<unsigned long>(s.lastIngestKbps),
      static_cast<unsigned long>(s.spoolCap), static_cast<unsigned long>(s.spoolUsed),
      static_cast<unsigned long>(s.spoolPeak), static_cast<unsigned>(s.spoolQueuedJobs),
      static_cast<unsigned>(s.rxKbps), static_cast<unsigned>(s.txKbps),
      static_cast<unsigned long>(s.ncmRxPkts), static_cast<unsigned long>(s.ncmRxDrops),
      static_cast<unsigned long>(s.ncmTxPkts), static_cast<unsigned long>(s.ncmTxDrops),
      static_cast<unsigned long>(s.ncmRxPauses),
      static_cast<unsigned long>(s.freeHeapInternal), static_cast<unsigned long>(s.freeHeapInternal),
      static_cast<unsigned long>(s.freePsram),
      actEsc, static_cast<unsigned>(pt.activeAction), static_cast<unsigned>(pt.currentFrame),
      static_cast<unsigned>(pt.totalFrames), static_cast<unsigned long>(pt.maxRenderMs),
      static_cast<unsigned long>(pt.decodeErrors), static_cast<double>(pt.balance),
      static_cast<unsigned long>(millis() / 1000u),
      static_cast<unsigned>(s.resetReason), static_cast<unsigned long>(s.ncmDiag.set_itf),
      static_cast<unsigned long>(s.ncmDiag.out_cb), static_cast<unsigned long>(s.ncmDiag.in_cb));
  if (n < 0 || static_cast<size_t>(n) >= outSize) {
    return snprintf(out, outSize, "{\"ok\":false,\"error\":\"status_overflow\"}\n");
  }
  return n;
}

// Returns true iff tcp_abort() was invoked on c->pcb.
inline bool closeHttpConn(HttpConn* c, bool abortIt) {
  if (!c) return false;
  struct tcp_pcb* pcb = c->pcb;
  c->pcb = nullptr;
  c->active = false;
  c->sending = false;
  if (pcb) {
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
  }
  return false;
}

inline bool pumpHttpTx(HttpConn* c) {
  if (!c || !c->pcb || !c->sending) return false;
  bool wrote = false;

  while (c->respHdrOff < c->respHdrLen) {
    uint16_t snd = tcp_sndbuf(c->pcb);
    if (snd == 0) break;
    uint16_t rem = c->respHdrLen - c->respHdrOff;
    uint16_t chunk = (rem < snd) ? rem : snd;
    uint8_t flags = TCP_WRITE_FLAG_COPY | ((c->bodyLen > 0 || chunk < rem) ? TCP_WRITE_FLAG_MORE : 0);
    if (tcp_write(c->pcb, c->respHdr + c->respHdrOff, chunk, flags) != ERR_OK) break;
    c->respHdrOff += chunk;
    wrote = true;
  }

  if (c->respHdrOff >= c->respHdrLen) {
    while (c->bodyOff < c->bodyLen) {
      uint16_t snd = tcp_sndbuf(c->pcb);
      if (snd == 0) break;
      uint32_t rem = c->bodyLen - c->bodyOff;
      uint16_t chunk = (rem < snd) ? static_cast<uint16_t>(rem) : snd;
      uint8_t flags = (c->bodyIsStatic ? 0 : TCP_WRITE_FLAG_COPY) | ((c->bodyOff + chunk < c->bodyLen) ? TCP_WRITE_FLAG_MORE : 0);
      if (tcp_write(c->pcb, c->bodyPtr + c->bodyOff, chunk, flags) != ERR_OK) break;
      c->bodyOff += chunk;
      wrote = true;
    }
  }

  if (wrote) tcp_output(c->pcb);
  if (c->respHdrOff >= c->respHdrLen && c->bodyOff >= c->bodyLen) {
    return closeHttpConn(c, false);
  }
  return false;
}

inline bool startHttpResponse(HttpConn* c, const char* statusLine, const char* contentType,
                              const char* body, uint32_t bodyLen, bool bodyIsStatic,
                              const char* extraHeader = nullptr) {
  c->bodyPtr = body;
  c->bodyLen = bodyLen;
  c->bodyOff = 0;
  c->bodyIsStatic = bodyIsStatic;
  int hlen = snprintf(
      c->respHdr, sizeof(c->respHdr),
      "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %lu\r\n%sConnection: close\r\n\r\n",
      statusLine, contentType, static_cast<unsigned long>(bodyLen), extraHeader ? extraHeader : "");
  if (hlen < 0) hlen = 0;
  if (static_cast<size_t>(hlen) >= sizeof(c->respHdr)) hlen = static_cast<int>(sizeof(c->respHdr) - 1);
  c->respHdrLen = static_cast<uint16_t>(hlen);
  c->respHdrOff = 0;
  c->sending = true;
  return pumpHttpTx(c);
}

template <size_t N>
inline bool jsonReply(HttpConn* c, const char* status, const char (&body)[N], const char* header = nullptr) {
  return startHttpResponse(c, status, "application/json", body, N - 1, true, header);
}

inline bool parseDecimal(const char* str, unsigned max, unsigned* value) {
  if (!str || !*str) return false;
  unsigned result = 0;
  for (; *str; ++str) {
    if (*str < '0' || *str > '9') return false;
    result = result * 10u + (*str - '0');
    if (result > max) return false;
  }
  *value = result;
  return true;
}

inline bool extractQueryParam(const char* query, const char* key, char* out, size_t outSize) {
  if (!query || !key || !out || outSize == 0) return false;
  size_t klen = strlen(key);
  const char* p = query;
  while (*p) {
    if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
      p += klen + 1;
      size_t j = 0;
      while (*p && *p != '&' && *p != ' ' && j + 1 < outSize) {
        out[j++] = *p++;
      }
      out[j] = '\0';
      return true;
    }
    while (*p && *p != '&') p++;
    if (*p == '&') p++;
  }
  return false;
}

inline bool extractJsonField(const char* body, const char* key, char* out, size_t outSize) {
  if (!body || !key || !out || outSize == 0) return false;
  char pat[36];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char* p = strstr(body, pat);
  if (!p) return false;
  p += strlen(pat);
  while (*p && (*p == ' ' || *p == '\t' || *p == ':')) p++;
  if (*p == '"') {
    p++;
    size_t j = 0;
    while (*p && *p != '"' && j + 1 < outSize) out[j++] = *p++;
    out[j] = '\0';
    return true;
  }
  size_t j = 0;
  while (*p && *p != ',' && *p != '}' && *p != ' ' && *p != '\r' && *p != '\n' && j + 1 < outSize) {
    out[j++] = *p++;
  }
  out[j] = '\0';
  return j > 0;
}

inline bool extractParam(const char* query, const char* body, const char* key, char* out, size_t outSize) {
  return extractQueryParam(query, key, out, outSize) || extractJsonField(body, key, out, outSize);
}

inline bool parseBoolStr(const char* v, bool defaultVal) {
  if (!v || !v[0]) return defaultVal;
  if (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0) return true;
  if (strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "no") == 0) return false;
  return defaultVal;
}

inline bool headerAcceptsHtml(const char* hdr, uint16_t hdrLen) {
  const char* p = hdr;
  const char* end = hdr + hdrLen;
  while (p < end) {
    const char* lineEnd = strstr(p, "\r\n");
    if (!lineEnd || lineEnd > end) lineEnd = end;
    if ((lineEnd - p) >= 7 && strncasecmp(p, "Accept:", 7) == 0) {
      const char* v = p + 7;
      for (const char* q = v; q + 9 <= lineEnd; q++) {
        if (strncasecmp(q, "text/html", 9) == 0) return true;
      }
    }
    p = (lineEnd + 2 <= end) ? (lineEnd + 2) : end;
  }
  return false;
}

inline bool handleHttpRequestInTcpip(HttpConn* c) {
  char method[8]{};
  char target[160]{};
  const char* sp1 = strchr(c->req, ' ');
  if (!sp1) {
    return jsonReply(c, "400 Bad Request", "{\"ok\":false}\n");
  }
  size_t mlen = static_cast<size_t>(sp1 - c->req);
  if (mlen >= sizeof(method)) mlen = sizeof(method) - 1;
  memcpy(method, c->req, mlen);
  method[mlen] = '\0';

  const char* pStart = sp1 + 1;
  const char* sp2 = strchr(pStart, ' ');
  size_t tlen = sp2 ? static_cast<size_t>(sp2 - pStart) : strlen(pStart);
  if (!sp2 || tlen >= sizeof(target)) return jsonReply(c, "400 Bad Request", "{\"ok\":false}\n");
  memcpy(target, pStart, tlen);
  target[tlen] = '\0';

  char* query = strchr(target, '?');
  if (query) {
    *query = '\0';
    query++;
  }
  const char* body = (c->headerEnd < c->reqLen) ? (c->req + c->headerEnd) : "";
  bool isPost = (strcmp(method, "POST") == 0);
  bool isGet = (strcmp(method, "GET") == 0);

  // 1. Dashboard WebUI or JSON status on GET /
  if (isGet && strcmp(target, "/") == 0) {
    if (headerAcceptsHtml(c->req, c->headerEnd)) {
      return startHttpResponse(c, "200 OK", "text/html; charset=utf-8", kDashboardHtml, sizeof(kDashboardHtml) - 1, true);
    }
    int blen = formatStatusJson(c->respBody, sizeof(c->respBody));
    return startHttpResponse(c, "200 OK", "application/json", c->respBody, static_cast<uint32_t>(blen), false);
  }

  // 2. Always-JSON status endpoints
  if (isGet && (strcmp(target, "/status") == 0 || strcmp(target, "/api/status") == 0)) {
    int blen = formatStatusJson(c->respBody, sizeof(c->respBody));
    return startHttpResponse(c, "200 OK", "application/json", c->respBody, static_cast<uint32_t>(blen), false);
  }

  // Keep an active job pinned to one destination. These handlers run in tiT.
  if ((isPost || (isGet && strcmp(target, "/rescan") == 0)) &&
      (strcmp(target, "/api/printer") == 0 || strcmp(target, "/api/reboot") == 0 ||
       strcmp(target, "/rescan") == 0 || strcmp(target, "/api/rescan") == 0) &&
      (detail::gSpooler.hasActiveJob() || detail::gPcPcb || detail::gIppPcPcb)) {
    return jsonReply(c, "409 Conflict", "{\"ok\":false,\"error\":\"busy\"}\n");
  }

  // 3. Rescan (GET /rescan kept for backward compat + POST /rescan + POST /api/rescan)
  if ((strcmp(target, "/rescan") == 0 && (isGet || isPost)) ||
      (strcmp(target, "/api/rescan") == 0 && isPost)) {
    requestRescan();
    int blen = formatStatusJson(c->respBody, sizeof(c->respBody), "\"ok\":true,\"action\":\"rescan\",");
    return startHttpResponse(c, "200 OK", "application/json", c->respBody, static_cast<uint32_t>(blen), false);
  }

  // 4. POST /api/cancel (strictly POST)
  if (strcmp(target, "/api/cancel") == 0) {
    if (!isPost) {
      return jsonReply(c, "405 Method Not Allowed", "{\"ok\":false,\"error\":\"post_only\"}\n", "Allow: POST\r\n");
    }
    detail::cancelAllJobsInTcpip(nullptr);
    int blen = formatStatusJson(c->respBody, sizeof(c->respBody), "\"ok\":true,\"action\":\"cancel\",");
    return startHttpResponse(c, "200 OK", "application/json", c->respBody, static_cast<uint32_t>(blen), false);
  }

  // 5. POST /api/printer (supports optional port + persist:false paper-free test sink override)
  if (strcmp(target, "/api/printer") == 0) {
    if (!isPost) {
      return jsonReply(c, "405 Method Not Allowed", "{\"ok\":false,\"error\":\"post_only\"}\n", "Allow: POST\r\n");
    }
    char ipVal[32]{}, portVal[12]{}, persistVal[12]{};
    extractParam(query, body, "ip", ipVal, sizeof(ipVal));
    extractParam(query, body, "port", portVal, sizeof(portVal));
    extractParam(query, body, "persist", persistVal, sizeof(persistVal));
    bool persist = parseBoolStr(persistVal, false);

    if (strcasecmp(ipVal, "auto") == 0) {
      clearManualPrinter(persist);
      int blen = formatStatusJson(c->respBody, sizeof(c->respBody), "\"ok\":true,\"action\":\"auto\",");
      return startHttpResponse(c, "200 OK", "application/json", c->respBody, static_cast<uint32_t>(blen), false);
    }

    IPAddress parsedIp;
    if (!parsedIp.fromString(ipVal) || parsedIp.type() != IPv4 ||
        !parsedIp[0] || parsedIp[0] >= 224 || parsedIp[0] == 127 ||
        parsedIp == IPAddress(kUsbIp) || (persist && detail::isUsbSubnetIp(parsedIp))) {
      return jsonReply(c, "400 Bad Request", "{\"ok\":false,\"error\":\"invalid_ip\"}\n");
    }
    uint16_t port = kPrinterPort;
    if (portVal[0] != '\0') {
      unsigned pv;
      if (!parseDecimal(portVal, 65535u, &pv) || !pv) {
        return jsonReply(c, "400 Bad Request", "{\"ok\":false,\"error\":\"invalid_port\"}\n");
      }
      port = static_cast<uint16_t>(pv);
    }
    setManualPrinter(parsedIp, port, persist);
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "\"ok\":true,\"persist\":%s,", persist ? "true" : "false");
    int blen = formatStatusJson(c->respBody, sizeof(c->respBody), prefix);
    return startHttpResponse(c, "200 OK", "application/json", c->respBody, static_cast<uint32_t>(blen), false);
  }

  // 6. POST /api/pet (action trigger / 30-action test / cancel / force balance poll)
  if (strcmp(target, "/api/pet") == 0) {
    if (!isPost) {
      return jsonReply(c, "405 Method Not Allowed", "{\"ok\":false,\"error\":\"post_only\"}\n", "Allow: POST\r\n");
    }
    char actVal[12]{}, immVal[12]{}, cmdVal[20]{};
    bool hasAct = extractParam(query, body, "action", actVal, sizeof(actVal));
    extractParam(query, body, "immediate", immVal, sizeof(immVal));
    bool hasCmd = extractParam(query, body, "cmd", cmdVal, sizeof(cmdVal));
    bool ok = false;
    if (hasCmd) {
      if (strcasecmp(cmdVal, "test") == 0) ok = PetBus::postTestStart();
      else if (strcasecmp(cmdVal, "cancel") == 0) ok = PetBus::postTestCancel();
      else if (strcasecmp(cmdVal, "balance") == 0) ok = PetBus::postForceBalancePoll();
    } else if (hasAct) {
      unsigned idx;
      if (parseDecimal(actVal, PET_ACTION_COUNT - 1u, &idx)) {
        ok = PetBus::postAction(static_cast<uint8_t>(idx), parseBoolStr(immVal, false));
      }
    }
    if (!ok) {
      return jsonReply(c, "400 Bad Request", "{\"ok\":false,\"error\":\"invalid_pet_cmd\"}\n");
    }
    return jsonReply(c, "200 OK", "{\"ok\":true}\n");
  }

  // 7. POST /api/reboot (strictly POST)
  if (strcmp(target, "/api/reboot") == 0) {
    if (!isPost) {
      return jsonReply(c, "405 Method Not Allowed", "{\"ok\":false,\"error\":\"post_only\"}\n", "Allow: POST\r\n");
    }
    char modeVal[20]{};
    extractParam(query, body, "mode", modeVal, sizeof(modeVal));
    bool boot = (strcasecmp(modeVal, "bootloader") == 0);
    if (*modeVal && !boot && strcasecmp(modeVal, "normal") != 0) {
      return jsonReply(c, "400 Bad Request", "{\"ok\":false,\"error\":\"invalid_mode\"}\n");
    }
    requestReboot(boot);
    int blen = snprintf(c->respBody, sizeof(c->respBody), "{\"ok\":true,\"mode\":\"%s\"}\n", boot ? "bootloader" : "normal");
    return startHttpResponse(c, "200 OK", "application/json", c->respBody, static_cast<uint32_t>(blen), false);
  }

  // Fallback: backward-compatible JSON status on unknown GET paths, 404 on unknown POST.
  if (isGet) {
    int blen = formatStatusJson(c->respBody, sizeof(c->respBody));
    return startHttpResponse(c, "200 OK", "application/json", c->respBody, static_cast<uint32_t>(blen), false);
  }
  return jsonReply(c, "404 Not Found", "{\"ok\":false,\"error\":\"not_found\"}\n");
}

inline uint32_t parseContentLength(const char* hdr, uint16_t hdrLen) {
  const char* end = hdr + hdrLen;
  uint32_t length = 0;
  bool seen = false;
  for (const char* p = hdr; p < end;) {
    const char* eol = strstr(p, "\r\n");
    if (!eol || eol > end) return UINT32_MAX;
    if (strncasecmp(p, "Transfer-Encoding:", 18) == 0) return UINT32_MAX;
    if (strncasecmp(p, "Content-Length:", 15) == 0) {
      if (seen) return UINT32_MAX;
      seen = true;
      const char* v = p + 15;
      while (v < eol && (*v == ' ' || *v == '\t')) ++v;
      if (v == eol || !isdigit(static_cast<unsigned char>(*v))) return UINT32_MAX;
      while (v < eol && *v >= '0' && *v <= '9') {
        length = length * 10u + (*v++ - '0');
        if (length > HttpConn::kReqBufSize) return HttpConn::kReqBufSize;
      }
      while (v < eol && (*v == ' ' || *v == '\t')) ++v;
      if (v != eol) return UINT32_MAX;
    }
    p = eol + 2;
  }
  return length;
}

inline err_t httpRecvCb(void* arg, struct tcp_pcb* tpcb, struct pbuf* p, err_t err) {
  auto* c = static_cast<HttpConn*>(arg);
  if (!c || !c->active || c->pcb != tpcb) {
    if (p) pbuf_free(p);
    return ERR_OK;
  }
  if (err != ERR_OK || p == nullptr) {
    if (p) pbuf_free(p);
    if (err != ERR_OK) return closeHttpConn(c, true) ? ERR_ABRT : ERR_OK;
    // A request is dispatched on receipt of its full body, never on a short FIN.
    if (c->sending) return ERR_OK;
    if (!c->reqLen) return closeHttpConn(c, false) ? ERR_ABRT : ERR_OK;
    return jsonReply(c, "400 Bad Request", "{\"ok\":false,\"error\":\"incomplete\"}\n") ? ERR_ABRT : ERR_OK;
  }

  uint16_t len = p->tot_len;
  if (!c->sending) {
    uint16_t space = static_cast<uint16_t>(HttpConn::kReqBufSize - 1u - c->reqLen);
    uint16_t take = (len < space) ? len : space;
    if (take > 0) {
      pbuf_copy_partial(p, c->req + c->reqLen, take, 0);
      c->reqLen += take;
      c->req[c->reqLen] = '\0';
    }
    if (!c->headerDone) {
      const char* sep = strstr(c->req, "\r\n\r\n");
      if (sep) {
        c->headerDone = true;
        c->headerEnd = static_cast<uint16_t>((sep - c->req) + 4);
        c->contentLength = parseContentLength(c->req, c->headerEnd);
      }
    }
  }

  tcp_recved(tpcb, len);
  pbuf_free(p);

  if (!c->sending && c->headerDone) {
    uint32_t bodyHave = static_cast<uint32_t>(c->reqLen - c->headerEnd);
    uint32_t maxBody = static_cast<uint32_t>(HttpConn::kReqBufSize - 1u - c->headerEnd);
    if (c->contentLength == UINT32_MAX) {
      return jsonReply(c, "400 Bad Request", "{\"ok\":false,\"error\":\"bad_length\"}\n") ? ERR_ABRT : ERR_OK;
    }
    if (c->contentLength > maxBody) {
      return jsonReply(c, "413 Content Too Large", "{\"ok\":false}\n") ? ERR_ABRT : ERR_OK;
    }
    if (bodyHave >= c->contentLength) {
      c->req[c->headerEnd + c->contentLength] = '\0';
      if (handleHttpRequestInTcpip(c)) return ERR_ABRT;
    }
  } else if (!c->sending && c->reqLen == HttpConn::kReqBufSize - 1u) {
    return jsonReply(c, "431 Request Header Fields Too Large", "{\"ok\":false}\n") ? ERR_ABRT : ERR_OK;
  }
  return ERR_OK;
}

inline err_t httpSentCb(void* arg, struct tcp_pcb* tpcb, u16_t /*acked*/) {
  auto* c = static_cast<HttpConn*>(arg);
  if (!c || !c->active || c->pcb != tpcb) return ERR_OK;
  return pumpHttpTx(c) ? ERR_ABRT : ERR_OK;
}

inline void httpErrCb(void* arg, err_t /*err*/) {
  auto* c = static_cast<HttpConn*>(arg);
  if (!c) return;
  c->pcb = nullptr;
  c->active = false;
  c->sending = false;
}

inline err_t httpPollCb(void* arg, struct tcp_pcb* tpcb) {
  auto* c = static_cast<HttpConn*>(arg);
  if (!c || !c->active || c->pcb != tpcb) return ERR_OK;
  if (c->sending) {
    bool aborted = pumpHttpTx(c);
    if (!c->active) return aborted ? ERR_ABRT : ERR_OK;
  }
  if (millis() - c->createdMs > 3000u) {
    closeHttpConn(c, true);
    return ERR_ABRT;
  }
  return ERR_OK;
}

inline err_t httpAcceptCb(void* /*arg*/, struct tcp_pcb* newpcb, err_t err) {
  if (err != ERR_OK || !newpcb) return ERR_VAL;
  HttpConn* slot = nullptr;
  for (auto& conn : gHttpConns) {
    if (!conn.active) {
      slot = &conn;
      break;
    }
  }
  if (!slot) {
    tcp_abort(newpcb);
    return ERR_ABRT;
  }
  memset(slot, 0, sizeof(HttpConn));
  slot->active = true;
  slot->pcb = newpcb;
  slot->createdMs = millis();
  tcp_nagle_disable(newpcb);
  tcp_arg(newpcb, slot);
  tcp_recv(newpcb, httpRecvCb);
  tcp_sent(newpcb, httpSentCb);
  tcp_err(newpcb, httpErrCb);
  tcp_poll(newpcb, httpPollCb, 2);
  return ERR_OK;
}

inline void startHttpListenerInTcpip(void* /*arg*/) {
  if (!gListen80) {
    gListen80 = detail::createRawUsbListenerInTcpip(kStatusHttpPort, httpAcceptCb, 4);
  }
}

}  // namespace web
}  // namespace PrintBridge
