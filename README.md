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

**WLOC 联动逻辑（已按源码实测修正）**：WLOC 的脚本**不看 BSSID**（`wloc.js` 里 MAC 出现次数为 0），
它只把 `gs-loc.apple.com/clls/wloc` 响应里的坐标原地改写；而且没有可改写条目时会直接放弃
（`no patchable wloc payload found`）。所以正确的耦合是**控制面耦合**：
一个目标坐标同时驱动"ESP32 发哪组射频"和"WLOC 把坐标改成什么"。

```
控制面板/API ── 目标坐标（唯一真值）
      ├── GET /api/config        ──> ESP32：BSSID 组 / 信道 / 功率 / BLE 组
      └── GET /api/wloc-settings ──> WLOC：longitude / latitude（或一键生效链接）
```

详细机制、两种模式与闭环 runbook 见 [`docs/04-wloc-integration.md`](docs/04-wloc-integration.md)。

## 2. 目录结构

```
esp32-wloc-beacon/
├── platformio.ini              # PlatformIO 构建配置
├── include/
│   ├── config.h                # 全局配置结构 / 引脚 / 常量
│   ├── secrets.h.example       # WiFi / 控制面 / 设备标识模板
│   ├── cloud_config.h          # 模块①（含心跳上报）
│   ├── wifi_beacon.h           # 模块②
│   └── ble_beacon.h            # 模块③
├── src/
│   ├── main.cpp                # 状态机：同步(拉配置+心跳) → 断开 → 发射
│   ├── cloud_config.cpp        # http/https 双协议 + 缓存 + 心跳
│   ├── wifi_beacon.cpp
│   └── ble_beacon.cpp
├── web/
│   ├── wloc-beacon.worker.js   # 统一控制面（Cloudflare Worker / 本地共用）
│   ├── dev-server.mjs          # 本地闭环服务（文件 KV，无需 CF 账号）
│   └── package.json
├── tools/
│   ├── gen_config.py           # 由扫描 CSV 生成配置 JSON
│   ├── serial_capture.py       # 串口抓取（启动日志 + 心跳）
│   └── test_worker.mjs         # 控制面自动化测试（62 项）
└── docs/
    ├── 01-cloud-config.md
    ├── 02-wifi-beacon-matrix.md
    ├── 03-ble-beacon-broadcast.md
    ├── 04-wloc-integration.md  # 联动机制 + 闭环 runbook（含实测修正）
    ├── 05-run-tiananmen.md     # 天安门坐标端到端跑通记录（含串口实证）
    └── qr-apply-tiananmen.png  # 手机一键生效链接二维码
```

## 3. 快速开始

