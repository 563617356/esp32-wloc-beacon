#include "wifi_beacon.h"
#include <WiFi.h>

WifiBeaconMatrix g_wifi;

bool WifiBeaconMatrix::begin(const BeaconConfig& cfg) {
  // 纯 AP 模式：隐藏 dummy AP，beacon interval 拉长，减少自身真实信标干扰
  WiFi.mode(WIFI_AP);
  wifi_config_t apCfg;
  memset(&apCfg, 0, sizeof(apCfg));

#if DIAG_MODE
  // 诊断：开真实可见的 softAP，验证「扫描端能不能看到这块板子」
  strlcpy((char*)apCfg.ap.ssid, "REALAP-TEST", sizeof(apCfg.ap.ssid));
  apCfg.ap.ssid_len = 0;
  apCfg.ap.channel = 6;
  apCfg.ap.authmode = WIFI_AUTH_OPEN;
  apCfg.ap.ssid_hidden = 0;
  apCfg.ap.max_connection = 4;
  apCfg.ap.beacon_interval = 100;
  _forceCh = 6;
  esp_err_t e1 = esp_wifi_set_config(WIFI_IF_AP, &apCfg);
  esp_err_t e2 = esp_wifi_start();
  Serial.printf("[DIAG] real softAP 'REALAP-TEST' ch6 set_config=%d start=%d\n", (int)e1, (int)e2);
  Serial.printf("[DIAG] softAP ip=%s mac=%s status=%d\n",
                WiFi.softAPIP().toString().c_str(),
                WiFi.softAPmacAddress().c_str(),
                (int)WiFi.status());
#else
  strlcpy((char*)apCfg.ap.ssid, " ", 2);          // 空/隐藏 SSID
  apCfg.ap.ssid_len = 0;
  apCfg.ap.channel = cfg.wifi_count ? cfg.wifi[0].channel : 6;
  apCfg.ap.authmode = WIFI_AUTH_OPEN;
  apCfg.ap.ssid_hidden = 1;
  apCfg.ap.max_connection = 0;
  apCfg.ap.beacon_interval = 60000;               // ~61 秒，尽量少发真实信标

  esp_wifi_set_config(WIFI_IF_AP, &apCfg);
  esp_wifi_start();
#endif
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_max_tx_power(cfg.tx.wifi_power_dbm * 4); // 1 单位 = 0.25 dBm
  _started = true;
  Serial.printf("[WIFI] AP ready for beacon injection (ch=%d, power=%d dBm)\n",
                apCfg.ap.channel, cfg.tx.wifi_power_dbm);
  return true;
}

size_t WifiBeaconMatrix::buildBeaconFrame(const WifiAp& ap, uint8_t* buf, size_t cap, uint16_t seq) {
  // --- 802.11 MAC 头 (24B) ---
  const uint8_t header[24] = {
    0x80, 0x00,             // Frame Control: management / beacon
    0x00, 0x00,             // Duration
    0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,  // Addr1: broadcast
    ap.bssid[0],ap.bssid[1],ap.bssid[2],ap.bssid[3],ap.bssid[4],ap.bssid[5], // Addr2: SA
    ap.bssid[0],ap.bssid[1],ap.bssid[2],ap.bssid[3],ap.bssid[4],ap.bssid[5], // Addr3: BSSID
    0x00, 0x00              // Seq Control（下面填）
  };
  memcpy(buf, header, 24);
  buf[22] = 0x00;                 // fragment 0
  buf[23] = (seq & 0x0F) << 4;    // seq number (低4位)

  size_t p = 24;
  // Timestamp (8B)
  uint64_t ts = (uint64_t)(esp_timer_get_time());
  for (int i = 0; i < 8; i++) buf[p++] = (ts >> (8 * i)) & 0xFF;

  // Beacon interval (2B) = 100 TU
  buf[p++] = 0x64; buf[p++] = 0x00;
  // Capability: ESS(0x0001) + short preamble(0x0400) + privacy(0x0010)
  uint16_t capab = 0x0411 | (ap.wpa2 ? 0x0010 : 0);
  buf[p++] = capab & 0xFF; buf[p++] = (capab >> 8) & 0xFF;

  // IE0: SSID
  size_t ssidLen = strnlen(ap.ssid, MAX_SSID_LEN);
  buf[p++] = 0x00; buf[p++] = (uint8_t)ssidLen;
  memcpy(buf + p, ap.ssid, ssidLen); p += ssidLen;

  // IE1: Supported rates (1,2,5.5,11 Mbps)
  buf[p++] = 0x01; buf[p++] = 0x04;
  buf[p++] = 0x82; buf[p++] = 0x84; buf[p++] = 0x8B; buf[p++] = 0x96;

  // IE3: DS Parameter Set (channel)
  buf[p++] = 0x03; buf[p++] = 0x01;
  buf[p++] = _forceCh ? _forceCh : ap.channel;

  // IE48: RSN/WPA2（可选）
  if (ap.wpa2) {
    const uint8_t rsn[22] = {
      0x30, 0x14, 0x01,0x00, 0x00,0x0f,0xac,0x04,
      0x01,0x00, 0x00,0x0f,0xac,0x04,
      0x01,0x00, 0x00,0x0f,0xac,0x02, 0x00,0x00
    };
    if (p + sizeof(rsn) <= cap) { memcpy(buf + p, rsn, sizeof(rsn)); p += sizeof(rsn); }
  }

  return p < cap ? p : cap;
}

