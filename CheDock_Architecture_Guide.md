# CheDock ESP32-S3 Architecture Guide

本文档记录 **CheDock**（Che 家族 ESP32-S3 桌面硬件伴侣与高速打印桥接底座）的双核零依赖架构、底层外设驱动、内存/分区/MMU 预算、Win11 24H2 USB-NCM 硅级不变量，以及实机验证过的 6 项核心疑难根因与护栏。

## 1. 双核隔离与零第三方库架构

**CheDock** 面向 **ESP32-S3 N16R8**（双核 240 MHz Xtensa LX7 + 16 MB QIO Flash + 8 MB OPI PSRAM），彻底去除 `Adafruit_GFX`、`Adafruit_ST7735`、`Adafruit_BusIO`、`TJpg_Decoder`、`ArduinoJson` 与 `HTTPClient`，全部基于 ESP-IDF 5.4 原生驱动与零依赖 C/C++17 实现，编译后程序体积仅 **~1.11 MB**（占位符预编译版 ~1.02 MB），严格按物理核划分实时渲染与网络 I/O：

| 核心 | 任务 / 中断 | 优先级 / 栈 | 职责 |
| :--- | :--- | :--- | :--- |
| **Core 1** | `pet_engine` + `SPI2` GDMA ISR (`ESP_INTR_CPU_AFFINITY_1`) | Prio 3 / 6 KB | `esp_partition_mmap` 零停顿读取、IRAM 寄存器常驻 LZMA1 解码、脏矩形 RGB565 拼帧、60 Hz SWAR 平滑过渡、ST7735S 异步 GDMA 推屏、独立 12px HUD 刷新、GPIO0 BOOT 按键去抖 |
| **Core 0** | Wi-Fi / lwIP `tiT` / `bridge_ctrl` / `pet_balance` | Prio 23 / 18 / 2 (6 KB) / 1 (10 KB) | `WIFI_PS_NONE` 无线收发、Raw lwIP TCP:9100 假脱机代理与 TCP:631 IPP 透传、HTTP:80 离线暗色 WebUI + REST API、NVS 打印机 IP 缓存与静默 TCP:80 探活、打印感知 DeepSeek 余额查询 |
| **USB OTG** | TinyUSB `usbd`（`EP0` + `USBCDC` + `NCM` = 5/5 IN EP） | Prio 24（SDK 默认） | Win11 24H2 零 ZLP 双缓冲 NCM 以太网（`172.31.247.1/24`）与 `COM` 调试串口；全部跨核共享原子变量、自旋锁与环索引强制常驻内部 DRAM |

## 2. 源码模块布局（`src/` & `scripts/`）