```bash
# 1) 安装 PlatformIO（已在本机 Python 环境安装）
python -m pip install platformio

# 2) 起控制面（二选一）
#    a. 本地闭环（不需要 Cloudflare 账号，明文 http，仅局域网）
node web/dev-server.mjs --port 8787
#    b. 云端：把 web/wloc-beacon.worker.js 部署到 Cloudflare Worker，绑定 KV 为 WLOC_KV

# 3) 配置凭据
cp include/secrets.h.example include/secrets.h
#   编辑 WIFI_SSID / WIFI_PASSWORD / CONFIG_URL / HEARTBEAT_URL / DEVICE_ID

# 4) 编译 + 烧录
pio run -e esp32dev -t upload --upload-port COM3      # 经典版（CH340）
pio run -e esp32s3  -t upload --upload-port COM6      # ESP32-S3（本次实测为 CH343 桥接口）
pio device monitor -p COM3 -b 115200

# 5) 面板里选坐标 → 下发到双端 → 设备 2 分钟内自动同步（拉配置 + 上报心跳）
#    浏览器打开 http://localhost:8787/

# 6) 控制面逻辑自测（62 项断言，无需硬件/网络）
node tools/test_worker.mjs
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

| 端口 | 设备 | 说明 |
|------|------|------|
| COM6 | USB-Enhanced-SERIAL CH343 (VID 1A86 / PID 55D3) | **本次实测的 ESP32-S3 开发板** |
| COM3 | USB-SERIAL CH340 (VID 1A86) | ESP32 经典版 |

S3 实物识别（`esptool flash_id`）：

```
Chip type:   ESP32-S3 (QFN56) (revision v0.2)
Features:    Wi-Fi, BT 5 (LE), Dual Core + LP Core, 240MHz, Embedded PSRAM 8MB (AP_3v3)
MAC:         f8:5b:1b:99:cd:f0        Flash: 16MB (quad)
```

即 **ESP32-S3 N16R8**（16MB Flash + 8MB PSRAM）。注意 `[env:esp32s3]` 目前按 8MB/无 PSRAM 配置，开机 ROM 会打印一行
`E quad_psram: PSRAM chip is not connected, or wrong PSRAM line mode`——这是预编译库按 quad PSRAM 探测、而板上是 octal PSRAM 导致的，
**不影响 WiFi/BLE**（本工程不使用 PSRAM）。要消除该提示需把 `board_build.arduino.memory_type` 改为 `qio_opi` 并 `-DBOARD_HAS_PSRAM=1`，
代价是一次全量重编（框架库换个变体重编约 13 分钟）。

## 5. 真机实测结果（ESP32-S3，2026-12-14）

| 项目 | 结果 |
|------|------|
| 编译 | `SUCCESS`，RAM 16.4%（53,588 B）/ Flash 54.8%（1,078,050 B），增量约 2 分钟 |
| 烧录 | COM6 / CH343，`Hash of data verified`，45 秒 |
| WiFi 驱动层 | `esp_wifi_80211_tx` 连续 5 分钟 0 错误，稳定 30 帧/秒（3 个 BSSID × 10 帧/秒） |
| WiFi 空口 | **手机可稳定看到 3 个伪造 BSSID 的 SSID**（CMCC-DEMO-1 / ChinaNet-DEMO2 / TP-LINK_DEMO_5G） |
| 射频自检 | STA 扫描到 34 个真实网络（JDCwifi_5280 -34 dBm ch6），接收链路正常 |
| BLE | `legacy-rotate`，4 个 iBeacon 轮播 3.2–3.4 次/秒，堆稳定 157 KB 无泄漏 |
| 系统稳定性 | 连续运行无重启，`heap` 恒定 |

### 实测暴露并已修复的两个真问题

1. **每个 BSSID 的帧挤在一瞬间发完 → 扫描端漏掉**
  原实现每个 AP 每秒打 6 帧、12 ms 内发完，随后 120 ms 空档。手机每个信道驻留只有 30–100 ms，容易整段错过，
   实测只能看到 3 个里的 1–2 个。
   修复：按信道分组后，把每个 BSSID 的帧**在整秒内均匀铺开**（`passes = frames_per_ap`，`passDelay = 1000/nCh/passes`），
   实测 3 个全部稳定可见。

2. **BLE 轮播被 WiFi 发射阻塞，掉到 1 次/秒**
  每秒的 WiFi 发射是阻塞式的（整秒铺开），主循环里顺带驱动的 BLE 只能一秒轮换一次，iBeacon 可见率极低。
   修复：BLE 轮播移到独立 FreeRTOS 任务（`bleRotateTask`，core 0，20 ms 周期），并按 `slot_ms`（演示 300 ms）精确轮换。

### 另有一处环境坑（记录在案）

Windows 的 `netsh wlan show networks` 在已连接状态下**高度依赖缓存**：板子明明发射正常，扫描列表里连着几轮都看不到
`REALAP-TEST`（真实 open AP），用手机一眼就能看到。判断空口是否真的发出去，**不要只信 Windows 扫描**。

## 6. 研究结论要点

1. **云端拉取**：不要让设备长期维持 STA 连接去发信标 —— AP+STA 同信道约束会破坏信道矩阵。采用"拉取阶段 → 断开 → 纯 AP 发射阶段"的时间片设计。
2. **WiFi 矩阵**：关键不是 SSID，而是 **BSSID（AP 的 MAC）**。Apple WPS 最多返回约 400 个邻近 BSSID，设备端取约 8 个做定位解算。单块 ESP32 建议 ≥12–16 个 BSSID 轮播，多块设备分置效果显著更好。
3. **BLE 并发**：经典 ESP32 物理上无法真正并发多个 iBeacon，只能"停播→换地址/换载荷→开播"高速轮播（≤20 次/秒）。真并发必须换 **ESP32-S3 / C3 / C6**（BLE5 扩展广播多实例）——本工程已内置该路径，`ble_beacon.cpp` 按 `CONFIG_BT_NIMBLE_EXT_ADV` 自动分支，无需改代码。
4. **WLOC 联动**：射频层提供"证据"，软件层提供"结论"。iOS 26+ 有定位缓存，切换后需重启设备清缓存（见 WLOC README）。
