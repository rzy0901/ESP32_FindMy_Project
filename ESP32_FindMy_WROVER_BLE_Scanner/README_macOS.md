# ESP32-WROVER-E BLE Scanner — macOS 使用文档

在 Mac 上烧录固件 + 运行 `test.py` 抓取数据的完整流程。

---

## 1. 安装 USB-Serial 驱动

ESP32-WROVER 开发板上的 USB 转串口芯片大多是 **CP2102** 或 **CH340/CH9102**，Mac 一般不自带驱动，需要先装：

| 芯片 | 下载地址 |
|------|----------|
| **CP2102 / CP210x**（Silicon Labs） | https://www.silabs.com/developers/usb-to-uart-bridge-vcp-drivers |
| **CH340 / CH9102**（沁恒） | https://www.wch.cn/downloads/CH34XSER_MAC_ZIP.html |

不确定哪一种？两个都装也没问题。装完**重启 Mac**。

> Apple Silicon (M1/M2/M3/M4) Mac 第一次装会被 Gatekeeper 拦：
> *系统设置 → 隐私与安全性* → 滚到底部点 **"仍然允许"**。

## 2. 找到串口设备名

ESP32 插上 USB 线后，在终端运行：

```bash
ls /dev/cu.*
```

会看到类似：

```
/dev/cu.Bluetooth-Incoming-Port
/dev/cu.usbserial-0001          ← CH340/CH9102 一般是这个名字
/dev/cu.SLAB_USBtoUART          ← CP2102 一般是这个名字
/dev/cu.usbmodem01              ← 板载 USB-CDC 一般是这个名字
```

记下你 ESP32 对应的那个，下面的命令里都用它（替换示例里的 `/dev/cu.usbserial-0001`）。

> **重要：用 `cu.*` 不要用 `tty.*`**。`tty.*` 在 macOS 上会等待 DCD 信号，可能让 PlatformIO / pyserial 卡住。

## 3. 装 Python 环境

建议用虚拟环境，避免污染系统 Python：

```bash
cd ~/Documents/PlatformIO/Projects/ESP32_WROVER_BLE_Scanner   # 改成你的路径
python3 -m venv .venv
source .venv/bin/activate
pip install pyserial matplotlib numpy
```

以后每次开新终端先 `source .venv/bin/activate` 再跑脚本。

## 4. 烧录固件（首次或改代码后）

### 方式 A：用 VS Code + PlatformIO 插件（推荐）

1. VS Code 装 **"PlatformIO IDE"** 扩展
2. *File → Open Folder* → 选 `ESP32_WROVER_BLE_Scanner` 目录
3. 等右下角 PlatformIO 状态栏出现勾号
4. 点底部状态栏的 **→（Upload）** 按钮

### 方式 B：命令行

```bash
# 首次装 PlatformIO Core
pip install platformio

# 编译 + 烧录
cd ~/Documents/PlatformIO/Projects/ESP32_WROVER_BLE_Scanner
pio run -t upload --upload-port /dev/cu.usbserial-0001
```

如果 `pio` 命令找不到，把 `~/Library/Python/3.x/bin` 加到 PATH，或者用 `python -m platformio run -t upload`。

烧录会自动复位、重启 ESP32，然后开始扫描。

## 5. 抓数据 → CSV + 实时图

```bash
# 默认：自动命名 CSV，RSSI 阈值 -60，弹出实时 RSSI 图
python test.py --com /dev/cu.usbserial-0001

# 自定义路径和阈值
python test.py \
  --com /dev/cu.usbserial-0001 \
  --csv-all  ~/Desktop/all.csv \
  --csv-lost ~/Desktop/lost.csv \
  --rssi -60

# 进一步限定单个 MAC（只在 lost CSV 里过滤）
python test.py --com /dev/cu.usbserial-0001 --mac DA:BC:12:34:56:78

# 不弹图，纯后台 logging（适合长时间/远程跑）
python test.py --com /dev/cu.usbserial-0001 --no-plot
```

输出两份 CSV：

| 文件 | 内容 |
|------|------|
| `ble_all_YYYYMMDD_HHMMSS.csv`  | 全部 BLE 广播 |
| `ble_lost_YYYYMMDD_HHMMSS.csv` | payload 含 `FF4C0012` **且** RSSI ≥ 阈值（默认 −60 dBm）的 FindMy Lost device |

**实时图**（默认开启）：

- X 轴：北京时间 `HH:MM:SS`
- Y 轴：RSSI（−100 ～ −20 dBm）
- 每个 lost device MAC 一条独立颜色的线，圆点表示每次采样
- 灰色虚线 = 你设的 RSSI 阈值
- 标题里实时显示每个 MAC 的：当前 RSSI / 平均 RSSI / 采样数
- 关闭窗口时会自动保存最后一帧到 `rssi_vs_time_<ts>.png`

`Ctrl+C` 或关图都能终止采集，会打印汇总和保存路径。

## 6. 实时看串口输出（不写 CSV）

只想瞄一眼数据流：

```bash
# 用 PlatformIO 自带的串口监视器
pio device monitor --port /dev/cu.usbserial-0001 --baud 115200

# 或者用 screen（按 Ctrl+A 然后 K 退出）
screen /dev/cu.usbserial-0001 115200
```

## 7. 常见问题

### `Permission denied: '/dev/cu.usbserial-...'`
通常是另一个进程占用了串口（PlatformIO Monitor、Arduino IDE、上次没退干净的 Python）。先全关掉再试。

### `serial.serialutil.SerialException: could not open port`
- 检查驱动是否装好（`ls /dev/cu.*` 能看到设备名才算装好）
- 检查 USB 线是不是**纯充电线**——必须用**数据线**
- 试另一个 USB 口（建议直插 Mac，不走 hub）

### 烧录到 `Connecting....___....` 一直失败
按住板子上的 **BOOT** 键不放，再按一下 **EN/RESET**，等 PlatformIO 显示 `Connecting...` 后再松开 BOOT。

### Brownout 重启循环
日志里出现 `Brownout detector was triggered` 然后 `SW_RESET` 不停循环——这是供电问题。换条**短的、粗的、带数据的** USB 线；或者用 USB Y 型线引一路充电头供电；细节见之前讨论。

### 数据出不来 / 一直停在表头
- 串口波特率必须 **115200**（`platformio.ini` 和 `test.py` 两边一致）
- 屏蔽箱内信号弱可以先打开盖子测一次，确认能收到 lost device 后再合上
