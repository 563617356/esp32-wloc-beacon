# WLOC 联动方案 — 研究报告

## 两层模型

WLOC 与 ESP32 解决的是同一个定位问题的不同层：

| 层 | 负责方 | 做什么 | 优点 | 弱点 |
|----|--------|--------|------|------|
| 软件层（结论） | WLOC 代理模块 | 拦截 `gs-loc.apple.com/clls/wloc` 响应，替换 protobuf 里的坐标 | 直接、可控、选点即生效 | iOS 26+ locationd 缓存；GPS 强时可能被忽略 |
| 物理层（证据） | ESP32 三模块 | 广播目标位置的 WiFi BSSID + BLE 信标 | 从源头"制造"位置证据，扫描结果自洽 | 单设备覆盖有限；需知道目标 BSSID |

**联动价值**：当 iOS 扫描到的 BSSID 与 WLOC 返回的坐标指向同一地点时，定位结果更稳定、更不易被缓存/一致性校验推翻。WLOC 负责"给答案"，ESP32 负责"提供证据"。

## 闭环流程

```
1. 用户在 WLOC 选点页 / 快捷指令选目标坐标
        ↓
2. WLOC worker 保存坐标 + 用坐标查询附近 BSSID 集合（数据源见下）
        ↓
3. ESP32 开机/定时 GET /api/config 拉取目标配置
        ↓
4. ESP32 阶段A(STA)拉完断开 → 阶段B(纯AP+BLE)发射信标矩阵
        ↓
5. iOS 扫描到目标 BSSID → 请求 gs-loc.apple.com → WLOC 模块改写坐标
        ↓
6. iOS 得到与射频环境一致的虚拟位置
```

## BSSID 数据源（关键难点）

要让射频层"证据"成立，必须知道目标坐标附近真实存在于 Apple/Google WPS 数据库的 BSSID。可选来源：

| 来源 | 说明 | 合规/可行性 |
|------|------|-------------|
| 实地扫描 CSV | 在目标位置用手机/笔记本扫一批 AP 的 BSSID + RSSI（本工程 `tools/gen_config.py` 支持） | 最可靠，需到现场或委托 |
| WiGle API | 众包 WiFi 位置数据库，按坐标查附近 AP（`?lat&lon`） | 有免费额度，需注册 API key |
| Apple WLOC API 反查 | 已知一个目标附近 BSSID 作种子，请求 API 返回最多约 400 个邻近 BSSID 位置（UMD 研究方法） | 需要种子 BSSID；注意隐私合规 |
| Geoplan / 开放数据集 | 部分城市公开 AP 位置数据 | 覆盖有限 |

> 注意：只伪造 SSID 无效 —— Apple/Google 定位索引的是 **BSSID（MAC）**，不是 SSID。SSID 只用于让扫描结果看起来合理。

## WLOC Worker 侧改动建议

在 WLOC 已部署的 worker 里新增两个路由（见 `web/beacon-config.worker.js`）：

- `GET /api/config` → 返回当前目标配置 JSON（供 ESP32 拉取）。
- `POST /api/config` → 选点页在保存坐标时，把 `{lat, lon, wifi[], ble[]}` 写入 KV。

选点页改造点：在 `wloc-settings/save` 成功回调里，附带把当前目标 + 附近 BSSID `fetch POST` 到 `/api/config`。若只要最小改动，也可以让 ESP32 直接从 KV 读 WLOC 已存的坐标，BSSID 用预置的静态表。

## iOS 26+ 缓存问题（务必注意）

WLOC README 已明确：iOS 26 起 `locationd` 强缓存内存中的定位结果。射频 + 软件都改了也可能不立刻生效，**必须重启设备**清缓存。推荐流程：

1. 选点并储存 → ESP32 拉取并开始发射
2. 飞行模式 → 关定位服务 → 重启设备
3. 关飞行模式（先别开 WiFi）→ 连代理（确认 VPN 图标）→ 开定位服务
4. 打开地图验证

## 验证清单

- [ ] `pio device monitor` 看到 ESP32 成功拉取配置并打印 BSSID 数量
- [ ] 手机 WiFi 扫描（如 WiFiman）能看到配置里的伪造 BSSID
- [ ] nRF Connect 看到轮播的 iBeacon（MAC/UUID/Major/Minor 匹配）
- [ ] 代理模块日志显示 WLOC 响应"已修改"
- [ ] 地图 App 显示目标坐标（iOS 26+ 先重启）
