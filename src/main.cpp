/**
 * ESP32 × WLOC 定位研究平台
 * 状态机：拉取配置(STA) → 断开 → 信标发射(纯AP + BLE) → 定时重新拉取
 *
 * 合法使用声明：仅用于自有设备的定位原理验证 / 开发调试。
 */
#include <Arduino.h>
#include <WiFi.h>
#include "config.h"
#include "cloud_config.h"
#include "wifi_beacon.h"
#include "ble_beacon.h"
#include "secrets.h"

static unsigned long lastFetch = 0;
static unsigned long lastRound = 0;
static unsigned long lastStat  = 0;
static bool emitStarted = false;
static bool netConfigured = false;

// 同步周期：拉配置 + 上报心跳（默认 2 分钟；老 secrets.h 只有 FETCH_INTERVAL_MS 时沿用）
#ifndef SYNC_INTERVAL_MS
#  ifdef FETCH_INTERVAL_MS
#    define SYNC_INTERVAL_MS FETCH_INTERVAL_MS
#  else
#    define SYNC_INTERVAL_MS (2 * 60 * 1000)
#  endif
#endif

// 汇总发射状态，上报给控制面（控制面靠它确认设备"真的在发"，而不只是配置下发了）
static DeviceStats makeStats() {
  DeviceStats s;
  s.wifi_frames = g_wifi.txFrames;
  s.rounds      = g_wifi.txRounds;
  s.err         = g_wifi.txErrors;
  s.heap        = ESP.getFreeHeap();
  s.version     = g_config.version;
  s.target_lat  = g_config.target_lat;
  s.target_lon  = g_config.target_lon;
  snprintf(s.mode, sizeof(s.mode), "%s", g_ble.modeName());
  return s;
}

// BLE 轮播独立任务：WiFi 信标发射是阻塞式（整秒铺开），若放在主循环里驱动，
// BLE 只能跟着每秒轮换一次，iBeacon 可见率极低。这里用独立任务按 slot_ms 精确轮换。
static void bleRotateTask(void*) {
  for (;;) {
    if (emitStarted) g_ble.rotateOnce(g_config);
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// 把"这一版配置要发的射频组"逐条打到串口，便于与面板 /api/config 逐字节对账。
static void dumpPlan() {
  Serial.printf("[PLAN] v%lu target=(%.5f,%.5f) wifi=%u ble=%u\n",
                (unsigned long)g_config.version, g_config.target_lat, g_config.target_lon,
                g_config.wifi_count, g_config.ble_count);
  for (uint8_t i = 0; i < g_config.wifi_count; i++) {
    const WifiAp &a = g_config.wifi[i];
    Serial.printf("[PLAN]   ap%-2u %02X:%02X:%02X:%02X:%02X:%02X ch%-2u %4d dBm %-4s %s\n",
                  i + 1, a.bssid[0], a.bssid[1], a.bssid[2], a.bssid[3], a.bssid[4], a.bssid[5],
                  a.channel, a.rssi, a.wpa2 ? "wpa2" : "open", a.ssid);
  }
  for (uint8_t i = 0; i < g_config.ble_count; i++) {
    const BleBeacon &b = g_config.ble[i];
    Serial.printf("[PLAN]   ble%-2u %02X:%02X:%02X:%02X:%02X:%02X major=%u minor=%u %s\n",
                  i + 1, b.mac[0], b.mac[1], b.mac[2], b.mac[3], b.mac[4], b.mac[5],
                  b.major, b.minor, b.uuid);
  }
}

void startEmit() {
  dumpPlan();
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

// 一次同步周期：拉配置（内含心跳上报）→ 无条件重建发射器。
// 关键：fetch() 末尾会 WiFi.mode(WIFI_OFF)，AP 随之消失；原实现在"网络失败"分支
// 不重建发射器，导致一次拉取失败就让信标永久停发。这里无论成败都重建。
static void syncCycle() {
  if (!netConfigured) return;              // 未填凭据：不联网，也不动射频
  DeviceStats st = makeStats();
  bool updated = g_cloud.fetch(&st);

  if (!g_config.valid() && !g_cloud.loadDemo()) {
    Serial.println("[MAIN] 同步后仍无可用配置");
    return;
  }
  stopEmit();
  startEmit();

  if (updated) g_config_updated = false;    // 配置已应用到发射器
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== ESP32-WLOC Beacon Research Platform ===");

#if DIAG_MODE
  // 射频自检 1：STA 扫描，证明接收链路正常（能看到周边真实 AP 才算射频就绪）
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(200);
  int n = WiFi.scanNetworks();
  Serial.printf("[DIAG] RX scan: %d networks\n", n);
  for (int i = 0; i < n && i < 8; i++) {
    Serial.printf("  %-22s %4d dBm  ch%-2u  %s\n",
                  WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i),
                  WiFi.BSSIDstr(i).c_str());
  }
  WiFi.scanDelete();
  WiFi.mode(WIFI_OFF);
  delay(100);
#endif

  // 1) 加载缓存（断网也能发射）
  bool hasCache = g_cloud.begin();
  netConfigured = g_cloud.isConfigured();

  // 2) 拉取云端配置（内含心跳上报）；成功会断开 STA
  bool fresh = false;
  if (netConfigured) {
    DeviceStats st = makeStats();
    fresh = g_cloud.fetch(&st);
  } else {
    Serial.println("[MAIN] secrets.h 未填真实凭据 → 纯本地发射模式（不会拉云端）");
  }
  if (!fresh && !hasCache) {
    // 3) 兜底：内置演示配置，保证上电就能验证射频发射
    if (g_cloud.loadDemo()) Serial.println("[MAIN] 使用内置演示配置（DEMO）");
    else Serial.println("[MAIN] no config available, waiting for next sync cycle");
  }

  // 4) 启动发射
  if (g_config.valid()) startEmit();
  lastFetch = millis();
  lastStat  = millis();

  // 5) BLE 轮播交给独立任务（core 0），不受 WiFi 阻塞影响
  xTaskCreatePinnedToCore(bleRotateTask, "bleRot", 4096, nullptr, 1, nullptr, 0);
}

void loop() {
  unsigned long now = millis();

  // 定时同步：拉配置 + 上报心跳 + 重建发射器（fetch 会切走射频，必须重建）
  if (now - lastFetch >= SYNC_INTERVAL_MS) {
    lastFetch = now;
    Serial.println("[MAIN] sync cycle ...");
    syncCycle();
  }

  // 自检心跳：每 5 秒报告累计发射量，便于无扫描器时也能确认射频在工作
  if (now - lastStat >= 5000) {
    lastStat = now;
    Serial.printf("[STAT] wifi frames=%lu rounds=%lu err=%lu | ble %s rot=%lu inst=%u | heap=%u\n",
                  (unsigned long)g_wifi.txFrames, (unsigned long)g_wifi.txRounds,
                  (unsigned long)g_wifi.txErrors,
                  g_ble.modeName(), (unsigned long)g_ble.rotations,
                  g_ble.activeInstances, (unsigned)ESP.getFreeHeap());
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
      // BLE 轮播已由 bleRotateTask 驱动，这里不再调用
    } else if (!g_config.schedule.ble_on) {
      g_ble.stop();
    }
  }

  yield();
}
