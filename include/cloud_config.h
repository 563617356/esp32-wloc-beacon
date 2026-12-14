#pragma once
#include "config.h"

class CloudConfig {
public:
  // 挂载 LittleFS、加载缓存；返回是否成功读到缓存
  bool begin();

  // 连接 WiFi → 同步 NTP → HTTPS 拉取 → 解析 → 写缓存。
  // 失败时保留缓存并返回 false。拉取完成后会断开 STA（为纯 AP 发射让路）。
  bool fetch();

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