void WifiBeaconMatrix::transmitRound(const BeaconConfig& cfg) {
  if (!_started || !cfg.schedule.wifi_on || cfg.wifi_count == 0) return;

  static uint8_t frame[128];

  // 1) 收集本轮涉及的信道（按信道分批，避免每帧都切信道）
  uint8_t chans[8];
  uint8_t nCh = 0;
  for (uint8_t i = 0; i < cfg.wifi_count && nCh < 8; i++) {
    uint8_t ch = _forceCh ? _forceCh : cfg.wifi[i].channel;
    bool seen = false;
    for (uint8_t k = 0; k < nCh; k++) if (chans[k] == ch) { seen = true; break; }
    if (!seen) chans[nCh++] = ch;
  }
  if (nCh == 0) return;

  // 2) 关键：把每个 BSSID 的帧在整秒内均匀铺开。
  //    原来 6 帧挤在 12ms 里发完，手机扫描窗口（~30-100ms）整段错过 → 只看到部分信标。
  uint8_t passes = cfg.tx.frames_per_ap < 3 ? 3 : cfg.tx.frames_per_ap;
  uint16_t perGroupMs = (uint16_t)(1000 / nCh);
  uint16_t passDelay  = perGroupMs / passes;
  if (passDelay < 2) passDelay = 2;

  for (uint8_t ci = 0; ci < nCh; ci++) {
    uint8_t ch = chans[ci];

    if (!_forceCh) {
      esp_err_t ce = esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
      if (ce != ESP_OK && txErrors < 3) {
        Serial.printf("[WIFI] set_channel(%u) failed: %d\n", ch, (int)ce);
      }
    }

    for (uint8_t p = 0; p < passes; p++) {
      for (uint8_t i = 0; i < cfg.wifi_count; i++) {
        const WifiAp& ap = cfg.wifi[i];
        uint8_t apCh = _forceCh ? _forceCh : ap.channel;
        if (apCh != ch) continue;

        size_t len = buildBeaconFrame(ap, frame, sizeof(frame), _seq++);
        esp_err_t err = esp_wifi_80211_tx(WIFI_IF_AP, frame, len, false); // en_sys_seq=false: 自己维护序列号
        if (err == ESP_OK) {
          txFrames++;
        } else if (txErrors++ < 5) {
          Serial.printf("[WIFI] tx fail ch=%u bssid=%02X:..%02X err=%d\n",
                        ch, ap.bssid[0], ap.bssid[5], (int)err);
        }
        _seq++;
      }
      txRounds++;
      delay(passDelay);
    }
  }
}

void WifiBeaconMatrix::stop() {
  if (_started) { WiFi.mode(WIFI_OFF); _started = false; }
}
