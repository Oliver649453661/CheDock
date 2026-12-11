<h1 align="center">CheDock</h1>

<p align="center">
  <strong>纯原生 ESP32-S3 桌面硬件伴侣与高速 USB-NCM 打印桥接底座</strong><br/>
  集高清 30 动作鲸鱼娘桌宠（SPI2 异步 GDMA · 60 Hz 过渡 · DeepSeek 余额）· 922 KB/s 4 MB PSRAM 假脱机打印桥接 · 离线暗色 Web 控制台于一体<br/>
  <strong>零第三方 Arduino 库依赖 · 双核硬隔离（Core 0 网络 / Core 1 渲染）· 满载并发打印 0 掉帧 / 0 丢包</strong>
</p>

<p align="center">
  <a href="./LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue?style=flat-square" alt="MIT License" /></a>
  <img src="https://img.shields.io/badge/MCU-ESP32--S3%20N16R8-111827?style=flat-square" alt="ESP32-S3 N16R8" />
  <img src="https://img.shields.io/badge/display-ST7735S%20128x160%20DMA-4b5563?style=flat-square" alt="ST7735S DMA" />
  <img src="https://img.shields.io/badge/bridge-USB--NCM%20922%20KB%2Fs-059669?style=flat-square" alt="USB-NCM 922 KB/s" />
</p>

---

