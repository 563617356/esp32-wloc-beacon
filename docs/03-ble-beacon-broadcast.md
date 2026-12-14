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

---

## 实测结论：Arduino 预编译库下的 S3 限制（重要）

在 `esp32s3` 环境实测（PlatformIO 6.2.0 + espressif32 8.0.0 + Arduino-ESP32 3.3.12 / IDF 5.5.5）后发现：

```
$ grep -n "NIMBLE_EXT_ADV" ~/.platformio/packages/framework-arduinoespressif32-esp32s3-libs/sdkconfig
CONFIG_SOC_BLE_50_SUPPORTED=y
CONFIG_BT_NIMBLE_ENABLED=y
CONFIG_BT_NIMBLE_50_FEATURE_SUPPORT=y
# CONFIG_BT_NIMBLE_EXT_ADV is not set      ← 关键
```

并且在预编译 `libbt.a` 中检索不到任何 `ble_gap_ext_adv_*` 符号（`ble_gap_adv_start` 等 legacy 符号正常存在）。也就是说：

- 芯片（S3）**硬件支持** BLE5 多实例扩展广播；
- 但 Arduino 官方发布的**预编译 NimBLE 主机栈关闭了 `BT_NIMBLE_EXT_ADV`**；
- 因此 `esp32s3` 环境编译出的固件日志是 `[BLE] legacy-rotate`，仍走时分轮播。
- 只加 `-DCONFIG_BT_NIMBLE_EXT_ADV=1` 是**无效的**：`nimconfig.h` 会先 `#undef` 再从 `MYNEWT_VAL_BLE_EXT_ADV` 取值，且 libbt.a 里没有对应实现，改宏只会在链接阶段失败。

### 要真正开启，只有两条路

| 方案 | 做法 | 代价 |
|------|------|------|
| **A. Arduino 作为 IDF 组件** | `framework = arduino, espidf` + 项目根目录 `sdkconfig.defaults` 写入 `CONFIG_BT_NIMBLE_EXT_ADV=y`、`CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES=4`、`CONFIG_AUTOSTART_ARDUINO=y`、`CONFIG_FREERTOS_HZ=1000` | 首次全量编译 IDF 组件，耗时显著（本机约 1–2 小时）；代码层无需改动，`BLE_EXT_ADV` 分支自动生效 |
| **B. 纯 ESP-IDF** | `framework = espidf`，`idf.py menuconfig` → Component config ▸ Bluetooth ▸ NimBLE ▸ Enable extended advertising | 要重写 WiFi/HTTP/Serial 为 IDF API，工程量最大 |

`platformio.ini` 中已预留被注释的 `[env:esp32s3-idf]` 与 `sdkconfig.defaults.s3`，需要真并发时按注释启用即可。

---

## 真机实测修正：BLE 轮播不能被 WiFi 发射阻塞

S3 实测发现 BLE 轮播从设计的 ~8 次/秒掉到 **1 次/秒**，4 个 iBeacon 每个 4 秒才轮到一次，扫描端几乎抓不到。

原因不在 NimBLE，而在**驱动位置**：`transmitRound()` 是阻塞式的（为了把 WiFi 帧在整秒内均匀铺开，内部有一串 `delay()`），
主循环 `loop()` 因此每约 1 秒才转一圈，顺带调用的 `g_ble.rotateOnce()` 自然只有 1 次/秒。

修复：把 BLE 轮播挪到独立 FreeRTOS 任务。

```cpp
static void bleRotateTask(void*) {
  for (;;) {
    if (emitStarted) g_ble.rotateOnce(g_config);   // 内部按 slot_ms 自限速
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}
// setup() 末尾：
xTaskCreatePinnedToCore(bleRotateTask, "bleRot", 4096, nullptr, 1, nullptr, 0);
```

同时把演示配置的 `slot_ms` 从 120 ms 提到 **300 ms**：legacy 轮播每次"停播→换地址→开播"有 10–20 ms 开销，
120 ms 驻留只够发 1 个 adv 包，300 ms 能发 3 个，iOS/Android 扫描窗口才抓得稳。

实测：`rot = 19/5s ≈ 3.2–3.4 次/秒`（4 个信标 / 300 ms 正好对上），堆稳定 157 KB 无泄漏。

| 指标 | 修正前 | 修正后 |
|------|--------|--------|
| 轮播频率 | 1 次/秒 | 3.2–3.4 次/秒 |
| 每 iBeacon 重现周期 | 4 s | 1.2 s |
| 每 slot adv 包数（100 ms 间隔） | ~1 | ~3 |

> 注意：`slot_ms` 现在的语义是**BLE 每个信标的驻留时长**；WiFi 侧已改为按 `frames_per_ap` 在整秒内均匀铺开，不再用它。
