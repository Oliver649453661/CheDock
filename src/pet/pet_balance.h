// Print-aware, zero-ArduinoJson DeepSeek HTTPS balance worker (v9.0).
// Pinned to Core 0 at lowest priority (1), >=10 KB stack for mbedTLS, immediate TLS teardown
// (0 B mbedTLS SRAM held while printing), exponential offline backoff for lab LAN Wi-Fi.
#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../core/event_bus.h"
#include "../../secrets.h"

#ifndef PET_ENABLE_BALANCE_POLL
#define PET_ENABLE_BALANCE_POLL 1
#endif

namespace PetBalance {

constexpr uint32_t kNormalIntervalMs = 60000u;
constexpr uint32_t kOfflineBackoff1Ms = 300000u;  // 5 min after repeated offline failures
constexpr uint32_t kOfflineBackoff2Ms = 600000u;  // 10 min steady-state offline backoff
constexpr uint32_t kPostPrintGuardMs = 3000u;     // Defer TLS while printing or <3s post-print
constexpr size_t kMinInternalHeapForTls = 52000u;
constexpr uint32_t kTaskStackBytes = 10240u;      // >= 10 KB required for mbedTLS handshake

inline bool hasValidKey() {
#if !PET_ENABLE_BALANCE_POLL
  return false;
#else
  const char* k = DEEPSEEK_KEY;
  if (!k || k[0] == '\0') return false;
  if (strcmp(k, "YOUR_DEEPSEEK_API_KEY") == 0) return false;
  return true;
#endif
}

// Zero-allocation parser for `"total_balance": "123.45"` or `"total_balance": 123.45`.
inline bool parseTotalBalance(const char* body, float* outVal) {
  if (!body || !outVal) return false;
  const char* p = strstr(body, "\"total_balance\"");
  if (!p) return false;
  p += 15;
  while (*p == ' ' || *p == '\t' || *p == ':' || *p == '"') p++;
  if (*p == '\0') return false;
  char* end = nullptr;
  float v = strtof(p, &end);
  if (end == p || !isfinite(v) || v < 0.0f) return false;
  *outVal = v;
  return true;
}

namespace detail {
extern const uint8_t kCaStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t kCaEnd[] asm("_binary_x509_crt_bundle_end");
inline std::atomic<const char*> gPollState{"off"};
inline bool gEnabled = false;
inline uint8_t gConsecFails = 0;

inline bool fetchOnce(float* outBalance, int* outHttpCode) {
  *outHttpCode = 0;
  if (WiFi.status() != WL_CONNECTED) return false;
  if (PetBus::isBridgePrintingBusy(millis(), kPostPrintGuardMs)) return false;

  // Guard internal DRAM so mbedTLS (~36-45 KB) never starves Wi-Fi/TinyUSB.
  // mbedTLS allocates two separate 16 KiB records, not one 52 KiB block.
  constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  if (heap_caps_get_free_size(caps) < kMinInternalHeapForTls ||
      heap_caps_get_largest_free_block(caps) < 18000u) {
    *outHttpCode = -4;
    return false;
  }

  WiFiClientSecure client;
  client.setCACertBundle(kCaStart, static_cast<size_t>(kCaEnd - kCaStart));
  client.setHandshakeTimeout(5);
  client.setTimeout(5000);

  if (!client.connect("api.deepseek.com", 443, 5000)) {
    *outHttpCode = -1;
    client.stop();
    return false;
  }

  // Abort cleanly before HTTP write if a print job just began during handshake.
  if (PetBus::isBridgePrintingBusy(millis(), 500)) {
    client.stop();
    *outHttpCode = -2;
    return false;
  }

  char req[256];
  int reqLen = snprintf(
      req, sizeof(req),
      "GET /user/balance HTTP/1.1\r\n"
      "Host: api.deepseek.com\r\n"
      "Authorization: Bearer %s\r\n"
      "Accept: application/json\r\n"
      "Connection: close\r\n\r\n",
      DEEPSEEK_KEY);
  if (reqLen <= 0 || reqLen >= static_cast<int>(sizeof(req))) {
    client.stop();
    return false;
  }
  if (client.write(reinterpret_cast<const uint8_t*>(req), static_cast<size_t>(reqLen)) !=
      static_cast<size_t>(reqLen)) {
    client.stop();
    *outHttpCode = -3;
    return false;
  }

  // Read HTTP status line.
  char line[128];
  size_t n = client.readBytesUntil('\n', line, sizeof(line) - 1);
  line[n] = '\0';
  int httpCode = 0;
  const char* sp = strchr(line, ' ');
  if (sp) httpCode = atoi(sp + 1);
  *outHttpCode = httpCode;

  // Skip headers until blank line.
  uint32_t startMs = millis();
  while (client.connected() && static_cast<uint32_t>(millis() - startMs) < 5000u) {
    size_t hlen = client.readBytesUntil('\n', line, sizeof(line) - 1);
    line[hlen] = '\0';
    if (hlen == 0u || (hlen == 1u && line[0] == '\r')) break;
  }

  if (httpCode != 200) {
    client.stop();
    return false;
  }

  char body[1024];
  size_t total = 0;
  while ((client.connected() || client.available() > 0) &&
         total + 1u < sizeof(body) &&
         static_cast<uint32_t>(millis() - startMs) < 5000u) {
    if (PetBus::isBridgePrintingBusy(millis(), kPostPrintGuardMs)) {
      client.stop();
      *outHttpCode = -2;
      return false;
    }
    int avail = client.available();
    if (avail > 0) {
      size_t want = sizeof(body) - 1u - total;
      if (static_cast<size_t>(avail) < want) want = static_cast<size_t>(avail);
      int got = client.read(reinterpret_cast<uint8_t*>(body + total), want);
      if (got > 0) total += static_cast<size_t>(got);
    } else {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  body[total] = '\0';
  client.stop();  // Immediately free all ~36 KB internal mbedTLS SRAM.

  return parseTotalBalance(body, outBalance);
}

inline void workerTask(void*) {
  // Wait briefly for initial Wi-Fi association without hammering offline routers.
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) {
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250)) > 0) break;
  }

