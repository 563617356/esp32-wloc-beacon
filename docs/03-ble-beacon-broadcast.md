# 模块③ BLE 信标并发广播模块 — 研究报告

## 平台事实（先钉死约束）

| 事实 | 影响 |
|------|------|
| 经典 ESP32 = BLE 4.2，仅 legacy 广播 | AD 数据 **31 字节封顶**；无扩展广播/多广播实例 |
| NimBLE 单广播集 | 无法真正并发多个 iBeacon，只能**时分轮播** |
| Core Spec 广播间隔下限 = 20ms（HCI 0x0020） | 保守取 100ms；进攻性轮播可到 20ms |
| 换随机地址前必须先停广播 | 一次轮换 = stop → set addr → set data → start（原子四步） |
| WiFi 与 BLE 共用 2.4GHz 射频 | 需 `CONFIG_ESP_COEX_SW_COEXIST_ENABLE`（默认开），否则 BLE 广播会被 WiFi 打散 |

> 真正的"并发"只有 ESP32-C3/S3/C6（BLE 5.0）支持，用 NimBLE 多广播实例（multi-adv）同时开 4 个广播集，各用独立随机地址。经典版没有这个能力。

## 时分轮播引擎（本工程实现）

```
每 slot_ms (默认 120ms)：
  advertising->stop();
  NimBLEDevice::setOwnAddr(目标随机静态地址);   // 高两位必须为 11
  NimBLEDevice::setOwnAddrType(BLE_OWN_ADDR_RANDOM);
  构造 iBeacon manufacturer data (25B) → setManufacturerData
  advertising->start();
```

- 每秒最多约 20 次轮换（50ms 周期上限，留余量取 100–120ms）。
- 目标 BLE 设备（如 AirTag/信标）地址高两位为 11（静态随机地址），payload 是 iBeacon/Eddystone 格式。

## iBeacon 数据格式（25 字节 manufacturer data）

```
[0-1]   0x4C 0x00        Apple Company ID (little endian)
[2-3]   0x02 0x15        iBeacon type + length
[4-19]  UUID (16B)
[20-21] Major (big endian)
[22-23] Minor (big endian)
[24]    Measured Power @1m (dBm, 如 -59)
```

`NimBLEBeacon` 类可直接构造：`setManufacturerId(0x004C)` / `setProximityUUID()` / `setMajor()` / `setMinor()` / `setSignalPower()` / `getData()`。

## NimBLE-Arduino 2.x API 注意点

- `NimBLEDevice::setPower(int8_t dbm)` —— 2.x 只收整数 dBm，不再用 `ESP_PWR_LVL_P9` 枚举。
- `NimBLEDevice::setOwnAddr(const uint8_t*)` + `setOwnAddrType(BLE_OWN_ADDR_RANDOM)` —— **先 setOwnAddr 再 setOwnAddrType**。
- 2.x 断连后不再自动重启广播：若开了可连接广播，需 `advertiseOnDisconnect(true)`；纯 beacon（不可连接）不受影响。
- 旧版 1.x 的 `ble_hs_id_set_rnd()` 底层技巧在 2.x 有 C++ API，优先用 API。

## 提升效果的工程建议

1. 控制轮播信标数 ≤10，否则每信标出现间隔过长，手机扫描窗口可能错过。
2. `setScanResponse()` 分离广播包与扫描响应，主广播放关键字段，减少负载。
3. 与 WiFi 同时高强度发射时注意共存：若 BLE 广播变稀，检查 `CONFIG_ESP_COEX_SW_COEXIST_ENABLE`。
4. 若需真并发：迁移到 ESP32-C3/S3 + `BLEMultiAdvertising` 示例（每实例独立地址 + ≤31B legacy 或 BLE5 扩展广播）。

---

## ESP32-S3 真并发实现（本工程已内置）

经典 ESP32 只有 1 个 legacy 广播集；S3 的 BLE 5.0 控制器支持**多实例扩展广播**，可同时维持多个独立地址 + 独立载荷，不再需要"停播再开播"。

### 编译期分支

`include/ble_beacon.h` 用一条宏判定两条路径，源码完全共用：

```cpp
#if defined(CONFIG_BT_NIMBLE_EXT_ADV) && CONFIG_BT_NIMBLE_EXT_ADV
#  define BLE_EXT_ADV 1                       // S3 / C3 / C6
#else
#  define BLE_EXT_ADV 0                       // 经典 ESP32
#endif
```

### S3 路径关键点

接口从 `NimBLEAdvertising` 换成 `NimBLEExtAdvertising`——注意 `NimBLEDevice::getAdvertising()` 在 `CONFIG_BT_NIMBLE_EXT_ADV=1` 时**返回的就是 `NimBLEExtAdvertising*`**，所以两步都要写条件编译，不能用同一个指针类型。

```cpp
NimBLEExtAdvertisement adv;
adv.setLegacyAdvertising(true);   // 关键：iBeacon 必须走 legacy ADV，否则 iOS 的 iBeacon 扫描器看不到
adv.setConnectable(false);
adv.setScannable(false);
adv.setMinInterval(160);          // 100 ms
adv.setMaxInterval(160);
adv.setAddress(NimBLEAddress(addr, BLE_ADDR_RANDOM));   // 每实例独立随机静态地址
adv.setManufacturerData(mfg, 25);                       // 25B iBeacon 载荷

_ext->setInstanceData(instId, adv);   // instId: 0 .. N-1
_ext->start(instId);
```

- `instId` 上限由 `CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES`（IDF Kconfig 默认 1–4）决定，sdkconfig 未定义时 nimconfig 兜底为 1。串口日志 `[BLE] ext-adv(N)` 会打印实测值。
- 单实例 legacy PDU 仍是 31 字节上限，iBeacon 28 字节（3B flags + 25B mfg）刚好塞满，无需 scan response。
- 信标数 > 实例数时，固件按「组」轮换：每 `slot_ms` 切换一组，保证每个信标获得等量空口时间（见 `ble_beacon.cpp` 的 `rotateOnce()`）。
- 地址字节序与经典版保持一致：`addr[5] |= 0xC0` 置静态随机地址标志位，NimBLE 内部按小端存储，扫描器显示为正常 MAC。

### 对比

| 指标 | 经典 ESP32 | ESP32-S3 |
|------|-----------|----------|
| 同刻广播信标数 | 1 | 1–4（实例数） |
| 每信标出现间隔 | `slot_ms` × 信标数（≥120ms×N） | 100 ms（固定周期，与信标数无关） |
| 地址切换开销 | 每次停播/开播 ~10–20 ms | 仅初始化时设置，运行期零开销 |
| iOS 可见性 | 扫描窗口易错过，信号断续 | 连续稳定，行为接近真实 AP |
