# prebuilt —— 免编译固件

这里是可以**直接烧录**的 **CheDock v1.0**（核心引擎 v9.0）预编译固件，为「不想装 Arduino 环境，只想让桌宠与 USB-NCM 网卡马上跑起来」准备。

## 烧录

需要 Python（3.8+）和 esptool：

```powershell
python -m pip install esptool
cd prebuilt
.\flash.ps1 -Port COM6
```

一次写入五个区域，全自动复位。串口识别不到就先 `arduino-cli board list` 或看设备管理器（支持原生 USB-CDC `COM6` 或 CH340 `COM4`）；如果 921600 波特率连不上，加 `-Baud 115200`。

## 重要：凭据是占位符

本固件用 `secrets.example.h` 编译，**不含任何真实 Wi-Fi 密码或 DeepSeek API Key**（已通过字节级凭据扫描确认 0 泄漏）。

结果是：

- ✅ 30 个高清 Lanczos + LZMA1 动画、60 Hz SWAR 过渡、BOOT 按键互动 —— 全部正常
- ✅ Win11 24H2 免驱 USB-NCM 网卡（`172.31.247.1/24`）与内置暗色 Web 控制台（`http://172.31.247.1/`） —— 全部正常
- ❌ Wi-Fi 打印机转发与 DeepSeek 余额查询 —— 不会工作

想要连接局域网打印机和显示余额，请填好自己的 `secrets.h`，按主 [README.md](../README.md) 的「从源码编译与烧录」执行 `.\build.ps1 -Upload -FirmwareOnly` 即可（约 8 秒只刷固件，保留 15 MB 动画包）。

## 文件与偏移

| 文件 | 烧录偏移 | 大小 | 说明 |
| :--- | :--- | ---: | :--- |
| `bootloader.bin` | `0x0` | 19.6 KB | 二级引导 |
| `partitions.bin` | `0x8000` | 3.0 KB | 分区表（1.5 MB app + 14.375 MB 动画，必须与固件配套） |
| `boot_app0.bin` | `0xe000` | 8.0 KB | OTA 数据初始化 |
| `firmware.bin` | `0x10000` | 1,040.2 KB | CheDock 统一固件（零第三方库依赖） |
| `../generated/pet-assets.bin` | `0x190000` | 14,669.7 KB | 30 动作 `PETLZMA9` 高清调色板动画包 |

分区布局见 [`../partitions.csv`](../partitions.csv)。首次烧录**不要**漏掉分区表与动画包，否则屏幕会停在 `assets not ready`。

## 编译条件

| 项目 | 值 |
| :--- | :--- |
| arduino-cli | 1.5.1 |
| ESP32 支持包 | `esp32:esp32` 3.2.1-cn |
| FQBN | `esp32:esp32:esp32s3:FlashSize=16M,FlashMode=qio,PSRAM=opi,PartitionScheme=custom,USBMode=default,CDCOnBoot=default` |
| 编译日期 | 2026-12-11 |
| 程序空间 | 1,064,978 / 1,572,864 字节（67%） |
| 静态 RAM | 155,356 / 327,680 字节（47%） |

## 校验值（SHA-256）

```
a72dbf079fb8c2ab607f2d7d81640cdc51a39c37222e519ebc884760c742573e  prebuilt/bootloader.bin
206edb157d5d5bf6e9e6eb548ea27476652791c3a5f00808d39f904a96a4b183  prebuilt/partitions.bin
f94c5d786a7a8fab06ac5d10e33bf37711a6697636dc037559ea19cc410a17f0  prebuilt/boot_app0.bin
cdc986c1691ecdae11a800fe850d9752aaa00d7f50eac448bcd15030e60c7f33  prebuilt/firmware.bin
2f15c62684de0f621e347adf68475f6103810a40ff367c22939696f73f5b5b07  generated/pet-assets.bin
```

最后一项与 [`../docs/validation/device-validation-v9_0.json`](../docs/validation/device-validation-v9_0.json) 里的 `asset_pack_sha256` 完全一致；打印桥接并发实测记录见 [`../docs/validation/bridge-benchmark-v9_0.json`](../docs/validation/bridge-benchmark-v9_0.json)。

Linux / macOS 可用 `sha256sum -c`，Windows 可用 `Get-FileHash <file> -Algorithm SHA256` 自行比对。
