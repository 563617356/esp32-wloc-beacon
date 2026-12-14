# 05 · 天安门坐标完整闭环实测记录

> 一次从上位机派发坐标到 ESP32 空口发射、再到设备心跳回传的端到端跑通记录。
> 记录时间：2026-12-14 14:44–15:00（UTC+8）｜硬件：ESP32-S3 N16R8（COM6）

## 一、本次参数

| 项 | 值 |
|---|---|
| 目标坐标 | `39.908722, 116.397499`（天安门） |
| 精度 | 18 m |
| 模式 | `derived`（由坐标哈希派生，Apple 库中不存在） |
| 配置版本 | `1797228591` |
| 派生种子 | `5ffbf7bb` |
| 控制面 | 本地 `http://192.168.2.106:8787`（`web/dev-server.mjs`，文件 KV） |
| 设备 | `esp32s3-tiananmen`，STA 获得 `192.168.2.110` |

## 二、五个环节的实际结果

### 1. 上位机派生（控制面）

`POST /api/target` 之后，服务端一次性算出两面的参数：射频面（BSSID/BLE）与软件面（WLOC 坐标）。

| # | BSSID | 信道 | RSSI | 认证 | SSID |
|---|---|---|---|---|---|
| ap1 | `B0:95:8E:26:F6:01` | 1 | -48 | open | TP-LINK-FBF7 |
| ap2 | `F4:83:CD:35:FB:02` | 6 | -68 | wpa2 | ChinaNet-FBF71 |
| ap3 | `B0:95:8E:84:56:03` | 11 | -53 | wpa2 | Xiaomi-FBF72 |
| ap4 | `8C:53:C3:18:DE:04` | 1 | -48 | open | ChinaNet-FBF73 |

BLE 组：`C2:02:90:9F:D8:01` / `C2:F5:FE:7B:2E:02` / `C2:96:62:1B:E8:03` / `C2:D6:59:98:8F:04`，
同一 UUID `E2C56DB5-DFFB-48D2-B060-D0F5A71096E0`，major=100，minor=1…4。

软件面：`GET /api/wloc-settings` → `{"longitude":116.397499,"latitude":39.908722,"accuracy":18}`。

### 2. 设备拉取配置（串口实证）

```
[CFG] cache loaded: v1797228591, wifi=4 ble=4
[CFG] WiFi connecting....
[CFG] connected: 192.168.2.110
[CFG] fetched v1797228591: wifi=4 ble=4 target=(39.90872,116.39750)
```

### 3. 板端装载并逐条打印计划（新增 `[PLAN]` 自证日志）

```
[PLAN] v1797228591 target=(39.90872,116.39750) wifi=4 ble=4
[PLAN]   ap1  B0:95:8E:26:F6:01 ch1   -48 dBm open TP-LINK-FBF7
[PLAN]   ap2  F4:83:CD:35:FB:02 ch6   -68 dBm wpa2 ChinaNet-FBF71
[PLAN]   ap3  B0:95:8E:84:56:03 ch11  -53 dBm wpa2 Xiaomi-FBF72
[PLAN]   ap4  8C:53:C3:18:DE:04 ch1   -48 dBm open ChinaNet-FBF73
[PLAN]   ble1  C2:02:90:9F:D8:01 major=100 minor=1 E2C56DB5-...
```

面板派生的 8 条 MAC 与板子实际装载的 8 条 **逐字节一致** —— 坐标是唯一真值，重启/改点都会自动跟随。

### 4. 空口发射

```
[WIFI] AP ready for beacon injection (ch=1, power=12 dBm)
[BLE] legacy-rotate ready, beacons=4（时分轮播，需逐个切换）
[MAIN] emitting: wifi=ON ble=ON
[STAT] wifi frames=200 rounds=150 err=0 | ble legacy-rotate rot=17 inst=1 | heap=154200
[STAT] wifi frames=400 rounds=300 err=0 | ble legacy-rotate rot=33 inst=1 | heap=154200
```

- WiFi 注入：≈**40 帧/秒**（4 AP × `frames_per_ap=10`，整秒内均匀铺开），`err=0`。
- BLE：`slot_ms=300`，4 个 iBeacon 时分轮播一轮 1.2 s，单帧可见 300 ms；
  轮播跑在 core 0 独立任务，不被 WiFi 阻塞（`rot` 稳定 ≈3.2 次/秒）。

### 5. 心跳回传（设备 → 控制面）

```
[CFG] heartbeat ok: frames=0  err=0 mode=legacy-rotate heap=283060     ← 开机首报（发射尚未开始）
[CFG] heartbeat ok: frames=3600 err=0 mode=legacy-rotate heap=154168   ← 第 2 个同步周期
```

`GET /api/status` 落库结果（节选）：

```json
{"id":"esp32s3-tiananmen","version":1797228591,"mode":"legacy-rotate",
 "wifi_frames":3600,"rounds":2700,"err":0,
 "target_lat":39.90872,"target_lon":116.3975}
```

反向验证"面板知道哪台设备在按哪组坐标发"——这一环通了，闭环才不是单机自嗨。

## 三、手机上完成最后一步

1. 面板（`http://192.168.2.106:8787/`）里点「一键生效链接」，或直接扫 `docs/qr-apply-tiananmen.png`；
2. 手机需挂着 WLOC 代理，链接会被 `wloc-settings/save` 规则拦截落盘：
   `https://gs-loc.apple.com/wloc-settings/save?lon=116.397499&lat=39.908722`
3. **iOS 26+ 必须重启设备** 清 `locationd` 内存缓存，再开地图——飞行模式/关定位都不够。

到这一步，地图应落在天安门；同时手机 WiFi 列表里能看到上表 4 个 BSSID（ap1/ap4 同为信道 1）。

## 四、这轮踩到的三个现象（都不是故障）

| 现象 | 真相 |
|---|---|
| `E quad_psram: PSRAM chip is not connected` | 板卡定义按 N8（无 PSRAM）编译，实物 N16R8；WiFi/BLE 不受影响，忽略 |
| `E wifi:timeout when WiFi un-init, type=13` | 同步周期末尾 `WiFi.mode(WIFI_OFF)` 关掉 AP 时的竞态告警，紧接下一行就重建 AP 了 |
| 开机心跳 `frames=0` | 心跳在 `fetch()` 内、发射启动**之前**发出；累计计数从 0 开始属正常，第 2 个周期即带上真实帧数 |

## 五、复跑命令

```bash
# 控制面
node web/dev-server.mjs --port 8787 --host 0.0.0.0
# 下发天安门（面板点也行）
curl -X POST http://192.168.2.106:8787/api/target \
  -H 'Content-Type: application/json' \
  -d '{"lat":39.908722,"lon":116.397499,"accuracy":18,"name":"天安门-闭环测试","mode":"derived"}'
# 烧录 + 看空口
python -m platformio run -e esp32s3 -t upload --upload-port COM6
python tools/serial_capture.py --port COM6 --seconds 60 --reset --out docs/run.log
```
