// CheDock (ESP32-S3): Desktop Pet + USB-NCM Print Bridge Unified Firmware.
// Core 0: TinyUSB NCM/CDC + Raw lwIP 4MB PSRAM Print Spooler + WebUI + Print-Aware Balance.
// Core 1: Zero-stall mmap LZMA1 + Native SPI2 GDMA ST7735S + 60Hz SWAR Crossfades + HUD.
// Wiring: BLK=3V3 CS=10 DC=9 RES=8 SDA=11 SCL=12 VCC=3V3 GND=GND BOOT=GPIO0.
#include <Arduino.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_psram.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdlib.h>
#include <string.h>

#include "secrets.h"
#include "src/core/event_bus.h"
#include "src/pet/pet_engine.h"
#include "src/pet/pet_balance.h"
#include "src/bridge/usb_print_bridge.h"

namespace {

struct CommandChannel {
  char buf[16];
  uint8_t len;
};

PetEngine gPetEngine;
CommandChannel gUartCmd{};
CommandChannel gUsbCmd{};
StaticSemaphore_t gLogMutexBuf{};
SemaphoreHandle_t gLogMutex = nullptr;

void logToBoth(const char* line) {
  if (!line) return;
  bool locked = gLogMutex && (xSemaphoreTake(gLogMutex, pdMS_TO_TICKS(50)) == pdTRUE);
  Serial.println(line);
  if (USBCDC* cdc = PrintBridge::usbSerial()) {
    if (PrintBridge::usbSerialConnected()) cdc->println(line);
  }
  if (locked) xSemaphoreGive(gLogMutex);
}

void printStatus(Stream& out) {
  PetBus::PetTelemetry pt{};
  PetBus::getPetTelemetry(&pt);
  PrintBridge::Snapshot bs = PrintBridge::getSnapshot();

  const char* balState = pt.balanceReady ? "ready" : (pt.balanceEnabled ? "pending" : "off");
  uint32_t freeInt = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  uint32_t freePs = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

  bool locked = gLogMutex && (xSemaphoreTake(gLogMutex, pdMS_TO_TICKS(50)) == pdTRUE);
  out.printf(
      "[status] id=%s frame=%u/%u balance=%s wifi=%d ip=%s prn=%s(%s) jobs=%lu "
      "ncm_rx=%lu/%lu ncm_tx=%lu/%lu heap=%lu psram=%lu max_render=%lu errors=%lu\n",
      pt.actionId,
      static_cast<unsigned>(pt.currentFrame + 1u),
      static_cast<unsigned>(pt.totalFrames),
      balState,
      static_cast<int>(WiFi.status()),
      WiFi.localIP().toString().c_str(),
      bs.printerIp.toString().c_str(),
      bs.printerMethod,
      static_cast<unsigned long>(bs.jobsCount),
      static_cast<unsigned long>(bs.ncmRxPkts),
      static_cast<unsigned long>(bs.ncmRxDrops),
      static_cast<unsigned long>(bs.ncmTxPkts),
      static_cast<unsigned long>(bs.ncmTxDrops),
      static_cast<unsigned long>(freeInt),
      static_cast<unsigned long>(freePs),
      static_cast<unsigned long>(pt.maxRenderMs),
      static_cast<unsigned long>(pt.decodeErrors));
  if (locked) xSemaphoreGive(gLogMutex);
}

void printPerf(Stream& out) {
  char line[320];
  gPetEngine.formatPerfLine(line, sizeof(line));
  bool locked = gLogMutex && (xSemaphoreTake(gLogMutex, pdMS_TO_TICKS(50)) == pdTRUE);
  out.println(line);
  if (locked) xSemaphoreGive(gLogMutex);
}

void handleCommandStream(Stream& stream, CommandChannel& ch) {
  while (stream.available() > 0) {
    char c = static_cast<char>(stream.read());
    if (c == '?') {
      printStatus(stream);
      ch.len = 0;
    } else if (c == 'V') {
      printPerf(stream);
      ch.len = 0;
    } else if (c == 'T') {
      PetBus::postTestStart();
      ch.len = 0;
    } else if (c == 'X') {
      PetBus::postTestCancel();
      ch.len = 0;
    } else if (c == 'R') {
      PrintBridge::requestRescan();
      stream.println("[bridge] rescan queued");
      ch.len = 0;
    } else if (c == 'C') {
      PrintBridge::requestCancel();
      stream.println("[bridge] cancel queued");
      ch.len = 0;
    } else if (c == 'D') {
      PetBus::postForceBalancePoll();
      stream.println("[balance] poll queued");
      ch.len = 0;
    } else if (c == 'B') {
      stream.println("[bridge] rebooting to ROM bootloader...");
      delay(100);
      usb_persist_restart(RESTART_BOOTLOADER);
    } else if (c == '\n' || c == '\r') {
      ch.buf[ch.len] = '\0';
      if (ch.len == 1u && ch.buf[0] == 'U') {
        if (!PrintBridge::requestUsbReconnect()) stream.println("[bridge] USB reconnect refused while busy");
      } else if (ch.len > 1u && (ch.buf[0] == 'P' || ch.buf[0] == 'F')) {
        char* end = nullptr;
        long index = strtol(ch.buf + 1, &end, 10);
        if (end && *end == '\0' && index >= 0 && index < PET_ACTION_COUNT) {
          PetBus::postAction(static_cast<uint8_t>(index), ch.buf[0] == 'F');
        }
      }
      ch.len = 0;
    } else if (ch.len + 1u < sizeof(ch.buf)) {
      ch.buf[ch.len++] = c;
    } else {
      ch.len = 0;
    }
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  gLogMutex = xSemaphoreCreateMutexStatic(&gLogMutexBuf);
  Serial.printf("\n=== CheDock v%s (PET v9.0): SPI2-GDMA + mmap-LZMA1 + 60Hz SWAR + USB-NCM Print Bridge ===\n", PrintBridge::kFirmwareVersion);

  PetBus::init();

  // 1. Initialize TinyUSB NCM + CDC FIRST on Core 0 before SPI2 / Wi-Fi.
  bool usbOk = PrintBridge::setupUsb();
  Serial.printf("[bridge] usbOk=%d psram=%lu KB heap_int=%lu B\n",
                usbOk ? 1 : 0,
                static_cast<unsigned long>(esp_psram_is_initialized() ? esp_psram_get_size() / 1024u : 0u),
                static_cast<unsigned long>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));

  // 2. Start Pet Engine on Core 1 (SPI2 GDMA ISR pinned to Core 1 + full-pack mmap).
  gPetEngine.setLogger(logToBoth);
  gPetEngine.begin(PetBalance::hasValidKey());

  // 3. Connect Wi-Fi STA (WIFI_PS_NONE for low-jitter Print Bridge) and start Bridge on Core 0.
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  if (!usbOk || !PrintBridge::begin()) {
    Serial.println("[bridge] worker could not start");
  }

  // 4. Start print-aware DeepSeek balance worker on Core 0 (lowest priority, >=10 KB stack).
  PetBalance::begin();
}

void loop() {
  handleCommandStream(Serial, gUartCmd);
  if (USBCDC* cdc = PrintBridge::usbSerial()) {
    handleCommandStream(*cdc, gUsbCmd);
  }
  vTaskDelay(pdMS_TO_TICKS(10));
}
