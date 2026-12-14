# WLOC 联动方案 — 研究报告（含源码实测修正）

> 本文档前半部分是**实测结论**（对着 `wloc.js` 源码与真机验证得出），
> 记录了两条此前想当然、但经查证是错的假设。设计基于修正后的事实。

---

## 一、先纠正两个错误认知

### 错误认知 1：「ESP32 广播 BSSID → WLOC 用 BSSID 查位置」

**不成立。** 对 WLOC 的响应脚本做全量检索：

```bash
curl -sL https://raw.githubusercontent.com/Yu9191/wloc/refs/heads/main/dist/wloc.js -o wloc.js
grep -o bssid wloc.js | wc -l     # 0
grep -o BSSID wloc.js | wc -l     # 0
grep -oE '\bmac' wloc.js | wc -l  # 0
```

脚本 **只认坐标，不认 BSSID**。它的做法是：把 `/clls/wloc` 的 protobuf 响应解出来，
把所有 location 记录里的经纬度字段原地改写为目标值，然后把改好的字节流原样返回。

它的处理链是（均为压缩后源码里的真实函数名）：

```
Pe(url, response, settings)          主入口：取 bodyBytes → 判断是否 gzip → 判断是否透传
  └─ Ce(u8, target)                  找可改写的帧：先试 [0,2,4,...,16] 这些对齐偏移，失败则逐字节扫描
       └─ Be(bytes, base, target, st) 按帧头拆 [头部 8B][长度 2B][payload][尾部]，改写 payload
            └─ je(payload, ...)      protobuf 字段遍历：fieldNo 2 → 递归子记录；fieldNo 22/24 → 改写坐标
```

### 错误认知 2：「只要设备能看到伪造 BSSID，WLOC 就能把位置改过去」

**也不成立，而且这是更致命的约束。** `Ce()` 在没有任何条目被改写时直接抛错：

```js
// Ce() 收尾
throw new Error("no patchable wloc payload found; " + n.join(" | "));
// Be() 里也是
if (d <= 0 || Le(o, c)) throw ... new Error("frame parsed but no patchable wloc payload at " + t);
```

也就是说：**Apple 必须先真的返回过位置条目，WLOC 才有东西可改。**
如果 iPhone 扫到的全是自造的、Apple 库里不存在的 MAC，Apple 会回一个空结果，
此时 WLOC 既没有坐标可改，也不会替你"凭空造"一条 location 记录 → 定位直接失败。

> 结论：射频面提供的是**让 Apple 回答得出来的输入**，不是"直接决定坐标的输入"。
> WLOC 的补丁是**覆盖**，不是**注入**。

---

## 二、由此得出的正确模型：控制面耦合（不是数据面耦合）

```
                 ┌──────────────────────────────┐
                 │  控制面（唯一真值：目标坐标）   │
                 │  Worker / 本地 dev-server     │
                 └───────┬──────────────┬───────┘
           /api/config   │              │  /api/wloc-settings
     （BSSID 组/信道/功率）│              │  （longitude/latitude/accuracy）
                         ▼              ▼
              ┌────────────────┐   ┌────────────────────┐
              │ ESP32 射频面    │   │ WLOC 软件面         │
              │ WiFi + BLE 注入 │   │ 改写 /clls/wloc 坐标 │
              └────────────────┘   └────────────────────┘
                         │              │
                         └──────┬───────┘
                                ▼
                    iPhone：扫到射频 → 请求 Apple → 坐标被覆盖
```

一个坐标同时决定两件事，避免"选点页写了一套坐标、设备还在发另一套"的错位。
**这是本工程真正实现并可验证的耦合点。**

## 三、两种模式（面板里可选，API 里是 `mode` 字段）

| 模式 | BSSID 来源 | 位置由谁给出 | 是否需要代理 | 适用 |
|------|-----------|-------------|-------------|------|
| `derived`（默认） | 由坐标哈希派生，**Apple 库里不存在** | WLOC 改写 | **必须**，且设备要同时看到 ≥1 个 Apple 已知的真实 AP | 实验室验证、室内 |
| `imported` | 导入目标区域**真实** AP 的 BSSID/信道/RSSI | Apple 自己的库 | 可选 | 想"不依赖代理"或做一致性对比 |

`derived` 模式的派生是确定性的：同一坐标永远得到同一组 BSSID/SSID/信道
（`seedOf()` = FNV-1a(lat,lon) → mulberry32），这样 iPhone 反复扫描看到的
"微波环境"是稳定的，不会因为热点跳变导致定位抖动。

## 四、闭环流程（可执行）

