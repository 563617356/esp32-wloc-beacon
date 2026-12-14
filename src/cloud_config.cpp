#include "cloud_config.h"
#include "secrets.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <time.h>

BeaconConfig g_config;
volatile bool g_config_updated = false;
CloudConfig g_cloud;

static const char* CACHE_PATH = "/config.json";

// ---- HTTP(S) 通用连接 ---------------------------------------------------------
// 本地闭环（node web/dev-server.mjs）走 http://，Cloudflare Worker 走 https://，
// 两者共用同一套拉取/心跳代码，便于不上云也能端到端验证。
namespace {
bool isHttpsUrl(const char* url) { return strncmp(url, "https://", 8) == 0; }

struct HttpCtx {
  WiFiClientSecure secure;
  WiFiClient       plain;
  HTTPClient       http;

  bool begin(const char* url) {
    if (isHttpsUrl(url)) {
      secure.setInsecure();   // 研究环境：跳过证书固定；生产建议 setCACert()
      return http.begin(secure, url);
    }
    return http.begin(plain, url);
  }
};
}  // namespace


bool CloudConfig::parseMac(const char* s, uint8_t out[6]) {
  if (!s) return false;
  uint8_t b = 0; int n = 0; bool hi = true;
  for (const char* p = s; *p && n < 6; ++p) {
    char c = *p;
    if (c == ':' || c == '-' || c == ' ') continue;
    uint8_t v;
    if      (c >= '0' && c <= '9') v = c - '0';
    else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
    else return false;
    if (hi) { b = v << 4; hi = false; }
    else    { out[n++] = b | v; hi = true; }
  }
  return n == 6;
}

bool CloudConfig::begin() {
  if (!LittleFS.begin(false)) {
    if (!LittleFS.begin(true)) Serial.println("[CFG] LittleFS mount failed");
  }
  BeaconConfig cached;
  if (loadCache(cached)) {
    g_config = cached;
    Serial.printf("[CFG] cache loaded: v%lu, wifi=%d ble=%d\n",
                  (unsigned long)g_config.version, g_config.wifi_count, g_config.ble_count);
    return true;
  }
  return false;
}

bool CloudConfig::loadCache(BeaconConfig& out) {
  if (!LittleFS.exists(CACHE_PATH)) return false;
  File f = LittleFS.open(CACHE_PATH, "r");
  if (!f) return false;
  String payload = f.readString();
  f.close();
  return parseJson(payload, out);
}

bool CloudConfig::saveCache(const BeaconConfig& cfg) {
  // 用 ArduinoJson 重新序列化（简单起见，直接保存原始 payload 在 fetch 里另存）
  // 这里用占位实现：实际序列化在 fetch() 中完成。
  return true;
}

bool CloudConfig::connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  WiFi.setAutoReconnect(true);
  Serial.print("[CFG] WiFi connecting");
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(400); Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("[CFG] connected: %s\n", WiFi.localIP().toString().c_str());
    return true;
  }
  Serial.println("[CFG] WiFi connect FAILED");
  return false;
}

bool CloudConfig::syncTime() {
  configTime(0, 0, NTP_SERVER);
  Serial.print("[CFG] NTP sync");
  unsigned long start = millis();
  while (time(nullptr) < 1700000000ULL && millis() - start < 10000) {
    delay(300); Serial.print(".");
  }
  Serial.println();
  return time(nullptr) >= 1700000000ULL;
}

