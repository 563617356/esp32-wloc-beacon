# ESP32 × WLOC 定位研究平台

针对 **ESP32 经典版（ESP32-WROOM-32 / CH340，BLE 4.2）** 与 **ESP32-S3（BLE 5.0）** 的三模块研究工程，与现有 [WLOC](https://github.com/563617356/wloc)（Apple 网络定位响应改写）联动。

两套硬件共用同一份源码：BLE 广播器在编译期自动识别 `CONFIG_BT_NIMBLE_EXT_ADV`，宏为真走"多实例真并发"，否则退回"时分轮播"。

> ⚠️ **实测提醒**：Arduino 官方预编译的 NimBLE（`framework-arduinoespressif32-esp32s3-libs` 的 sdkconfig 中 `# CONFIG_BT_NIMBLE_EXT_ADV is not set`）**关闭了扩展广播**，所以 `esp32s3` 环境当前实际也是 `legacy-rotate`。要真并发需切到 `arduino, espidf` 重编（见 3.2 与 `sdkconfig.defaults.s3`）。

> 用途定位：本工程用于**自有设备上的定位原理验证、隐私测试与开发调试**。请只在合法授权的场景下使用，不要干扰他人的网络/设备。

---

## 1. 三个模块总览

| 模块 | 解决的问题 | 核心 API / 机制 | 关键约束 |
|------|-----------|----------------|----------|
| ① 云端配置拉取 | 目标坐标/BSSID 矩阵动态下发，无需重烧固件 | HTTPS GET + ArduinoJson + LittleFS 缓存 + 指数退避 | ESP32 经典版无硬件 TLS 加速，大证书链占内存；必须做本地缓存兜底 |
| ② WiFi 信标矩阵发射 | 让目标位置的一批 BSSID 出现在扫描结果里 | `esp_wifi_80211_tx()` 原始管理帧注入 + 信道轮换 | AP+STA 共存时信道被强制一致；换信道要分阶段操作 |
| ③ BLE 信标并发广播 | 补足 iBeacon / 邻近交互数据面 | 经典版：NimBLE 单广播集**时分轮播** + 随机静态地址<br>S3：`NimBLEExtAdvertising` **多实例并发** | 经典 ESP32 = BLE 4.2，仅 1 个 legacy 广播集、31 字节上限；S3 支持 BLE5 扩展广播，可同时开 1–4 个实例 |

**WLOC 联动逻辑**：WLOC 负责"改写 `gs-loc.apple.com` 返回的坐标"（软件层）；ESP32 负责"制造与目标坐标一致的 WiFi/BLE 射频环境"（物理层）。两层一致时，iOS 的定位结果更稳定。

```
选点(快捷指令) ──> WLOC worker ──> 目标坐标 + 附近 BSSID 集合
                          │                    │
                     WLOC 模块              云端配置接口
                     (改写 wloc 响应)            │ HTTPS
                          │                ESP32 三模块
                    iOS locationd <── 扫描 ── WiFi/BLE 射频
```

## 2. 目录结构

```
esp32-wloc-beacon/
├── platformio.ini              # PlatformIO 构建配置
├── include/
│   ├── config.h                # 全局配置结构 / 引脚 / 常量
│   ├── secrets.h.example       # WiFi / 云端点凭据模板
│   ├── cloud_config.h          # 模块①
│   ├── wifi_beacon.h           # 模块②
│   └── ble_beacon.h            # 模块③
├── src/
│   ├── main.cpp                # 状态机：拉取 → 发射 → 休眠/轮换
│   ├── cloud_config.cpp
│   ├── wifi_beacon.cpp
│   └── ble_beacon.cpp
├── web/
│   └── beacon-config.worker.js # Cloudflare Worker：配置下发端点
├── tools/
│   └── gen_config.py           # 由扫描 CSV 生成配置 JSON
└── docs/
    ├── 01-cloud-config.md
    ├── 02-wifi-beacon-matrix.md
    ├── 03-ble-beacon-broadcast.md
    └── 04-wloc-integration.md
```

## 3. 快速开始

```bash
# 1) 安装 PlatformIO（已在本机 Python 环境安装）
python -m pip install platformio

# 2) 配置凭据
cp include/secrets.h.example include/secrets.h
#   编辑 WIFI_SSID / WIFI_PASSWORD / CONFIG_URL

# 3) 编译 + 烧录
pio run -e esp32dev -t upload --upload-port COM3      # 经典版（CH340）
pio run -e esp32s3  -t upload --upload-port COM5      # ESP32-S3（原生 USB / UART 按实际调整）
pio device monitor -p COM3 -b 115200

# 4) 生成并上传配置到你的 Worker，设备会自动拉取
python tools/gen_config.py --scan scan.csv --lat 22.544577 --lon 113.94114 -o config.json
```

### 3.1 两个构建环境的差异

| | `esp32dev` | `esp32s3` |
|---|---|---|
| BLE 能力 | 4.2，单广播集 | 5.0，扩展广播 |
| BLE 行为 | `legacy-rotate`：逐个停播→换地址→开播 | 预编译库下同样 `legacy-rotate`；启用 `esp32s3-idf` 后为 `ext-adv(N)`：N 个实例**同时**广播，信标数 > N 时按组轮换 |
| 串口启动日志 | `[BLE] legacy-rotate ready` | `[BLE] legacy-rotate ready`（IDF 版本则是 `[BLE] ext-adv(4) ready: 4/4 instances active`） |
| Flash 分区 | `min_spiffs.csv`（app 1.875 MB） | 同上；N16R8 可换 `default_16MB.csv` |

> S3 的实例数上限来自 `CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES`（IDF Kconfig 默认 1–4）。串口日志里的 `ext-adv(N)` 会直接告诉你实际可用实例数。

### 3.2 想要 S3 真并发（BLE5 多实例）

Arduino 预编译库没有开 `BT_NIMBLE_EXT_ADV`（`libbt.a` 里查不到任何 `ble_gap_ext_adv_*` 符号，只加 `-D` 宏会链接失败）。要真并发，把 Arduino 作为 IDF 组件重编：

```bash
cp sdkconfig.defaults.s3 sdkconfig.defaults       # 内含 CONFIG_BT_NIMBLE_EXT_ADV=y 等
# 编辑 platformio.ini：注释 [env:esp32s3]，启用 [env:esp32s3-idf]
python -m platformio run -e esp32s3-idf -t upload --upload-port COM5
```

首次编译会从源码编 IDF 组件，耗时较长（本机约 1–2 小时），之后增量编译正常。启动日志出现 `[BLE] ext-adv(4) ready: 4/4 instances active` 即为成功。

## 4. 实测环境探测结果

本机检测到三个串口：

| 端口 | 设备 | 判断 |
|------|------|------|
| COM3 | USB-SERIAL CH340 (VID 1A86) | **最可能是 ESP32 经典版** |
| COM4 | USB-SERIAL CH340 (VID 1A86) | 备用/另一块板 |
| COM5 | USB 串行设备 (VID 303A = Espressif) | **ESP32-S3 原生 USB**（接 S3 的 USB-OTG 口时出现） |

经典版 ESP32 走 CH340，因此优先试 **COM3**。烧录时若提示 `Failed to connect`，按住板上 `BOOT/EN` 键再试。

## 5. 研究结论要点

1. **云端拉取**：不要让设备长期维持 STA 连接去发信标 —— AP+STA 同信道约束会破坏信道矩阵。采用"拉取阶段 → 断开 → 纯 AP 发射阶段"的时间片设计。
2. **WiFi 矩阵**：关键不是 SSID，而是 **BSSID（AP 的 MAC）**。Apple WPS 最多返回约 400 个邻近 BSSID，设备端取约 8 个做定位解算。单块 ESP32 建议 ≥12–16 个 BSSID 轮播，多块设备分置效果显著更好。
3. **BLE 并发**：经典 ESP32 物理上无法真正并发多个 iBeacon，只能"停播→换地址/换载荷→开播"高速轮播（≤20 次/秒）。真并发必须换 **ESP32-S3 / C3 / C6**（BLE5 扩展广播多实例）——本工程已内置该路径，`ble_beacon.cpp` 按 `CONFIG_BT_NIMBLE_EXT_ADV` 自动分支，无需改代码。
4. **WLOC 联动**：射频层提供"证据"，软件层提供"结论"。iOS 26+ 有定位缓存，切换后需重启设备清缓存（见 WLOC README）。