  while (true) {
    // Defer polling completely while Print Bridge is active or draining spooler.
    while (PetBus::isBridgePrintingBusy(millis(), kPostPrintGuardMs)) {
      gPollState.store("deferred");
      vTaskDelay(pdMS_TO_TICKS(1000));
    }

    uint32_t nextWaitMs = kNormalIntervalMs;
    if (WiFi.status() == WL_CONNECTED) {
      float nextVal = -1.0f;
      int code = 0;
      gPollState.store("polling");
      if (fetchOnce(&nextVal, &code)) {
        gPollState.store("ready");
        gConsecFails = 0;
        PetBus::postBalance(nextVal);
        nextWaitMs = kNormalIntervalMs;
      } else if (code == -2) {
        gPollState.store("deferred");
        // Deferred because print job started mid-handshake; retry soon after print ends.
        nextWaitMs = 5000u;
      } else {
        gPollState.store(code == -4 ? "low_heap" : code == -1 ? "connect_failed" :
                         code == 401 || code == 403 ? "auth_failed" :
                         code == 200 ? "invalid_response" : "http_error");
        if (gConsecFails < 255u) gConsecFails++;
        if (gConsecFails >= 3u) nextWaitMs = kOfflineBackoff2Ms;
        else if (gConsecFails >= 2u) nextWaitMs = kOfflineBackoff1Ms;
        else nextWaitMs = kNormalIntervalMs;
      }
    } else {
      gPollState.store("offline");
      nextWaitMs = 15000u;
    }

    // Sleep until interval expires OR user triggers instant refresh (`D` / WebUI).
    uint32_t woken = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(nextWaitMs));
    if (woken > 0u) {
      gConsecFails = 0;
    }
  }
}
}  // namespace detail

inline const char* pollState() { return detail::gPollState.load(); }

inline bool isEnabled() { return detail::gEnabled; }

inline bool begin() {
  detail::gEnabled = hasValidKey();
  if (!detail::gEnabled) return false;
  detail::gPollState.store("waiting");
  TaskHandle_t handle = nullptr;
  BaseType_t ok = xTaskCreatePinnedToCore(
      detail::workerTask, "pet_balance", kTaskStackBytes, nullptr, 1, &handle, 0);
  if (ok == pdPASS && handle) {
    PetBus::registerBalanceTask(handle);
    return true;
  }
  detail::gEnabled = false;
  detail::gPollState.store("task_failed");
  return false;
}

}  // namespace PetBalance
