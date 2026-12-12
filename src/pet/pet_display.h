// Native ESP-IDF 5.4 SPI2 + GDMA async ST7735S 128x160 driver (v9.0).
// Native IOMUX pins (CS=10, MOSI=11, SCLK=12), direct-register IRAM DC toggle (DC=9),
// SPI2 ISR pinned to Core 1, zero Adafruit/Arduino SPI overhead.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <hal/spi_ll.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/gpio_struct.h>

// Non-COMDAT file-static IRAM callback so Xtensa ld places its literal pool in .iram1.literal.
static void IRAM_ATTR petDisplaySpiPreCb(spi_transaction_t* t) {
  if (reinterpret_cast<uintptr_t>(t->user) != 0u) {
    GPIO.out_w1ts = (1u << 9);  // PetDisplay::kPinDc
  } else {
    GPIO.out_w1tc = (1u << 9);
  }
}

class PetDisplay {
public:
  static constexpr int kPinRst = 8;
  static constexpr int kPinDc = 9;
  static constexpr int kPinCs = 10;    // SPI2 IOMUX FSPICS0
  static constexpr int kPinMosi = 11;  // SPI2 IOMUX FSPID
  static constexpr int kPinSclk = 12;  // SPI2 IOMUX FSPICLK
  static constexpr uint16_t kWidth = 128;
  static constexpr uint16_t kHeight = 160;
  static constexpr int kSpiClockHz = 40000000;  // 80MHz APB / 2, verified rock-solid on ST7735S
  static constexpr size_t kMaxTransferBytes = (SPI_LL_DMA_MAX_BIT_LEN / 8u) - 4u;
  static constexpr uint16_t kSplitRows = kHeight / 2;
  static constexpr uint8_t kWindowTransactions = 6;
  static_assert(kWidth * (kHeight - kSplitRows) * sizeof(uint16_t) <= kMaxTransferBytes);
  static_assert(kSplitRows % 2 == 0, "Stripe offsets must be word-aligned for odd widths");

  bool begin() {
    if (ready_) return true;

    gpio_config_t io{};
    io.pin_bit_mask = (1ULL << kPinDc) | (1ULL << kPinRst);
    io.mode = GPIO_MODE_OUTPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    if (!check(gpio_config(&io), 1)) return false;
    gpio_set_level(static_cast<gpio_num_t>(kPinDc), 1);
    gpio_set_level(static_cast<gpio_num_t>(kPinRst), 1);

    spi_bus_config_t buscfg{};
    buscfg.mosi_io_num = kPinMosi;
    buscfg.miso_io_num = -1;
    buscfg.sclk_io_num = kPinSclk;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.data4_io_num = -1;
    buscfg.data5_io_num = -1;
    buscfg.data6_io_num = -1;
    buscfg.data7_io_num = -1;
    buscfg.max_transfer_sz = static_cast<int>(kMaxTransferBytes);
    buscfg.flags = SPICOMMON_BUSFLAG_MASTER;
    buscfg.isr_cpu_id = ESP_INTR_CPU_AFFINITY_1;  // Keep SPI2 GDMA IRQ off Core 0
    buscfg.intr_flags = 0;  // CONFIG_SPI_MASTER_ISR_IN_IRAM is OFF in Arduino qio_opi SDK

    esp_err_t err = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (!check(err, 2)) return false;

    spi_device_interface_config_t devcfg{};
    devcfg.mode = 0;
    devcfg.clock_source = SPI_CLK_SRC_DEFAULT;
    devcfg.clock_speed_hz = kSpiClockHz;
    devcfg.spics_io_num = kPinCs;
    devcfg.flags = SPI_DEVICE_NO_DUMMY;
    devcfg.queue_size = 2 * kWindowTransactions;
    devcfg.pre_cb = petDisplaySpiPreCb;
    devcfg.post_cb = nullptr;

    if (!check(spi_bus_add_device(SPI2_HOST, &devcfg, &dev_), 3)) return false;

    hardwareReset();
    if (!initSt7735BlackTabRot0()) return false;
    ready_ = true;
    return true;
  }

  // Drain all in-flight async DMA transactions. Returns time spent waiting in microseconds.
  uint32_t waitDone() {
    if (inFlight_ == 0u || !dev_) return 0u;
    int64_t t0 = esp_timer_get_time();
    while (inFlight_ > 0u) {
      spi_transaction_t* rtrans = nullptr;
      if (!check(spi_device_get_trans_result(dev_, &rtrans, portMAX_DELAY), 4)) {
        ready_ = false;
        break;
      }
      if (rtrans == &txPool_[kWindowTransactions - 1]) completedWindows_++;
      if (rtrans == &txPool_[2 * kWindowTransactions - 1]) {
        completedWindows_++;
        completedSplits_++;
      }
      inFlight_--;
    }
    int64_t dt = esp_timer_get_time() - t0;
    return dt > 0 ? static_cast<uint32_t>(dt) : 0u;
  }

