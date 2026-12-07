/**
 * ESP32 × WLOC 定位研究平台
 * 状态机：拉取配置(STA) → 断开 → 信标发射(纯AP + BLE) → 定时重新拉取
 *
 * 合法使用声明：仅用于自有设备的定位原理验证 / 开发调试。
 */
#include <Arduino.h>
#include "config.h"
#include "cloud_config.h"
#include "wifi_beacon.h"
#include "ble_beacon.h"
#include "secrets.h"

static unsigned long lastFetch = 0;
static unsigned long lastRound = 0;
static bool emitStarted = false;

void startEmit() {
  if (g_config.schedule.wifi_on && g_config.wifi_count > 0) g_wifi.begin(g_config);
  if (g_config.schedule.ble_on && g_config.ble_count > 0)  g_ble.begin(g_config);
  emitStarted = true;
  Serial.printf("[MAIN] emitting: wifi=%s ble=%s\n",
                g_config.schedule.wifi_on ? "ON" : "OFF",
                g_config.schedule.ble_on ? "ON" : "OFF");
}

void stopEmit() {
  g_ble.stop();
  g_wifi.stop();
  emitStarted = false;
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== ESP32-WLOC Beacon Research Platform ===");

  // 1) 加载缓存（断网也能发射）
  bool hasCache = g_cloud.begin();

  // 2) 拉取云端配置（成功会断开 STA）
  bool fresh = g_cloud.fetch();
  if (!fresh && !hasCache) {
    Serial.println("[MAIN] no config available, waiting for next fetch cycle");
  }

  // 3) 启动发射
  if (g_config.valid()) startEmit();
  lastFetch = millis();
}

void loop() {
  unsigned long now = millis();

  // 定时重新拉取配置：短暂停止发射 → STA 拉取 → 重新发射
  if (now - lastFetch >= FETCH_INTERVAL_MS) {
    Serial.println("[MAIN] refresh config...");
    stopEmit();
    if (g_cloud.fetch() && g_config.valid()) {
      // 配置更新后重启发射器以应用新参数
      startEmit();
    } else {
      startEmit(); // 用缓存继续发射
    }
    lastFetch = millis();
  }

  // 发射循环：WiFi 每 1s 一轮 + BLE 每个 slot 轮播
  if (emitStarted) {
    // 占空比：duty_pct<100 时按比例在每秒内跳过后半段
    bool inDutyWindow = true;
    if (g_config.schedule.duty_pct < 100) {
      uint16_t onMs = (1000 * g_config.schedule.duty_pct) / 100;
      inDutyWindow = (now % 1000) < onMs;
    }

    if (inDutyWindow) {
      if (now - lastRound >= 1000) {
        g_wifi.transmitRound(g_config);
        lastRound = now;
      }
      g_ble.rotateOnce(g_config);
    } else if (!g_config.schedule.ble_on) {
      g_ble.stop();
    }
  }

  yield();
}