```
1. 打开控制面板（本地 http://localhost:8787/ 或云端 Worker 域名）
        ↓
2. 填目标坐标 → 点「下发到双端」
   POST /api/target  {lat,lon,accuracy,name,mode[,wifi[]]}
        ↓
3. 同一次请求里，服务端同时算出：
   · ESP32 要发的 BSSID 组（+BLE 组）      -> GET /api/config
   · 要写进代理的 {longitude,latitude}     -> GET /api/wloc-settings
        ↓
4. ESP32 周期同步（默认 2 分钟）：
   STA 连 WiFi → GET /api/config → POST /api/heartbeat → 断开 → 重建纯 AP+Ble 发射
        ↓
5. iPhone 侧让 WLOC 生效：
   代理开着，然后在 Safari 打开面板给的「一键生效链接」：
   https://gs-loc.apple.com/wloc-settings/save?lon=<经度>&lat=<纬度>
   （WLOC 的 settings 规则会拦截这个请求并落盘，不需要快捷指令）
        ↓
6. iOS 26+ 重启设备清 locationd 缓存 → 打开地图验证
```

## 五、接口清单

| 方法 | 路径 | 作用 |
|------|------|------|
| GET | `/` | 控制面板（含设备状态、生成一键生效链接） |
| GET | `/api/status` | 目标 + 设备心跳 + 派生出的射频组 |
| POST | `/api/target` | 设置目标坐标，同时刷新两面的参数 |
| GET | `/api/config` | ESP32 拉取的注入配置 |
| POST | `/api/heartbeat` | 设备上报发射统计（帧数/错误/堆/模式） |
| GET | `/api/wloc-settings` | 需要写入代理持久化存储的坐标 |
| GET | `/api/apply-link` | `gs-loc.apple.com/wloc-settings/save?...` 链接 |
| POST | `/api/reset` | 清除目标与心跳 |

源码：`web/wloc-beacon.worker.js`（Cloudflare Worker 与本地服务共用同一份 handler）。

## 六、BSSID 从哪来（`imported` 模式的数据源）

| 来源 | 说明 | 合规/可行性 |
|------|------|-------------|
| 实地扫描 CSV | 在目标位置扫一批 AP 的 BSSID + RSSI（`tools/gen_config.py --scan`） | 最可靠 |
| WiGle API | 众包 WiFi 位置库，按 `?lat&lon` 查附近 AP | 有免费额度，需 key |
| Apple WLOC 反查 | 用一个种子 BSSID 请求，返回邻近 BSSID（UMD 研究方法） | 需种子；注意合规 |

> 只伪造 SSID 无效 —— 索引的是 **BSSID(MAC)**。SSID 只影响"看起来是否合理"。

## 七、iOS 26+ 缓存（务必注意）

WLOC README：iOS 26 起 `locationd` 会强缓存内存里的定位结果，改了坐标也可能不立刻生效。
**必须重启设备**，飞行模式/关定位服务都不够。推荐：

1. 面板下发坐标 → 确认设备心跳在线、射频在发
2. 手机点「一键生效链接」（代理需开着）
3. 飞行模式 → 关定位服务 → 重启设备
4. 关飞行模式（先别开 WiFi）→ 连代理（确认 VPN 图标）→ 开定位服务
5. 打开地图验证

## 八、验证清单

服务端（已自动化，`node tools/test_worker.mjs`，62 项全过）：

- [x] 同坐标派生出完全相同的 BSSID 组；不同坐标不同
- [x] `/api/config` 每个字段都能被固件 `parseJson` 接受（MAC/信道/SSID 长度/数量上限/version 落在 uint32 内）
- [x] 坐标下发 → 配置 → 心跳 → 状态 全链路流转
- [x] `/api/wloc-settings` 与 `/api/apply-link` 的经纬度与目标一致
- [x] `imported` 模式：缺 BSSID 被拒、非法 MAC 被过滤、信道字符串归一化

设备侧：

- [x] 串口打印 `[MAIN] secrets.h 未填真实凭据 → 纯本地发射模式`（占位凭据不打网络）
- [ ] 填真实 WiFi 后：`[CFG] fetched v...` + `[CFG] heartbeat ok: frames=...`
- [ ] 面板「设备状态」显示在线、帧数持续增长
- [ ] 手机 WiFi 列表能看到配置里的 BSSID
- [ ] 代理日志出现 `[wloc] 目标坐标: ... patched=N`（`patched` 为 0 或报 `no patchable wloc payload` 说明 Apple 没返回位置，需保持 ≥1 个已知 AP 在射程内）
- [ ] 地图显示目标坐标（iOS 26+ 先重启）

## 九、安全边界

- 仅用于自有设备的定位原理验证与开发调试；不要用于欺骗第三方系统或他人设备。
- 本地 `dev-server.mjs` 只监听局域网、无 TLS，**不要暴露到公网**；云端部署请设置 `PANEL_TOKEN` / `DEVICE_TOKEN`。
- `secrets.h`（WiFi 凭据）已在 `.gitignore`，不会进仓库。
