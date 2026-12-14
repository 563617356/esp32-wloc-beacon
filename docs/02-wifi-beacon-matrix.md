# 模块② WiFi 信标矩阵发射模块 — 研究报告

## 原理

iOS/Android 在 GPS 弱时依赖 WiFi 定位（WPS）：扫描周边 AP 的 **BSSID（AP 的 MAC 地址）+ 信号强度**，查询位置数据库。Apple 的做法特殊：设备探测到的 BSSID 向 `gs-loc.apple.com` 请求后，API 返回**最多约 400 个邻近 BSSID 的地理位置**，设备取其中约 8 个做定位解算（马里兰大学 2023 研究）。

因此要让设备"认为"自己在目标位置，核心是：**让扫描结果里出现目标位置数据库中的那些 BSSID，并给出合理的信号强度。**

参考实现：SkyLift（adamhrv/skylift，MIT）—— 用 `esp_wifi_80211_tx()` 广播伪造的 Wi-Fi beacon 帧模拟远端位置的无线基础设施。

## 关键 API：`esp_wifi_80211_tx()`

```c
esp_err_t esp_wifi_80211_tx(wifi_interface_t ifx, const void *buffer, int len, bool en_sys_seq);
```

约束（来自乐鑫 Wi-Fi Vendor 文档）：
- 可发 beacon / probe request / probe response / action 帧；**不能发加密帧/QoS 帧**。
- WiFi 必须先初始化并 `esp_wifi_start()`（STA/AP/共存任一模式）。
- `en_sys_seq=false` 时由应用自己维护序列号；已连接状态下必须 `true`。
- **副作用警告**：伪造的 BSSID 若与真实 AP 冲突，会干扰连到那个 AP 的设备 —— 研究环境请避开正在使用的 BSSID。

## 信标帧结构（802.11 management beacon）

```
Frame Control  2B   0x80 0x00  (subtype=1000 beacon, type=00 management)
Duration       2B   0x00 0x00
Addr1 (DA)     6B   FF:FF:FF:FF:FF:FF  广播
Addr2 (SA)     6B   BSSID（伪造的目标 MAC）
Addr3 (BSSID)  6B   BSSID（与上同）
Seq Control    2B   片段号0 + 序列号<<4
Timestamp      8B   递增
Beacon Interval 2B  100 TU (1 TU = 1024 µs)
Capability     2B   0x0411 (ESS + short preamble + privacy)
--- IE 信息元素 ---
SSID           IE0  [0x00][len][ssid bytes]
Supported Rates IE1 [0x01][0x04][0x82][0x84][0x8b][0x96]
DS Parameter   IE3  [0x03][0x01][channel]
(可选 RSN/WPA2 IE48)
```

## 信道矩阵的实现

单个 ESP32 只有一个 2.4GHz 射频前端，**不能同时在多个信道发射**。策略：

1. 初始化一个隐藏 SSID 的 dummy AP 固定监听某信道（SkyLift 用 `beacon_interval=60000` 降低真实信标干扰）。
2. 在发射循环里对每个待发 BSSID：
   - `esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE)` 切到目标信道；
   - `esp_wifi_80211_tx(WIFI_IF_AP, frame, len, false)` 连发若干帧（含递增序列号）；
   - `delay(channel_dwell_ms)` 后切下一个。
3. 全部 BSSID 轮完为一轮，循环；`rssi` 字段映射为发射功率与每信道驻留时间（目标 -45 dBm 可满功率 + 长驻留，-80 dBm 可降功率/短驻留）。

**AP+STA 冲突**：STA 连接时，AP 接口信道被强制与 STA 一致，无法自由切信道。因此本工程采用分阶段：
- 阶段 A（配置拉取）：STA 连接云端 → 拿配置 → **断开 STA**；
- 阶段 B（信标发射）：纯 AP 模式，自由切信道。

## 效果与限制（实测经验）

- SkyLift 报告：单设备成功率有限；**多台设备分置在真实路由器附近、压制真实基础设施**时效果最好；拥挤室内（人体吸收 2.4GHz）也较有效。
- 建议目标 BSSID 数 ≥12，最好 16–40；分多设备轮换。
- iOS 26+ 强化 `locationd` 缓存，射频改动后可能不立即生效，需重启设备。
- 合规提醒：发射功率遵守当地 2.4GHz ISM 频段规定；不要干扰真实网络。

---

## 真机实测修正：帧必须在整秒内均匀铺开（关键）

原实现（每 AP 连打 `frames_per_ap` 帧 + `slot_ms` 驻留）在 S3 实测只有 **1–2 / 3** 个伪造 BSSID 能被手机扫到。

原因：6 帧在 **12 ms** 内发完，随后是 120 ms 空档；而扫描端（iOS / Android / Windows）在每个信道的驻留通常只有
**30–100 ms**，一旦窗口落在空档里就整段错过。BSSID 本身没问题、`esp_wifi_80211_tx` 也没报错，纯粹是**时间分布**问题。

修复后的 `transmitRound()` 结构：

```cpp
// 1) 先把本轮涉及的 BSSID 按信道分组（避免每帧都切信道）
// 2) 每个信道分到 1000/nCh 毫秒的预算
// 3) passes = frames_per_ap，passDelay = 预算 / passes
for (章 in chans) {
  esp_wifi_set_channel(章, WIFI_SECOND_CHAN_NONE);
  for (p = 0; p < passes; p++) {
    for (ap in 同信道的 AP) esp_wifi_80211_tx(WIFI_IF_AP, frame, len, false);
    delay(passDelay);          // ← 均匀铺开，而不是发完再一起等
  }
}
```

实测参数：3 个 BSSID / 同一信道、`frames_per_ap = 10` → 每个 BSSID 每 100 ms 一帧、整秒均匀，
手机端 **3 个伪造 BSSID 全部稳定可见**；驱动层稳定 30 帧/秒、0 错误。

| 指标 | 修正前 | 修正后 |
|------|--------|--------|
| 每 BSSID 帧分布 | 12 ms 内打完 6 帧 + 120 ms 空档 | 每 100 ms 1 帧，整秒均匀 |
| 扫描端可见（3 个中） | 1–2 个，且时隐时现 | 3 个全部稳定 |
| 驱动报错 | 0 | 0 |

> 结论：伪造 BSSID 的**可见性由时间分布决定，不由帧数量决定**。加密到 20 帧/秒但挤在一起，效果反而不如均匀的 10 帧/秒。
