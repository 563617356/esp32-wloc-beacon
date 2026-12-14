#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

// ---------- 诊断开关 ----------
// 1 = 真机空口诊断：开一个真实 softAP "REALAP-TEST"（信道 6，正常信标）+ 伪造注入也钉在信道 6。
//     扫描端若能同时看到 REALAP-TEST 与 DEMO 网络 → 注入链路通；
//     只看到 REALAP-TEST → 注入帧没出去。
// 0 = 正常发射（按配置逐信道轮换）
#define DIAG_MODE 0

// ---------- 容量上限（静态分配，避免堆碎片） ----------
#define MAX_WIFI_APS   24
#define MAX_BLE_BEACONS 16
#define MAX_SSID_LEN   32

// ---------- 目标配置结构 ----------
struct WifiAp {
  uint8_t  bssid[6];
  char     ssid[MAX_SSID_LEN + 1];
  uint8_t  channel;      // 1..13
  int8_t   rssi;         // 目标接收信号强度 (dBm, 负值)
  bool     wpa2;         // 是否带 RSN IE
};

struct BleBeacon {
  uint8_t  mac[6];
  char     uuid[37];     // "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX"
  uint16_t major;
  uint16_t minor;
  int8_t   power;        // measured power @1m
};

struct TxConfig {
  int8_t   wifi_power_dbm = 12;   // 发射功率
  int8_t   ble_power_dbm  = 0;
  uint16_t slot_ms        = 120;  // BLE 轮播 / WiFi 每 BSSID 驻留
  uint16_t frames_per_ap  = 6;    // 每个 BSSID 每秒发几个 beacon（在整秒内均匀铺开，别挤成一阵）
};

struct ScheduleConfig {
  bool wifi_on     = true;
  bool ble_on      = true;
  uint8_t duty_pct = 100;         // 占空比
};

struct BeaconConfig {
  uint32_t version     = 0;
  uint64_t updated_at  = 0;
  float    target_lat  = 0;
  float    target_lon  = 0;
  uint16_t accuracy_m  = 25;
  uint8_t  wifi_count  = 0;
  uint8_t  ble_count   = 0;
  WifiAp     wifi[MAX_WIFI_APS];
  BleBeacon  ble[MAX_BLE_BEACONS];
  TxConfig     tx;
  ScheduleConfig schedule;

  bool valid() const { return wifi_count > 0 || ble_count > 0; }
};

// ---------- 全局状态 ----------
extern BeaconConfig g_config;
extern volatile bool g_config_updated;   // 拉取到新配置时置位