| 路径 | 职责 |
| :--- | :--- |
| `CheDock.ino` | 统一薄入口：按序完成 Core 0 `PrintBridge::setupUsb()` -> Core 1 `PetEngine::begin()` -> Wi-Fi `WIFI_PS_NONE` + `PrintBridge::begin()` -> `PetBalance::begin()`，并驱动 UART0 与 USB-CDC 双串口 CLI 路由。 |
| `src/core/event_bus.h` | `PetBus` 跨核无锁 IPC：全部队列、原子位与 `portMUX` 常驻内部 DRAM；提供 `BridgeHudStatus`（5 Hz 推送给 HUD）、`PetEvent` 队列（打印开始/完成→`happy`/错误→`alert`/WebUI 点播/测试）与 `PetTelemetry` 快照。 |
| `src/core/lzma_stream.h` | 零堆分配流式 LZMA1 解码器（`lc=3, lp=0, pb=0`, 32 KB 字典）：热路径以非 COMDAT `static IRAM_ATTR` 实现（`lzmaDecodeFastMemIram` 等，零 Flash IROM 调用），`range/code/inPos/inLen` 全寄存器常驻，搭配 1 KB 内部 DRAM 突发预取缓冲区，从 `mmapPtr_` 批量拷贝避免 MSPI0 缓存争用。 |
| `src/pet/pet_assets.h` | 由 `scripts/build_pet_assets.py` 生成的 `PETLZMA9` 30 动作 / 3600 帧索引、裁剪包围框 `(x,y,w,h)`、每动作调色板偏移与逐帧 CRC32 表。 |
| `src/pet/pet_display.h` | 原生 `driver/spi_master.h` ST7735S 异步 GDMA 驱动：直连 SPI2 原生 IOMUX 引脚（`CS=10, MOSI=11, SCLK=12`，`DC=9, RES=8`），40 MHz 时钟，IRAM `pre_cb` 寄存器直驱 DC，6 事务持久队列串行化 `petDmaBuf` 与 `hudDmaBuf` 推屏。 |
| `src/pet/pet_hud.h` | 内置 5×7 点阵字库（<400 B Flash），直绘大端 RGB565 至独立 3 KB `hudDmaBuf`（`128×12`，0.61 ms 异步 DMA）：空闲显示余额与 Wi-Fi/NCM/打印机状态徽标，打印期间切换为进度条、`%` 与 `KB/s` 速率。 |
| `src/pet/pet_render.h` | 预字节序转换 120 色调色板（`actionPaletteBE`）、IRAM 32-bit 2 像素/迭代打包裁剪 Blit、帧 1..119 脏矩形 DMA 推屏、下一帧与 GDMA 重叠预解码，以及 IRAM 32-bit SWAR 无除法 RGB565 平滑过渡（12 步 @ 60 Hz，原生小端 `transFrom/To` 混色后大端写出）。 |
| `src/pet/pet_balance.h` | Core 0 低优先级（Prio 1，10 KB 栈）余额任务：直连 `NetworkClientSecure` + 零分配 HTTP/1.1 流式解析；打印中、假脱机非空或打印结束 3 秒内自动延后（打印期 TLS 内部堆占用 = 0 B），离线局域网指数退避（`60s -> 300s -> 600s`）。 |
| `src/pet/pet_engine.h` | Core 1 状态机：启动一次 `esp_partition_mmap()` 映射整个 15.02 MB `pet_assets`（ROM `esp_rom_crc32_le` 逐帧校验），管理 30 动作洗牌轮播、12 步 60 Hz 过渡、BOOT 按键与 `[status]`/`[perf]` 遥测输出。 |
| `src/bridge/ncm_device_win11.c` | 链接期覆写 TinyUSB `ncm_device.c` 的 Win11 24H2 专用驱动：保留 `Divisor=4/Alignment=4`、4B 对齐 NTB16、`SPEED` 先于 `CONN`；双缓冲 `2×3200 B` RX 乒乓重武装 + DWC2 NAK 无损背压；双缓冲 `2×3200 B` TX 多数据报聚合（≤6 dg/NTB）+ 事件回调 + `+4 B` 短包填充彻底杜绝 ZLP 挂死。 |
| `src/bridge/bridge_spool.h` | 4 MB（`1<<22`，无 PSRAM 自动回退 32 KB）PSRAM 无锁 SPSC 假脱机环 + 8 任务边界队列（`endSeq`），所有头尾索引与状态常驻内部 DRAM，支持边收边发与 200 KB 高/低水位窗口流控。 |
| `src/bridge/bridge_net.h` | USB-NCM `esp_netif` + DHCP（无默认网关，隔离校园网/Tailscale）、24 槽 PSRAM 零 `malloc` RX Slab 池、Raw lwIP TCP:9100/631 代理（外部调用经 `tcpip_callback()` 串行进 `tiT`）、`tcp_recved()` 扣留无停顿背压、NVS 秒连缓存（仅变更且非打印期写入）、6 路 `tcp_abort()` 零 `TIME_WAIT` 扫描与静默 TCP:80 探活。 |
| `src/bridge/bridge_web.h` | 3 槽 Raw lwIP HTTP:80 服务：内容协商离线暗色 HTML 仪表盘 + JSON 全量遥测；写接口（`/api/cancel`、`/api/printer`、`/api/pet`、`/api/reboot`）强制 `POST`（`GET` 返回 `405`），支持 `persist:false` 临时目标用于免纸 SHA-256 压测。 |
| `src/bridge/usb_print_bridge.h` | 对外统一门面（`setupUsb`/`begin`/`usbSerial`/`usbSerialConnected`/`requestRescan`/`requestCancel`/`getSnapshot`/`isBusy`）与 5 Hz HUD 遥测发布。 |
| `scripts/` | `build_pet_assets.py`（Lanczos-3 + 边缘锐化 + K-means 120 色调色板 + LZMA1 打包）、`verify_device.ps1`（30 动作 3600 帧实机校验）、`bench_bridge.ps1`（免纸 SHA-256 吞吐/背压/并发压测）、`setup_windows_printer_port.ps1`（Windows TCP/IP 9100 端口助手）、`package_project.py`（零凭据离线归档）。 |

## 3. 硬件引脚、Flash 分区与内存/MMU 预算

- **零冲突引脚规划**：ST7735S `CS=10, MOSI=11, SCLK=12`（SPI2 原生 IOMUX，占 1/5 对 AHB GDMA 通道）、`DC=9, RES=8, BLK=3V3`；`BOOT=GPIO0`；USB-OTG `GPIO19/20`；UART0 `GPIO43/44`；Octal PSRAM + QIO Flash MSPI `GPIO26–37`。
- **16 MB Flash 分区（`partitions.csv`）**：
  - `app0`：`0x10000`, `0x180000`（1.50 MiB，实测完整固件 `1,163,006 B` = 73%，余 `409.8 KB`；占位符预编译版 `1,064,978 B` = 67%）
  - `pet_assets`：`0x190000`, `0xE60000`（14.375 MiB，实装 `PETLZMA9` 30 动作 3600 帧 `15,021,789 B`，余 `51,491 B`）
  - `coredump`：`0xFF0000`, `0x10000`（64 KB）
