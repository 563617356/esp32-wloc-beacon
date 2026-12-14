#pragma once
#include "config.h"
#include <esp_wifi.h>

class WifiBeaconMatrix {
public:
  bool begin(const BeaconConfig& cfg);

  // 发射一轮：按配置里的 BSSID 逐个切信道 + 注入 beacon 帧。
  // 每轮结束返回，由 loop 控制下一轮节奏（占空比）。
  void transmitRound(const BeaconConfig& cfg);

  void stop();

  // 累计注入的 beacon 帧数（自检用）
  uint32_t txFrames  = 0;
  uint32_t txRounds  = 0;
  uint32_t txErrors  = 0;

private:
  // 构造 802.11 beacon 管理帧到 buf，返回长度
  size_t buildBeaconFrame(const WifiAp& ap, uint8_t* buf, size_t cap, uint16_t seq);

  uint16_t _seq = 0;
  bool     _started = false;
  uint8_t  _forceCh = 0;   // 诊断模式：把注入帧钉在固定信道（0 = 不强制）
};

extern WifiBeaconMatrix g_wifi;
