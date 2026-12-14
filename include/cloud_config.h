#pragma once
#include "config.h"

// 设备上报的发射统计（闭环里的"硬件状态"一环：控制面靠它确认设备真的在发）
struct DeviceStats {
  uint32_t wifi_frames = 0;   // 累计成功注入帧数
  uint32_t rounds      = 0;   // 累计轮次数
  uint32_t err         = 0;   // 累计注入失败数
  uint32_t heap        = 0;   // 空闲堆
  uint32_t version     = 0;   // 当前配置版本
  float    target_lat  = 0;
  float    target_lon  = 0;
  char     mode[24]    = "unknown";   // legacy-rotate / ext-adv(N)
};

class CloudConfig {
public:
  // 挂载 LittleFS、加载缓存；返回是否成功读到缓存
  bool begin();

  // 连接 WiFi → 同步 NTP → 拉取（http/https 自动）→ 解析 → 写缓存。
  // stats 非空时，在同一条连接里顺带上报心跳（避免再多一次联网）。
  // 失败时保留缓存并返回 false。无论成败，返回前都会断开 STA（为纯 AP 发射让路）。
  bool fetch(const DeviceStats* stats = nullptr);

  // 单独上报心跳（fetch 已经覆盖常规路径，这里留给手工调试使用）
  bool postHeartbeat(const DeviceStats& stats);

  // secrets.h 是否已填真实凭据（false 时 fetch 不会联网、也不会动射频）
  bool isConfigured() const;

  // 切到内置演示配置（无云端 / 无缓存时使用，保证上电即发射，便于真机自检）
  bool loadDemo();

  // 当前配置（全局 g_config）
  void applyTo(BeaconConfig& out) const;

  // 工具
  static bool parseMac(const char* s, uint8_t out[6]);

private:
  bool loadCache(BeaconConfig& out);
  bool saveCache(const BeaconConfig& cfg);
  bool parseJson(const String& payload, BeaconConfig& out);
  bool connectWiFi();
  bool syncTime();
};

extern CloudConfig g_cloud;