**CheDock** 是 **Che 家族**（与 [CheCode](https://github.com/Oliver649453661/checode)、[CheCore](https://github.com/Oliver649453661/CheCore) 同源）的嵌入式桌面硬件底座，由原 `deepseek_in_esp32s3` 演进并彻底重构为纯原生 ESP-IDF 5.4 / C++17 双核驱动架构：

- **高清无振铃桌宠引擎（Core 1 独占）**：彻底弃用有损 JPEG 4:2:0，采用源分辨率合成 + 浮点 Lanczos-3 缩放 + 边缘锐化 + 每动作 120 色感知加权 K-means RGB565 调色板与连续 32 KB 字典 LZMA1 编码（`PETLZMA9`，30 动作 / 3600 帧免 SD 卡直存板载 Flash，平均 **37.14 dB PSNR**）。启动一次 `esp_partition_mmap` 全量映射，热路径寄存器常驻 IRAM 解码并由原生 SPI2 异步 GDMA（40 MHz）推屏，搭配 **60 Hz 12 步 32-bit SWAR 平滑过渡**与独立 12 px 顶部 DMA HUD。
- **满血 USB-NCM 打印桥接与 4 MB 假脱机（Core 0 独占）**：单根 USB-C 线在 Windows 11 24H2 上免驱枚举为高速 NCM 网卡（`172.31.247.1/24`，**零默认网关**，完全不干扰校园网 / FlClash / Tailscale 路由）+ 调试串口；自研零 ZLP 双缓冲 TinyUSB NCM 驱动 + Raw lwIP 回调直写 **4 MB PSRAM 无锁假脱机环**，实现 **922 KB/s** 入队（2 MB 任务 2.29 秒释放 Windows 打印队列，后台边收边发直推局域网打印机），支持双向 PJL 回传、多任务边界、TCP:631 IPP 透传、NVS 20 ms 秒连与静默 TCP:80 探活。
- **双功能无感协同与内置离线 Web 控制台**：浏览器打开 `http://172.31.247.1/` 即可查看暗色实时仪表盘并控制桌宠/打印任务；打印期间顶部 HUD 自动切换为实时进度条与 `KB/s` 速率，后台 DeepSeek 余额查询自动避让（打印期 TLS 内存 0 占用），打印完成自动触发 `happy` 动作、异常触发 `alert`。
- **零第三方 Arduino 库依赖**：移除 `Adafruit_GFX`、`Adafruit_ST7735`、`Adafruit_BusIO`、`TJpg_Decoder`、`ArduinoJson` 与 `HTTPClient`，仅需 `esp32:esp32` 支持包即可编译。

![30 个动作的屏幕布局预览](docs/images/action-contact-sheet.png)

> 许可说明：程序代码采用 [MIT License](LICENSE)；`assets/`、`legacy/`、`docs/images/` 中的角色美术与动画素材遵循 **CC BY-NC-SA 4.0**（署名 · 非商业 · 相同方式共享），完整署名与来源见 [ASSET_LICENSE.txt](ASSET_LICENSE.txt)。

## 实机性能与可靠性基准（ESP32-S3 N16R8 · Win11 24H2）

以下数据均在实机（`ST7735S 128×160` + `HP LaserJet Pro MFP M226dw` + Win11 24H2）通过 [scripts/verify_device.ps1](scripts/verify_device.ps1) 与免纸压测 [scripts/bench_bridge.ps1](scripts/bench_bridge.ps1) 实测记录，原始报告见 [device-validation-v9_0.json](docs/validation/device-validation-v9_0.json) 与 [bridge-benchmark-v9_0.json](docs/validation/bridge-benchmark-v9_0.json)：

| 维度 | 实测指标（CheDock v1.0 / 引擎 v9.0） |
| :--- | :--- |
| **桌宠画质（相对 RGB565 真值）** | 平均 **37.14 dB PSNR**，前景平均误差 **3.13**（较旧版 JPEG Q65 4:2:0 提升 **+11.02 dB**，0 振铃/块效应） |
| **桌宠帧渲染（空载 & 满载并发打印）** | 3600 帧实测峰值 **`14 ms`**（典型 `9–12 ms`，`dma_wait = 0 us`）；6 MB 并发打印期间保持 **`14 ms`、0 掉帧、0 错误** |
| **动作过渡 & 全量烤机** | **12 步 @ 60 Hz SWAR**（`184–185 ms`，单步 `3–4 ms`）；30/30 动作、3600/3600 帧、每段精确 `10,040 ms`（0 ms 漂移） |
| **USB-NCM 吞吐 & 4 MB 假脱机** | 2 MB 入队 **`922.06 KB/s`**（PC 队列 **`2.29 s`** 释放），后台推送 **`927.49 KB/s`**，SHA-256 逐字节一致，**NCM 丢包 `(0, 0)`** |
| **6 MB 超容背压 & 并发 WebUI** | `spool_peak = 3.99 MB` 无损窗口流控（SHA-256 一致、0 丢包）；5 Hz Web/JSON 并发 **`avg 25.0 ms / p95 40.7 ms`**（131 次 0 错误） |
| **多任务 / PJL / 取消 / 秒连** | 双任务 EOF 边界与 44 B PJL 回传精确；`POST /api/cancel` **`17 ms`** 清空 969 KB 并恢复；NVS 缓存恢复打印机 **`20 ms`** |
| **Flash / 内部 SRAM / 堆稳定度** | 程序 `1,163 KB / 1,536 KB`（73%）；稳态内部空闲 SRAM **`80,496 B`**（最低 `80,072 B`），压测 + 5 分钟烤机 **`0 B` 漂移** |

## 硬件与接线

| 部件 | 已验证配置 |
| :--- | :--- |
| 主控 | ESP32-S3 DevKitC-1 兼容板（N16R8：16 MB QIO Flash + 8 MB OPI PSRAM） |
| 屏幕 | 1.8 寸 ST7735S（128×160，3.3V，SPI2 原生 IOMUX 引脚） |
| 通信与供电 | 原生 USB-OTG（复合 USB-NCM 网卡 + CDC 串口），或 CH340 UART0 |
| 按键 | 板载 BOOT（GPIO0）：短按预约 `happy`，长按 ≥1s 预约 `lion` |

| ST7735S 引脚 | BLK | CS | DC | RES | SDA (MOSI) | SCL (SCK) | VCC | GND |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **ESP32-S3** | 3V3 | GPIO10 | GPIO9 | GPIO8 | GPIO11 | GPIO12 | 3V3 | GND |

## 快速开始

### 1. 免编译直接烧录（无需装 Arduino 环境）

仓库内置已通过 0 凭据扫描的预编译固件与 15.02 MB 动画包（详见 [prebuilt/README.md](prebuilt/README.md)）：

```powershell
python -m pip install esptool
cd prebuilt
.\flash.ps1 -Port COM6
```

> 预编译版使用占位凭据编译，**30 个高清动画、60 Hz 过渡、BOOT 互动、USB-NCM 网卡与 WebUI 均可直接体验**；Wi-Fi 打印机转发与 DeepSeek 余额需填写本地 `secrets.h` 从源码编译。

### 2. 从源码编译与烧录（无需安装任何第三方 Arduino 库）

仅需 Arduino CLI（已验证 `1.5.1`）与 `esp32:esp32` 支持包（已验证 `3.2.1-cn`）：

```powershell
# 1. 创建本地凭据配置（secrets.h 已被 .gitignore 严格排除）
Copy-Item .\secrets.example.h .\secrets.h   # 填入 Wi-Fi SSID/密码 与可选 DeepSeek API Key

# 2. 首次全量烧录（固件 + 分区表 + 15 MB 动画包）
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Upload -Port COM6

# 3. 后续仅更新固件（保留 Flash 0x190000 动画包，约 8 秒完成）
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Upload -FirmwareOnly -Port COM6
```

固定编译目标（由 `build.ps1` 自动应用并自动探测 `.arduinoIDE/arduino-cli.yaml`）：

```text
esp32:esp32:esp32s3:FlashSize=16M,FlashMode=qio,PSRAM=opi,PartitionScheme=custom,USBMode=default,CDCOnBoot=default
upload.maximum_size=1572864
```

### 3. Windows 打印机端口配置（可选）

烧录后设备自动枚举为 `172.31.247.1/24` USB-NCM 网卡（无默认网关，不影响校园网/代理/Tailscale），可一键将 Windows 打印机指向 `172.31.247.1:9100`：

```powershell
# 仅检查桥接在线与端口状态
powershell -ExecutionPolicy Bypass -File .\scripts\setup_windows_printer_port.ps1 -CheckOnly

# 绑定指定 Windows 打印机到 172.31.247.1:9100
powershell -ExecutionPolicy Bypass -File .\scripts\setup_windows_printer_port.ps1 -PrinterName "NPIA9DF0F (HP LaserJet Pro MFP M226dw)"
```

## Web 控制台、REST API 与双串口 CLI

- **Web 控制台**：浏览器访问 `http://172.31.247.1/`（离线暗色单页，实时刷新网络、打印机、4 MB 假脱机水位与桌宠状态）。
- **HTTP API（`http://172.31.247.1`）**：
  - `GET /status` / `GET /api/status`（或非 HTML `GET /`）：全量 JSON 遥测
  - `GET /rescan` / `POST /api/rescan`：清除临时覆盖并重新发现打印机
  - `POST /api/cancel`：立刻中止并清空当前/排队打印任务（`GET` 返回 `405`）
  - `POST /api/printer`（`?ip=x.x.x.x&port=9100&persist=0|1` 或 JSON，支持 `ip=auto`）：设置持久化或临时测试目标
  - `POST /api/pet`（`?action=0..29&immediate=0|1` 或 `?cmd=test|cancel|balance`）：触发桌宠动作/测试/查余额
  - `POST /api/reboot`（`?mode=normal|bootloader`）：软件重启或进入 ROM Bootloader
- **双串口 CLI（`115200`，UART0 与 USB-CDC 同步镜像）**：
  - `?` 查询状态，`V`（或 `?V`）输出微秒级渲染/DMA/内存性能明细
  - `P0`…`P29` 播完后切换动作，`F0`…`F29` 立即切换动作，`T` 启动 30 动作全量校验，`X` 取消测试
  - `R` 重扫打印机，`C` 取消打印任务，`D` 手动触发余额查询，`B` 重启进入 ROM Bootloader（同时保留 1200 波特率下载触发）

## 仓库目录结构

```text
CheDock/
├── CheDock.ino                          # 双核统一入口与双串口 CLI 路由
├── CheDock_Architecture_Guide.md        # 底层驱动、内存/MMU 预算与硅级不变量文档
├── build.ps1                            # 编译 / -FirmwareOnly 极速烧录 / 全量烧录
├── partitions.csv                       # 16 MB Flash 分区表（1.5 MB app + 14.375 MB 动画）
├── actions.json                         # 30 动作清单与上游 Git blob SHA
├── secrets.example.h                    # 本地配置模板（secrets.h 严格 gitignore）
├── src/
│   ├── core/                            # event_bus.h（跨核 IPC）、lzma_stream.h（IRAM LZMA1）
│   ├── pet/                             # pet_display/hud/render/balance/engine/assets.h
│   └── bridge/                          # ncm_device_win11.c、bridge_spool/net/web.h、usb_print_bridge.h
├── scripts/                             # 素材打包、实机回归、免纸压测、Windows 端口助手、离线打包
├── generated/                           # 现成 PETLZMA9 动画包（clone 后可直接烧录）
├── prebuilt/                            # 0 凭据免编译固件 + flash.ps1
├── docs/                                # 预览总图与实机验证/压测 JSON 记录
└── legacy/rgb565/                       # 历史五动作 RGB565 归档
```

## 素材重建、实机校验与离线打包

```powershell
# 1. 重建 30 动作 PETLZMA9 动画包（仅修改素材/缩放参数时需要，需 Pillow / imageio-ffmpeg / numpy）
python -X utf8 .\scripts\build_pet_assets.py

# 2. 30 动作 / 3600 帧实机回归验证（离线局域网可加 -AllowOfflineBalance）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify_device.ps1 -AllowOfflineBalance

# 3. 免纸端到端打印桥接 + 并发桌宠压测（SHA-256 逐字节校验，不消耗真实纸张）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench_bridge.ps1

# 4. 生成不含私密凭据的本地离线归档包
python -X utf8 .\scripts\package_project.py --output ..\CheDock-v1.0.zip
```

## 架构文档、素材署名与许可

- 详细硬件协议、双核内存/MMU 预算、SPI2 GDMA / IRAM LZMA1 / Win11 24H2 NCM 驱动不变量与实机排障记录见 [CheDock_Architecture_Guide.md](CheDock_Architecture_Guide.md)。
- 30 个动作素材来自 [PC2005-cloud/dsh-pet](https://github.com/PC2005-cloud/dsh-pet)，角色原型“溟月”来自 B 站 **@上善无形**，DeepSeek 女仆鲸鱼娘设计来自 **@ZipZipPipe**，素材许可详见 [ASSET_LICENSE.txt](ASSET_LICENSE.txt)。
- 程序代码基于 [MIT License](LICENSE) 开源。