bool CloudConfig::parseJson(const String& payload, BeaconConfig& out) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.printf("[CFG] JSON parse error: %s\n", err.c_str());
    return false;
  }

  BeaconConfig tmp;
  tmp.version    = doc["version"] | 0;
  tmp.updated_at = doc["updated_at"] | 0;
  tmp.target_lat = doc["target"]["lat"] | 0.0f;
  tmp.target_lon = doc["target"]["lon"] | 0.0f;
  tmp.accuracy_m = doc["target"]["accuracy"] | 25;

  JsonArray wa = doc["wifi"];
  tmp.wifi_count = 0;
  for (JsonObject o : wa) {
    if (tmp.wifi_count >= MAX_WIFI_APS) break;
    WifiAp& ap = tmp.wifi[tmp.wifi_count];
    const char* mac = o["bssid"] | "";
    if (!parseMac(mac, ap.bssid)) continue;
    strlcpy(ap.ssid, o["ssid"] | "", sizeof(ap.ssid));
    ap.channel = o["channel"] | 6;
    if (ap.channel < 1 || ap.channel > 13) ap.channel = 6;
    ap.rssi = o["rssi"] | -50;
    const char* auth = o["auth"] | "";
    ap.wpa2 = (strcasecmp(auth, "wpa2") == 0) || (strcasecmp(auth, "wpa3") == 0);
    tmp.wifi_count++;
  }

  JsonArray ba = doc["ble"];
  tmp.ble_count = 0;
  for (JsonObject o : ba) {
    if (tmp.ble_count >= MAX_BLE_BEACONS) break;
    BleBeacon& b = tmp.ble[tmp.ble_count];
    const char* mac = o["mac"] | "";
    if (!parseMac(mac, b.mac)) continue;
    strlcpy(b.uuid, o["uuid"] | "", sizeof(b.uuid));
    b.major = o["major"] | 0;
    b.minor = o["minor"] | 0;
    b.power = o["power"] | -59;
    tmp.ble_count++;
  }

  tmp.tx.wifi_power_dbm = doc["tx"]["wifi_power_dbm"] | 12;
  tmp.tx.ble_power_dbm  = doc["tx"]["ble_power_dbm"]  | 0;
  tmp.tx.slot_ms        = doc["tx"]["slot_ms"]        | 120;
  tmp.tx.frames_per_ap  = doc["tx"]["frames_per_ap"]  | 6;
  tmp.schedule.wifi_on  = doc["schedule"]["wifi_on"]  | true;
  tmp.schedule.ble_on   = doc["schedule"]["ble_on"]   | true;
  tmp.schedule.duty_pct = doc["schedule"]["duty_cycle"] | 100;

  if (!tmp.valid()) {
    Serial.println("[CFG] config has no valid AP/BLE entries");
    return false;
  }
  out = tmp;
  return true;
}

bool CloudConfig::isConfigured() const {
  return strcmp(WIFI_SSID, "YOUR_WIFI_SSID") != 0 &&
         strncmp(CONFIG_URL, "https://YOUR-WORKER", 18) != 0;
}

bool CloudConfig::fetch(const DeviceStats* stats) {
  // secrets.h 还是占位凭据时不联网（避免每次开机白等 15 秒）
  if (!isConfigured()) {
    Serial.println("[CFG] secrets.h 为占位凭据，跳过云端拉取");
    return false;
  }
  if (!connectWiFi()) return false;
  syncTime();  // 失败也继续尝试（部分服务器不严格校时）

  bool ok = false;
  HttpCtx ctx;
  if (!ctx.begin(CONFIG_URL)) {
    Serial.printf("[CFG] http.begin failed: %s\n", CONFIG_URL);
  } else {
    ctx.http.addHeader("Content-Type", "application/json");
    ctx.http.addHeader("X-Device-Token", DEVICE_TOKEN);
    ctx.http.setTimeout(12000);

    int code = ctx.http.GET();
    if (code == 200) {
      String payload = ctx.http.getString();
      BeaconConfig fresh;
      if (parseJson(payload, fresh)) {
        g_config = fresh;
        // 写缓存（保存原始 JSON）
        File f = LittleFS.open(CACHE_PATH, "w");
        if (f) { f.print(payload); f.close(); }
        ok = true;
        g_config_updated = true;
        Serial.printf("[CFG] fetched v%lu: wifi=%d ble=%d target=(%.5f,%.5f)\n",
                      (unsigned long)g_config.version, g_config.wifi_count, g_config.ble_count,
                      g_config.target_lat, g_config.target_lon);
      }
    } else {
      Serial.printf("[CFG] HTTP %d\n", code);
    }
    ctx.http.end();
  }

  // 心跳复用本次已建立的 WiFi 连接，不再额外拨一次（省时、少打断发射）
  if (stats) postHeartbeat(*stats);

  // 断开 STA，为纯 AP 信标发射让路（避免 AP+STA 同信道约束）
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(100);

  return ok;
}