  // Queue an asynchronous GDMA pixel window transfer (big-endian RGB565 in internal DMA SRAM).
  // Serializes safely against any prior HUD/Pet transfer before queueing.
  bool pushWindowAsync(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       const uint16_t* pixelsBE, size_t byteLen,
                       uint32_t* outWaitUs = nullptr, uint32_t* outSubmitUs = nullptr) {
    if (!ready_ || !pixelsBE || w == 0u || h == 0u || byteLen == 0u) return false;
    if (x + w > kWidth || y + h > kHeight || byteLen != static_cast<size_t>(w) * h * sizeof(uint16_t)) return false;

    uint32_t wUs = waitDone();
    if (!ready_) return false;
    if (outWaitUs) *outWaitUs = wUs;

    int64_t t0 = esp_timer_get_time();
    // ESP32-S3 MS_DATA_BITLEN is 18 bits. The bus descriptor chain alone
    // cannot raise the 32 KiB transaction ceiling. Reissue CASET/RASET/RAMWR
    // for each stripe so a CS edge never depends on controller continuation.
    const bool split = byteLen > kMaxTransferBytes;
    const uint16_t firstRows = split ? kSplitRows : h;
    prepareWindow(txPool_, x, y, w, firstRows, pixelsBE);
    if (split) {
      prepareWindow(txPool_ + kWindowTransactions, x, y + firstRows, w, h - firstRows,
                    pixelsBE + static_cast<size_t>(firstRows) * w);
    }
    const uint8_t count = split ? 2u * kWindowTransactions : kWindowTransactions;
    for (uint8_t i = 0u; i < count; i++) {
      if (!check(spi_device_queue_trans(dev_, &txPool_[i], portMAX_DELAY), 10 + i)) {
        waitDone();
        return false;
      }
      inFlight_++;
    }

    if (outSubmitUs) {
      int64_t dt = esp_timer_get_time() - t0;
      *outSubmitUs = dt > 0 ? static_cast<uint32_t>(dt) : 0u;
    }
    return true;
  }

