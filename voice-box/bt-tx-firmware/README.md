# Voice-Box 自制蓝牙发射器固件（ESP-WROOM-32E / 原版 ESP32）

专用于 **ESP-WROOM-32E 开发板**（52×28 mm，30P 已焊排针款，芯片 ESP32-D0WD-V3，经典蓝牙 BR/EDR 4.2 + 4 MB Flash；亦完全兼容 MINI D1 ESP32），接收主控 ESP32-S3 的固定 `44.1 kHz / 16-bit / 立体声` I²S 数字音频，以 **A2DP Source** 直连 **哈曼卡顿 Onyx Studio 7** 音箱。

## 解决的问题
- **不休眠、开机自动回连**：通电即自动回连音箱（首次按名称扫描并将音箱 MAC 存入 NVS，后续上电直接秒连；断线自动重连）。
- **不吞首字**：纯数字 I²S 直入 + A2DP 音频流永久保持 `STARTED`，空闲持续发送静音帧与不可闻 ±1 LSB 保活抖动（`-90 dBFS`），防止音箱功放进入自动节能静音。
- **有线/无线一键切换**：监听 `GPIO32 (BT_EN)`（内置上拉，未接默认开启蓝牙）；主控在设置页关闭「蓝牙出声」拉低 `GPIO4` 时，自动断开蓝牙并停止扫描，让出哈曼音箱蓝牙通道。

## 接线表（30P 已焊排针款免焊直插 6 根杜邦线）

| WROOM-32E 引脚 | 功能 | 接 ESP32-S3 主控 | 备注 |
|---|---|---|---|
| `VIN / 5V` | 电源 | `5Vin`（1 分 4 第 4 路） | **插 USB-C 刷固件前务必先拔掉此线** |
| `GND` | 共地 | `GND`（1 分 4 地线） | 与 I²S 三线并排走 |
| `GPIO26 (D26)` | I²S Slave `BCLK` | `GPIO15`（1 分 2 并联） | 避开原版 ESP32 启动脚 |
| `GPIO25 (D25)` | I²S Slave `WS/LRC` | `GPIO16`（1 分 2 并联） | |
| `GPIO27 (D27)` | I²S Slave `DIN` | `GPIO7`（1 分 2 并联） | |
| `GPIO32 (D32)` | `BT_EN` 使能输入 | `GPIO4` | 高=连蓝牙，低=断开（有线模式） |

## 板载蓝灯（GPIO2）状态
- **常亮**：已连接哈曼音箱且 A2DP 音频流持续推流中。
- **快闪（0.2 秒）**：正在扫描或回连音箱。
- **慢闪（每 2 秒闪 1 下）**：蓝牙已关闭（主控切到了有线 AUX 模式）。

## 编译与烧录（ESP-IDF v5.3.x）

```powershell
# 1. 加载 ESP-IDF 环境（示例路径 D:\Espressif\v5.3.6\esp-idf）
D:\Espressif\v5.3.6\esp-idf\export.ps1

# 2. 进入目录并设置目标为原版 esp32
cd voice-box\bt-tx-firmware
idf.py set-target esp32

# 3. 按需修改目标音箱名称或直接填哈曼 MAC 地址（默认匹配 "HK Onyx Studio 7"）
idf.py menuconfig

# 4. 编译并烧录（烧录前务必拔掉 MINI D1 的 5V 杜邦线！）
idf.py build
idf.py -p COMx flash monitor
```

> 首次配对时，按一下哈曼卡顿 Onyx Studio 7 顶部的蓝牙键进入配对状态，MINI D1 扫到后会自动完成免密配对并将 MAC 写入 NVS，以后开机无需再按配对键。
