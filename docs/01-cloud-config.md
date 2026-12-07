# 模块① 云端配置拉取模块 — 研究报告

## 目标

让 ESP32 在开机/定时从云端拉取"目标位置的 WiFi BSSID 矩阵 + BLE 信标参数"，避免每次改位置都重烧固件。配置源可与 WLOC 的 Cloudflare Worker 合并部署。

## 网络链路设计

```
ESP32 (STA) ──HTTPS──> Cloudflare Worker /api/config
                          │
                          ├─ 静态配置（KV / 内嵌 JSON）
                          └─ 由 WLOC 选点页写入的 target lat/lon + BSSID 集合
```

### 为什么用 HTTPS + 本地缓存
- ESP32 经典版无硬件 TLS 加速，`WiFiClientSecure` 握手会占数 KB 堆内存，且证书校验要正确设置时间（NTP）。
- 必须做**本地缓存兜底**：断电/断网时继续用上次配置发射，否则设备会"哑火"。缓存放 LittleFS（掉电不丢），并写 `config_version` + `updated_at` 用于判断是否需要更新。

### 重试与退避
- 首次连接失败：1s → 2s → 4s → 8s → 16s（上限），连续 N 次失败后回退到本地缓存并进入深度休眠一段时间。
- 用 `WiFi.setAutoReconnect(true)` 只处理瞬时掉线，不能替代上层退避逻辑。

### 时间同步
证书校验前必须同步时间：`configTime(..., "pool.ntp.org")`，等待 `time(nullptr) > 1700000000`。否则 HTTPS 握手会因时间不对失败。

## 配置 JSON Schema

```json
{
  "version": 12,
  "updated_at": 1733600000,
  "target": { "lat": 22.544577, "lon": 113.94114, "accuracy": 25 },
  "wifi": [
    { "bssid": "AA:BB:CC:DD:EE:01", "ssid": "CoffeeShop", "channel": 6, "rssi": -45, "auth": "wpa2" }
  ],
  "ble": [
    { "mac": "C2:00:00:00:00:01", "uuid": "E2C56DB5-DFFB-48D2-B060-D0F5A71096E0", "major": 1, "minor": 1, "power": -59 }
  ],
  "tx": { "wifi_power_dbm": 12, "ble_power_dbm": 0, "slot_ms": 120, "channel_dwell_ms": 100 },
  "schedule": { "wifi_on": true, "ble_on": true, "duty_cycle": 100 }
}
```

字段说明：

| 字段 | 含义 | 备注 |
|------|------|------|
| `wifi[].bssid` | 目标 AP 的 MAC | **最关键**，Apple WPS 以此索引地理位置 |
| `wifi[].rssi` | 目标信号强度 | 用于换算发射功率/占空比，影响定位权重 |
| `wifi[].channel` | 目标信道 | 1/6/11 非重叠信道优先 |
| `ble[].mac` | 目标 BLE 设备地址 | 需静态随机地址（高两位 = 11） |
| `tx.wifi_power_dbm` | WiFi 发射功率 | ESP32 经典版最大约 +19.5 dBm（需校准） |
| `schedule.duty_cycle` | 占空比 | 降低被检测概率，但会降低定位成功率 |

## 实现要点（见 src/cloud_config.cpp）

1. `begin()`：挂载 LittleFS，读缓存 → 连 WiFi → NTP → HTTPS GET → 校验 `version` → 写缓存。
2. `get()`：返回当前配置；若拉取失败返回缓存。
3. 内存优化：ArduinoJson 用 `StaticJsonDocument` 固定容量，避免堆碎片；ESP32 经典版不要开太大缓冲。
4. 安全：`CONFIG_URL` 写死在 secrets.h；可选加 `X-Device-Token` 头做简单鉴权。

## 与 WLOC Worker 合并（web/beacon-config.worker.js）

复用 WLOC 已部署的 Worker 域名，新增路由 `/api/config`：
- WLOC 选点页在保存坐标时，把 BSSID 集合一起 POST 到 KV（或直接在选点页计算）。
- ESP32 定时 GET `/api/config`，拿到最新目标。
- 这样"选点 → 云端 → ESP32"形成闭环，无需手动同步。