  // Synchronous full-screen clear (used only on boot/error).
  void fillScreenSync(uint16_t colorBE) {
    if (!ready_) return;
    waitDone();
    constexpr size_t kChunkLines = 16u;
    constexpr size_t kChunkPixels = kWidth * kChunkLines;
    uint16_t* buf = static_cast<uint16_t*>(
        heap_caps_aligned_alloc(32, kChunkPixels * sizeof(uint16_t),
                                MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!buf) return;
    for (size_t i = 0; i < kChunkPixels; i++) buf[i] = colorBE;
    for (uint16_t y = 0; y < kHeight; y += kChunkLines) {
      pushWindowAsync(0, y, kWidth, kChunkLines, buf, kChunkPixels * sizeof(uint16_t));
      waitDone();
    }
    heap_caps_free(buf);
  }

  bool isReady() const { return ready_; }
  uint32_t fault() const { return fault_; }
  uint32_t completedWindows() const { return completedWindows_; }
  uint32_t completedSplits() const { return completedSplits_; }

private:
  uint32_t fault_ = 0;
  bool check(esp_err_t result, uint16_t stage) {
    if (result == ESP_OK) return true;
    if (!fault_) fault_ = (static_cast<uint32_t>(stage) << 16) | (result & 0xffffu);
    return false;
  }
  spi_device_handle_t dev_ = nullptr;
  spi_transaction_t txPool_[2 * kWindowTransactions]{};  // Persistent internal-DRAM descriptors
  uint32_t completedWindows_ = 0;
  uint32_t completedSplits_ = 0;
  uint8_t inFlight_ = 0;
  bool ready_ = false;

  static void prepareWindow(spi_transaction_t* tx, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                            const uint16_t* pixels) {
    memset(tx, 0, kWindowTransactions * sizeof(*tx));
    // Short commands and coordinates live inside each queued descriptor.
    for (uint8_t i = 0; i < 5; i++) {
      tx[i].flags = SPI_TRANS_USE_TXDATA;
      tx[i].length = (i & 1u) ? 32u : 8u;
      tx[i].user = reinterpret_cast<void*>(static_cast<uintptr_t>(i & 1u));
    }
    tx[0].tx_data[0] = 0x2A;  // CASET
    tx[1].tx_data[1] = static_cast<uint8_t>(x);
    tx[1].tx_data[3] = static_cast<uint8_t>(x + w - 1u);
    tx[2].tx_data[0] = 0x2B;  // RASET
    tx[3].tx_data[1] = static_cast<uint8_t>(y);
    tx[3].tx_data[3] = static_cast<uint8_t>(y + h - 1u);
    tx[4].tx_data[0] = 0x2C;  // RAMWR
    tx[5].length = static_cast<size_t>(w) * h * 16u;
    tx[5].tx_buffer = pixels;
    tx[5].user = reinterpret_cast<void*>(1);
  }

  void hardwareReset() {
    gpio_set_level(static_cast<gpio_num_t>(kPinRst), 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(static_cast<gpio_num_t>(kPinRst), 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(static_cast<gpio_num_t>(kPinRst), 1);
    vTaskDelay(pdMS_TO_TICKS(120));
  }

  bool sendCmdSync(uint8_t cmd, const uint8_t* args = nullptr, size_t argLen = 0) {
    waitDone();
    spi_transaction_t t{};
    t.flags = SPI_TRANS_USE_TXDATA;
    t.length = 8u;
    t.tx_data[0] = cmd;
    t.user = reinterpret_cast<void*>(0);
    if (!check(spi_device_transmit(dev_, &t), 0x100u | cmd)) return false;

    if (args && argLen > 0u) {
      // The command table is in mapped flash. Long arguments need an
      // aligned DMA-capable source until the synchronous transaction returns.
      alignas(4) uint8_t data[16]{};
      if (argLen > sizeof(data)) return check(ESP_ERR_INVALID_SIZE, 0x200u | cmd);
      spi_transaction_t d{};
      d.length = argLen * 8u;
      d.user = reinterpret_cast<void*>(1);
      if (argLen <= 4u) {
        d.flags = SPI_TRANS_USE_TXDATA;
        memcpy(d.tx_data, args, argLen);
      } else {
        memcpy(data, args, argLen);
        d.tx_buffer = data;
      }
      if (!check(spi_device_transmit(dev_, &d), 0x200u | cmd)) return false;
    }
    return true;
  }

  bool runCmdTable(const uint8_t* addr) {
    constexpr uint8_t kDelayFlag = 0x80u;
    uint8_t numCommands = *addr++;
    while (numCommands--) {
      uint8_t cmd = *addr++;
      uint8_t numArgs = *addr++;
      bool hasDelay = (numArgs & kDelayFlag) != 0u;
      numArgs &= ~kDelayFlag;
      if (!sendCmdSync(cmd, numArgs ? addr : nullptr, numArgs)) return false;
      addr += numArgs;
      if (hasDelay) {
        uint16_t ms = *addr++;
        if (ms == 255u) ms = 500u;
        vTaskDelay(pdMS_TO_TICKS(ms));
      }
    }
    return true;
  }

  // Exact Adafruit_ST7735::initR(INITR_BLACKTAB) + setRotation(0) sequence.
  bool initSt7735BlackTabRot0() {
    static const uint8_t kRcmd1[] = {
      15,
      0x01, 0x80, 150,                          // SWRESET + 150ms
      0x11, 0x80, 150,                          // SLPOUT + 150ms (datasheet min 120ms)
      0xB1, 3,    0x01, 0x2C, 0x2D,             // FRMCTR1 (~80.6 Hz panel refresh)
      0xB2, 3,    0x01, 0x2C, 0x2D,             // FRMCTR2
      0xB3, 6,    0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D,  // FRMCTR3
      0xB4, 1,    0x07,                         // INVCTR
      0xC0, 3,    0xA2, 0x02, 0x84,             // PWCTR1
      0xC1, 1,    0xC5,                         // PWCTR2
      0xC2, 2,    0x0A, 0x00,                   // PWCTR3
      0xC3, 2,    0x8A, 0x2A,                   // PWCTR4
      0xC4, 2,    0x8A, 0xEE,                   // PWCTR5
      0xC5, 1,    0x0E,                         // VMCTR1
      0x20, 0,                                  // INVOFF
      0x36, 1,    0xC0,                         // MADCTL: BLACKTAB rot 0 (MX|MY|RGB)
      0x3A, 1,    0x05                          // COLMOD: 16-bit RGB565
    };
    static const uint8_t kRcmd2Red[] = {
      2,
      0x2A, 4, 0x00, 0x00, 0x00, 0x7F,          // CASET 0..127
      0x2B, 4, 0x00, 0x00, 0x00, 0x9F           // RASET 0..159
    };
    static const uint8_t kRcmd3[] = {
      4,
      0xE0, 16, 0x02, 0x1C, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2D,
                0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10,  // GMCTRP1
      0xE1, 16, 0x03, 0x1D, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D,
                0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10,  // GMCTRN1
      0x13, 0x80, 10,                           // NORON + 10ms
      0x29, 0x80, 100                           // DISPON + 100ms
    };
    const uint8_t madctl = 0xC0u;
    return runCmdTable(kRcmd1) && runCmdTable(kRcmd2Red) &&
           runCmdTable(kRcmd3) && sendCmdSync(0x36u, &madctl, 1u);
  }
};