- **MMU 页表（512 × 64 KB = 32 MB）**：8 MB PSRAM（128 页）+ 1.5 MB App（24 页）+ 15.02 MB `pet_assets` mmap（230 页）= **`382 / 512` 页**（余 130 页 / 8.1 MB）。
- **8 MB Octal PSRAM**：4 MB 打印假脱机环（`4,096 KB`）+ 24 槽 NCM RX Slab（`36 KB`）+ 过渡双帧缓冲（`74 KB`）= **`4.2 MB` 占用**，余 **~3.8 MB** 供 Wi-Fi/lwIP 动态缓冲。
- **内部 DMA SRAM**：静态占用 `155.9 KB`（47%）；联网及满载打印后实测稳态空闲 **`80,496 B`**（`heap_min = 80,072 B`），压测 + 5 分钟 3600 帧烤机 **`0 B` 泄漏**。

## 4. 关键硅级与 OS 底层不变量（切勿回退）

1. **`epNotif wMaxPacketSize = 64`（防 `ESP_RST_INT_WDT`）**：Arduino-ESP32 `libarduino_tinyusb.a(dcd_dwc2.c)` 中 `dfifo_alloc()` 按端点号写入 `DIEPTXF[epnum-1]`，而 `edpt_activate()` 按顺序分配 `TXFNUM`，导致 NCM Bulk IN（`0x81`）实际借用 `epNotif`（`0x83`）对应的 `DIEPTXF[2]`。若设为 16 B（FIFO 仅 32 B < 64 B MPS），首包 Bulk IN 即触发 `dcd_int_handler` 死循环看门狗复位；保持 `64`（128 B FIFO）总 FIFO 仅用 `194 / 256 words`，留 62 words 裕量。
2. **零 ZLP `+4 B` 短包填充（防 Win11 全双工 `ep_in` 挂死）**：`ncm_device_win11.c` 将 TX NTB 组装上限设为 `dwNtbInMaxSize - 4`（3196 B），提交前若 `wBlockLength % 64 == 0` 则追加 4 字节零填充并更新 `wBlockLength`，保证所有 Bulk IN 以短包自然收尾，永不发送 ZLP 或满额 3200 B。
3. **`esp_partition_mmap` + IRAM 寄存器常驻 LZMA1（防 MSPI0 争用）**：SDK 中 `CONFIG_SPI_FLASH_AUTO_SUSPEND` 关闭，严禁在运行期用 `esp_partition_read()` 读帧（会关中断停缓存打断 USB/Wi-Fi ISR）；热路径放非 COMDAT `static IRAM_ATTR` 配合 1 KB DRAM 突发预取，并发满载打印时单帧峰值从 `26 ms` 压降至 **`14 ms`**。
4. **Raw lwIP 线程安全与无停顿背压**：`CONFIG_LWIP_CHECK_THREAD_SAFETY=y` 开启，所有非 `tiT` 线程的 Raw lwIP 操作必须走 `tcpip_callback()`；假脱机环超 95% 水位时采用扣留 `tcp_recved()` 并在排空低于 90% 时由 `prn_sent_cb` 立刻补发（<50 µs），禁止在 `pc_recv_cb` 返回 `ERR_MEM`（会触发 500 ms `tcp_poll` 卡顿）。
5. **内部 DRAM 原子变量与单发 RX 重武装**：受 `CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND` 约束，所有原子标志、`portMUX` 与假脱机索引必须位于内部 DRAM；`usbd_defer_func(rearm_rx)` 经单发原子位 `rx_resume_queued` 门控，防止连续归还 24 个 Slab 撑爆 TinyUSB 16 槽任务队列。
6. **可靠 USB-CDC 日志与防误触 Bootloader**：绕过 Arduino `USBCDC::operator bool()` 受 `lineState` 污染的 50% 丢日志缺陷，统一用 `tud_cdc_n_connected(0)`；调用 `gUsbCdc->enableReboot(false)` 禁用脆弱的 4 步 DTR/RTS 复位机（避免切换串口终端误重启），同时经 `ARDUINO_USB_CDC_LINE_CODING_EVENT` 显式保留 1200 波特率下载触发，辅以串口 `B` 与 `POST /api/reboot?mode=bootloader`。