bool CloudConfig::postHeartbeat(const DeviceStats& st) {
  if (strncmp(HEARTBEAT_URL, "http", 4) != 0) return false;

  JsonDocument doc;
  doc["id"]           = DEVICE_ID;
  doc["ts"]           = (uint32_t)(millis() / 1000);
  doc["version"]      = st.version;
  doc["mode"]         = st.mode;
  doc["wifi_frames"]  = st.wifi_frames;
  doc["rounds"]       = st.rounds;
  doc["err"]          = st.err;
  doc["heap"]         = st.heap;
  doc["target_lat"]   = st.target_lat;
  doc["target_lon"]   = st.target_lon;

  String body;
  serializeJson(doc, body);

  HttpCtx ctx;
  if (!ctx.begin(HEARTBEAT_URL)) {
    Serial.printf("[CFG] heartbeat begin failed: %s\n", HEARTBEAT_URL);
    return false;
  }
  ctx.http.addHeader("Content-Type", "application/json");
  ctx.http.addHeader("X-Device-Token", DEVICE_TOKEN);
  ctx.http.setTimeout(8000);

  int code = ctx.http.POST(body);
  ctx.http.end();

  bool ok = (code == 200 || code == 201 || code == 204);
  if (ok) {
    Serial.printf("[CFG] heartbeat ok: frames=%lu err=%lu mode=%s heap=%lu\n",
                  (unsigned long)st.wifi_frames, (unsigned long)st.err, st.mode,
                  (unsigned long)st.heap);
  } else {
    Serial.printf("[CFG] heartbeat HTTP %d\n", code);
  }
  return ok;
}

void CloudConfig::applyTo(BeaconConfig& out) const { out = g_config; }

// 内置演示配置：无云 / 无缓存时上电即发射，用于真机自检（射频是否真的发出去）
bool CloudConfig::loadDemo() {
  BeaconConfig c;
  c.version    = 1;
  c.updated_at = 1765000000ULL;
  c.target_lat = 22.544577f;      // 演示坐标（深圳）
  c.target_lon = 113.941140f;
  c.accuracy_m = 25;

  struct { const char* bssid; const char* ssid; uint8_t ch; int8_t rssi; bool wpa2; } aps[] = {
    { "A4:2B:B0:11:22:01", "CMCC-DEMO-1",  1, -48, true  },
    { "A4:2B:B0:11:22:02", "ChinaNet-DEMO2", 6, -55, true },
    { "A4:2B:B0:11:22:03", "TP-LINK_DEMO_5G", 11, -63, false },
  };
  c.wifi_count = 0;
  for (auto& a : aps) {
    if (c.wifi_count >= MAX_WIFI_APS) break;
    if (!parseMac(a.bssid, c.wifi[c.wifi_count].bssid)) continue;
    WifiAp& ap = c.wifi[c.wifi_count];
    strlcpy(ap.ssid, a.ssid, sizeof(ap.ssid));
    ap.channel = a.ch;
    ap.rssi    = a.rssi;
    ap.wpa2    = a.wpa2;
    c.wifi_count++;
  }

  struct { const char* mac; const char* uuid; uint16_t major; uint16_t minor; int8_t pwr; } bles[] = {
    { "C2:11:22:33:44:01", "E2C56DB5-DFFB-48D2-B060-D0F5A71096E0", 100, 1, -59 },
    { "C2:11:22:33:44:02", "E2C56DB5-DFFB-48D2-B060-D0F5A71096E0", 100, 2, -59 },
    { "C2:11:22:33:44:03", "E2C56DB5-DFFB-48D2-B060-D0F5A71096E0", 100, 3, -59 },
    { "C2:11:22:33:44:04", "E2C56DB5-DFFB-48D2-B060-D0F5A71096E0", 100, 4, -59 },
  };
  c.ble_count = 0;
  for (auto& b : bles) {
    if (c.ble_count >= MAX_BLE_BEACONS) break;
    if (!parseMac(b.mac, c.ble[c.ble_count].mac)) continue;
    BleBeacon& bb = c.ble[c.ble_count];
    strlcpy(bb.uuid, b.uuid, sizeof(bb.uuid));
    bb.major = b.major;
    bb.minor = b.minor;
    bb.power = b.pwr;
    c.ble_count++;
  }

  c.tx.wifi_power_dbm = 12;
  c.tx.ble_power_dbm  = 0;
  c.tx.slot_ms        = 300;      // BLE 每个信标驻留时长（legacy 轮播需够长，iOS 才抓得到）
  c.tx.frames_per_ap  = 10;
  c.schedule.wifi_on  = true;
  c.schedule.ble_on   = true;
  c.schedule.duty_pct = 100;

  if (!c.valid()) return false;
  g_config = c;
  Serial.printf("[CFG] DEMO config: wifi=%d(ch1/6/11) ble=%d target=(%.5f,%.5f)\n",
                g_config.wifi_count, g_config.ble_count,
                g_config.target_lat, g_config.target_lon);
  return true;
}
