<h1 align="center">CheDock</h1>

<p align="center">
  <strong>ESP32-S3 桌宠与 USB 打印桥 · v1.0.1</strong><br/>
  ST7735S 128 × 160 · 30 个动作 · USB-NCM + CDC · 4 MiB PSRAM 打印缓冲
</p>

CheDock 用一根原生 USB 线接入电脑，通过板载 Wi-Fi 转发打印数据。Windows 可继续使用已有的 HP PCL 6 驱动，在打印时选择单独的 CheDock 队列。控制台位于 [172.31.247.1](http://172.31.247.1/)，无需外部站点。板子不提供默认网关。

- **屏幕**　SPI2 在 40 MHz 下用 GDMA 发送像素。超过单次传输上限的画面按行拆成两个独立窗口。30 个动作中有 13 个需要拆分常规帧，所有全屏过渡都需要拆分。空闲 HUD 只在内容发生变化时更新。
- **打印**　RAW 9100 接收首个数据字节后才创建任务。每份任务有独立边界和回包归属。IPP 631 双向转发与 RAW 状态回包均在下游有空间时继续，支持客户端结束发送后继续接收响应。
- **诊断**　控制台显示固件构建、打印状态、显示错误与余额查询状态。USB 发送持续卡住时，板子可单独重连 USB。重连会中断 CDC 和当前网络连接，未接收完整的任务需要核对后再提交。
- **素材**　桌宠使用 `PETLZMA9`、每动作 120 色 RGB565 调色板与 32 KiB 字典，启动时映射 Flash。Core 1 负责播放，Core 0 处理网络和打印。无需额外 Arduino 库。

![30 个动作的屏幕布局预览](docs/images/action-contact-sheet.png)

> 许可说明：程序代码采用 [MIT License](LICENSE)；`assets/`、`docs/images/` 中的角色美术与动画素材遵循 **CC BY-NC-SA 4.0**（署名 · 非商业 · 相同方式共享），完整署名与来源见 [ASSET_LICENSE.txt](ASSET_LICENSE.txt)。

## 实机验证

2026-12-12 使用源码整理前的本机构建 `837d65a5f450` 在 ESP32-S3 N16R8、ST7735S、Windows 11 26H2 和 HP LaserJet Pro MFP M226dw 环境下验证。传输基准将数据送回电脑上的模拟打印机，真实 HP 仅接受状态查询。这里的吞吐是 USB 回环测试值，不能换算成纸张输出速度。源码拆分后已复核本机和占位配置两种编译，并通过主机侧回归，未重新刷板。

| 项目 | 实测结果 |
| --- | --- |
| 屏幕 | 30 个动作、3,600 帧、30 次过渡，单帧峰值 14 ms。测试期间完成 6,040 个像素窗口和 2,006 次分段，SPI 和解码错误均为 0，详见[串口回归](docs/validation/device-validation-v9_0.json)。 |
| 标准 2 MiB 任务 | 电脑写入 716.77 KiB/s，板端接收 697 KiB/s，收到 FIN 用时 2.944 秒，数据 SHA-256 一致。 |
| 标准 6 MiB 慢接收端 | 限速 220 KiB/s，接收 6,291,456 字节，SHA-256 一致，133 次状态请求无错误，p95 为 36.43 ms。该轮未触及高水位。 |
| 连续任务和查询 | 两个任务边界、44 字节 PJL 回应、取消后的恢复均通过。另测了 IPP 双向流、半关闭、大回包、迟到回包隔离、空探测与繁忙时的取消。 |
| 内存 | 标准压测前后内部空闲堆均为 81,072 字节。余额查询 TLS 握手会短时占用内部堆。 |

[标准压测](docs/validation/bridge-benchmark-v9_0.json)时，板子所在控制器有一条 USB 等时音频通道。用同一固件、同一主机接口交替开关串口，每种音频状态测 5 次，全部 10 份数据的 SHA-256 一致。关闭串口时，有一条音频通道和音频通道全部释放时的主机写入中位数分别为 **718.5 和 919.1 KiB/s**。音频通道释放后，将模拟接收端限速到 120 KiB/s，6 MiB 样本的缓冲水位达到 3,995,176 字节，258 次状态查询全部成功，数据完整。具体条件见[USB 吞吐对照](docs/validation/usb-throughput.json)及[传输边界记录](docs/validation/bridge-streams.json)。

**已知限制**　另一次长时压测中，NCM 发送卡住后自动重连，正在发送的 6 MiB 样本中断。随后 36 份共 72 MiB 的连续任务全部通过哈希核对。重连后先检查已有任务结果再决定是否重发。详见[恢复与连续任务记录](docs/validation/usb-recovery.json)。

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

GitHub 仓库提供占位配置编译的[预编译固件与烧录说明](https://github.com/Oliver649453661/CheDock/tree/main/prebuilt)，以及 15.02 MB 动画包。离线源码 ZIP 不含程序固件，可直接从第 2 节编译。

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

# 3. 后续更新先备份 app0，仅写应用区，保留引导、分区表、NVS 和动画包
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Upload -FirmwareOnly -Port COM6
```

`-FirmwareOnly` 适用于 Windows 上已运行 CheDock 的原生 USB 接口。脚本检查 CDC 和 NCM 是否属于同一物理端口，确认队列空闲，验证本地及板上分区表和动画包。随后将整个 `app0` 读到 `.build-backups/<时间戳>/app0.bin`，校验应用内置摘要并与 Flash 比对，仅写入 `0x10000`。写入后重新校验应用、分区表和动画。**备份含私有凭据，仅限本机保管。** 脚本需要 `esptool.exe`，可通过 `-EspTool` 传入绝对路径。

```powershell
# 仅检查环境和镜像，不重启
.\scripts\update_app.ps1 -Port COM6 -CheckOnly

# 如需回退，将路径替换成这块板原应用的实际备份
.\scripts\update_app.ps1 -Port COM6 -Image '.\.build-backups\<时间戳>\app0.bin'
```

固定编译目标（由 `build.ps1` 自动应用并自动探测 `.arduinoIDE/arduino-cli.yaml`）：

```text
esp32:esp32:esp32s3:FlashSize=16M,FlashMode=qio,PSRAM=opi,PartitionScheme=custom,USBMode=default,CDCOnBoot=default
upload.maximum_size=1572864
```

### 3. Windows 独立打印队列

以下示例使用电脑已安装的 PCL 6 驱动。`-NewQueueName` 新建独立队列并保留原队列。只传 `-PrinterName` 会改绑该队列。Windows 若启用自动管理默认打印机，正常打印后可能自行选中最近使用的队列。

```powershell
.\scripts\setup_windows_printer_port.ps1 -CheckOnly
.\scripts\setup_windows_printer_port.ps1 -PrinterName "NPIA9DF0F (HP LaserJet Pro MFP M226dw)" -NewQueueName "CheDock - HP M226dw"
.\scripts\verify_windows_queue.ps1 -QueueName "CheDock - HP M226dw"
```

打印时选 `CheDock - HP M226dw`。端口为 `ESP32_USB_NCM_9100`，使用 `172.31.247.1:9100` 的 RAW 协议并关闭 SNMP。检查脚本只发送 PJL 状态查询到 USB 上的临时接收端，结束时恢复打印机目标和原默认队列。打印数据由所选驱动生成，IPP 透传不转换文件格式。

## Web 控制台、REST API 与双串口 CLI

- **Web 控制台**：浏览器访问 `http://172.31.247.1/`（离线暗色单页，实时刷新网络、打印机、4 MB 假脱机水位与桌宠状态）。
- **HTTP API（`http://172.31.247.1`）**：
  - `GET /status` / `GET /api/status`（或非 HTML `GET /`）返回 JSON，包含 `build_id`、`display_errors`、`dma_windows`、`dma_splits`、`ncm_tx_timeouts` 和 `ncm_recoveries`。
  - `GET /rescan` / `POST /api/rescan`：清除临时覆盖并重新发现打印机
  - `POST /api/cancel`：立刻中止并清空当前/排队打印任务（`GET` 返回 `405`）
  - `POST /api/printer`（`?ip=x.x.x.x&port=9100&persist=0|1` 或 JSON，支持 `ip=auto`）：设置持久化或临时测试目标
  - `POST /api/pet`（`?action=0..29&immediate=0|1` 或 `?cmd=test|cancel|balance`）：触发桌宠动作/测试/查余额
  - `POST /api/reboot`（`?mode=normal|bootloader`）：软件重启或进入 ROM Bootloader
- **双串口 CLI（`115200`，UART0 与 USB-CDC 同步镜像）**：
  - `?` 查询状态，`V`（或 `?V`）输出微秒级渲染/DMA/内存性能明细
  - `P0`…`P29` 播完后切换动作，`F0`…`F29` 立即切换动作，`T` 启动 30 动作全量校验，`X` 取消测试
  - `U` 加换行仅重连 USB，重新枚举时 CDC 会断开。忙时拒绝手动重连。
  - `R` 重扫打印机，`C` 取消打印任务，`D` 手动触发余额查询，`B` 重启进入 ROM Bootloader（同时保留 1200 波特率下载触发）

## 仓库目录结构

```text
CheDock/
├── CheDock.ino                          # 双核统一入口与双串口 CLI 路由
├── CheDock_Architecture_Guide.md        # 底层驱动、内存/MMU 预算与硅级不变量文档
├── build.ps1                            # 编译 / -FirmwareOnly 备份并写 app0 / 全量烧录
├── partitions.csv                       # 16 MB Flash 分区表（1.5 MB app + 14.375 MB 动画）
├── actions.json                         # 30 动作清单与上游 Git blob SHA
├── secrets.example.h                    # 本地配置模板（secrets.h 严格 gitignore）
├── src/
│   ├── core/                            # event_bus.h（跨核 IPC）、lzma_stream.h（IRAM LZMA1）
│   ├── pet/                             # pet_display/hud/render/balance/engine/assets.h
│   └── bridge/                          # USB 网卡、打印服务、设备发现与控制台
├── scripts/                             # 素材打包、实机回归、免纸压测、Windows 端口助手、离线打包
├── generated/                           # 现成 PETLZMA9 动画包（clone 后可直接烧录）
├── prebuilt/                            # GitHub 仓库中的通用固件和烧录脚本
├── docs/                                # 预览总图与实机验证/压测 JSON 记录
└── tests/                               # 无需开发板的本机回归测试
```

## 素材重建、实机校验与离线打包

直接编译只需要仓库内的动画包和索引。重建素材时才下载原始 WebM。打包脚本不访问网络，会校验动画包、索引、3,600 帧 CRC 和实机记录。若本机已有 30 段完整的 WebM 缓存，脚本会核验并收入源码包。缓存为空时仍可离线打包并编译。

```powershell
# 1. 重建 30 动作 PETLZMA9 动画包（仅修改素材/缩放参数时需要，需 Pillow / imageio-ffmpeg / numpy）
python -X utf8 .\scripts\build_pet_assets.py

# 2. 30 动作 / 3600 帧实机回归验证（离线局域网可加 -AllowOfflineBalance）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify_device.ps1 -AllowOfflineBalance

# 3. 免纸端到端打印桥接 + 并发桌宠压测（SHA-256 逐字节校验，不消耗真实纸张）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench_bridge.ps1

# 4. 边界测试。Windows PowerShell 进程需能在 USB 网卡接收 631 和 19101 端口的连接
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify_bridge_streams.ps1

# 5. 长时压力测试。测试时目标会临时指向本机，期间不要从其他软件提交打印
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench_bridge.ps1 -SoakJobs 36

# 6. 生成不含私密凭据的本地离线归档包
python -X utf8 .\scripts\package_project.py
```

源码包和校验值写入 `dist/`。`.build/` 是可再生的编译输出，`.build-backups/` 是仅保存在本机的回退备份。清理编译输出后，可用指定 `-Image` 的方式回退，脚本会使用仓库内的分区表进行校验。离线源码包不含预编译分区表，需先运行一次 `.\build.ps1` 生成本地表。下载目录名称不匹配时，编译脚本会在项目内创建独立的草图副本，并在成功或失败后清理。

## 架构文档、素材署名与许可

- 详细硬件协议、双核内存/MMU 预算、SPI2 GDMA / IRAM LZMA1 / Win11 NCM 驱动约束与实机排障记录见 [CheDock_Architecture_Guide.md](CheDock_Architecture_Guide.md)。
- 30 个动作素材来自 [PC2005-cloud/dsh-pet](https://github.com/PC2005-cloud/dsh-pet)，角色原型“溟月”来自 B 站 **@上善无形**，DeepSeek 女仆鲸鱼娘设计来自 **@ZipZipPipe**，素材许可详见 [ASSET_LICENSE.txt](ASSET_LICENSE.txt)。
- 程序代码基于 [MIT License](LICENSE) 开源。
