// TinyUSB CDC + NCM and the ESP-IDF network adapter.
// Keep C callbacks and device-owned storage in one translation unit.
#include "bridge_state.h"
#include "class/net/net_device.h"
#include "dhcpserver/dhcpserver.h"
#include "esp_mac.h"

// Device-side MAC for TinyUSB NCM & esp_netif; host-side MAC flips LSB so they never collide.
extern "C" {
uint8_t tud_network_mac_address[6] = {0x02, 0x54, 0x50, 0x10, 0x20, 0x00};
}

namespace PrintBridge::detail {

constexpr uint8_t kRxSlabCount = 24;                 // 24 x 1536B = 36 KB PSRAM (< TCPIP_MBOX_SIZE=32, saves 18.4 KB internal SRAM).
constexpr uint8_t kRxSlabFallbackCount = 8;
constexpr uint16_t kRxSlabStride = 1536;             // >= CFG_TUD_NET_MTU (1514), 32B aligned.

static portMUX_TYPE gRxSlabMux = portMUX_INITIALIZER_UNLOCKED;
static char gHostMacHex[13] = "025450102001";
static esp_netif_t* gNcmNetif = nullptr;
static esp_netif_driver_base_t gNcmDriverBase{};

static StaticSemaphore_t gTxMutexBuf{};
static SemaphoreHandle_t gNcmTxMutex = nullptr;
static StaticSemaphore_t gTxSpaceSemBuf{};
static SemaphoreHandle_t gNcmTxSpaceSem = nullptr;

static uint8_t* gRxSlabMem = nullptr;
static uint8_t gRxSlabActiveCount = 0;
static uint8_t gRxSlabFreeStack[kRxSlabCount]{};
static uint8_t gRxSlabFreeTop = 0;
static bool gRxWantResume = false;

// Zero-malloc PSRAM RX Ethernet slab pool (8-slot internal DRAM fallback if PSRAM absent).
// Safe in PSRAM: only CPU memcpy/lwIP tiT reads these slabs (USB DWC2 & Wi-Fi DMA never touch them).
static bool initRxSlabPool() {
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

static uint8_t* allocRxSlab() {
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

static void freeRxSlab(void* buffer) {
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
static esp_err_t ncmTransmit(void* /*h*/, void* buffer, size_t len) {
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

static esp_err_t ncmTransmitWrap(void* h, void* buffer, size_t len, void* /*netstack_buf*/) {
  return ncmTransmit(h, buffer, len);
}

static void ncmFreeRx(void* /*h*/, void* buffer) {
  freeRxSlab(buffer);
}

static esp_err_t ncmPostAttach(esp_netif_t* netif, esp_netif_iodriver_handle h) {
  esp_netif_driver_ifconfig_t driverCfg{};
  driverCfg.handle = h;
  driverCfg.transmit = ncmTransmit;
  driverCfg.transmit_wrap = ncmTransmitWrap;
  driverCfg.driver_free_rx_buffer = ncmFreeRx;
  return esp_netif_set_driver_config(netif, &driverCfg);
}

static uint16_t loadNcmDescriptor(uint8_t* dst, uint8_t* itf) {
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

static bool initNcmNetif() {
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
// USB Composite Initialization (CDC + NCM)
// =========================================================================
// Preserve 1200-baud touch bootloader recovery while disabling Arduino USBCDC's fragile
// 4-step DTR/RTS state machine that reboots when switching between RTS=1 and RTS=0 clients.
static void onCdcLineCoding(void* /*arg*/, esp_event_base_t /*base*/, int32_t /*id*/, void* evData) {
  auto* d = static_cast<arduino_usb_cdc_event_data_t*>(evData);
  if (d && d->line_coding.bit_rate == 1200u) {
    usb_persist_restart(RESTART_BOOTLOADER);
  }
}

static bool setupUsbImpl() {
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

}  // namespace PrintBridge::detail

namespace PrintBridge {

bool setupUsb() {
  PetBus::init();
  return detail::setupUsbImpl();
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
