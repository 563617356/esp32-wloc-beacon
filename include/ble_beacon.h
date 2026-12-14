#pragma once
#include "config.h"
#include <NimBLEDevice.h>

/**
 * BLE 信标广播器 —— 双路径实现
 *
 *  1) ESP32 经典版（BLE 4.2，无扩展广播）：只有一个广播集，
 *     只能「停播 → 换随机地址 → 换载荷 → 开播」时分轮播。
 *
 *  2) ESP32-S3 / C3 / C6（BLE 5.0，CONFIG_BT_NIMBLE_EXT_ADV=1）：
 *     使用 NimBLEExtAdvertising 多实例，每个实例独立地址 + 独立载荷，
 *     可真正并行广播多个 iBeacon。
 *
 * 编译期自动选择，无需改代码。
 */
#if defined(CONFIG_BT_NIMBLE_EXT_ADV) && CONFIG_BT_NIMBLE_EXT_ADV
#  define BLE_EXT_ADV 1
#  ifndef CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES
#    define CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES 1
#  endif
#  define BLE_MAX_INSTANCES CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES
#else
#  define BLE_EXT_ADV 0
#  define BLE_MAX_INSTANCES 1
#endif

class BleBeaconBroadcaster {
public:
  bool begin(const BeaconConfig& cfg);

  // 轮播推动（两条路径都必须周期调用）：
  //   经典版 → 换地址 + 换载荷重新开播
  //   BLE5    → 并发实例已全部开播；若信标数 > 实例数，按 slot 轮换实例内容
  void rotateOnce(const BeaconConfig& cfg);

  void stop();

  // "ext-adv(N)" 或 "legacy-rotate"
  const char* modeName() const;

  // 自检统计：累计轮播切换次数 / 当前生效的地址数
  uint32_t rotations = 0;
  uint8_t  activeInstances = 0;

private:
  // 组 iBeacon manufacturer data（25 字节），返回长度
  static uint8_t buildMfgData(const BleBeacon& b, uint8_t* mfg);

#if BLE_EXT_ADV
  bool startInstance(uint8_t instId, const BleBeacon& b);
  NimBLEExtAdvertising* _ext = nullptr;
#else
  void setBeaconPayload(const BleBeacon& b);
  void setRandomStaticAddr(const uint8_t mac[6]);
  NimBLEAdvertising* _adv = nullptr;
#endif

  uint8_t  _idx = 0;      // 当前轮播索引
  uint32_t _lastRotate = 0;
  bool     _started = false;
};

extern BleBeaconBroadcaster g_ble;
