#include "ble_beacon.h"

BleBeaconBroadcaster g_ble;

// ---------------------------------------------------------------- 公共部分

uint8_t BleBeaconBroadcaster::buildMfgData(const BleBeacon& b, uint8_t* mfg) {
  // iBeacon manufacturer data (25B)，Apple Company ID 0x004C
  mfg[0] = 0x4C; mfg[1] = 0x00;   // Company ID (LE)
  mfg[2] = 0x02; mfg[3] = 0x15;   // iBeacon type + length

  // UUID: 解析 "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX" 为 16 字节
  uint8_t n = 0; bool hi = true; uint8_t ub = 0;
  for (const char* p = b.uuid; *p && n < 16; ++p) {
    char c = *p;
    if (c == '-') continue;
    uint8_t v;
    if      (c >= '0' && c <= '9') v = c - '0';
    else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
    else continue;
    if (hi) { ub = v << 4; hi = false; }
    else    { mfg[4 + n++] = ub | v; hi = true; }
  }
  while (n < 16) mfg[4 + n++] = 0;

  mfg[20] = (b.major >> 8) & 0xFF; mfg[21] = b.major & 0xFF;
  mfg[22] = (b.minor >> 8) & 0xFF; mfg[23] = b.minor & 0xFF;
  mfg[24] = (uint8_t)b.power;
  return 25;
}

const char* BleBeaconBroadcaster::modeName() const {
#if BLE_EXT_ADV
  static char buf[24];
  snprintf(buf, sizeof(buf), "ext-adv(%d)", BLE_MAX_INSTANCES);
  return buf;
#else
  return "legacy-rotate";
#endif
}

// ---------------------------------------------------------------- BLE 5：多实例并发

#if BLE_EXT_ADV

bool BleBeaconBroadcaster::startInstance(uint8_t instId, const BleBeacon& b) {
  NimBLEExtAdvertisement adv;
  adv.setLegacyAdvertising(true);   // 兼容 iOS / 普通扫描器（iBeacon 走 legacy ADV）
  adv.setConnectable(false);
  adv.setScannable(false);
  adv.setMinInterval(160);          // 160 * 0.625ms = 100ms
  adv.setMaxInterval(160);

  // 每个实例独立随机静态地址（与 MAC 数组同为小端顺序，和经典版保持一致）
  uint8_t addr[6];
  memcpy(addr, b.mac, 6);
  addr[5] |= 0xC0;                  // 静态随机地址：最高两位置 11
  adv.setAddress(NimBLEAddress(addr, BLE_ADDR_RANDOM));

  uint8_t mfg[25];
  buildMfgData(b, mfg);
  adv.setManufacturerData(mfg, 25);

  if (!_ext->setInstanceData(instId, adv)) {
    Serial.printf("[BLE] setInstanceData(%u) failed\n", instId);
    return false;
  }
  if (!_ext->start(instId)) {
    Serial.printf("[BLE] start(%u) failed\n", instId);
    return false;
  }
  return true;
}

bool BleBeaconBroadcaster::begin(const BeaconConfig& cfg) {
  NimBLEDevice::init("");                       // 不广播设备名
  NimBLEDevice::setPower((int8_t)cfg.tx.ble_power_dbm);

  _ext = NimBLEDevice::getAdvertising();
  if (!_ext) { Serial.println("[BLE] no ext advertising instance"); return false; }

  uint8_t n = cfg.ble_count < BLE_MAX_INSTANCES ? cfg.ble_count : BLE_MAX_INSTANCES;
  uint8_t ok = 0;
  for (uint8_t i = 0; i < n; i++) {
    if (startInstance(i, cfg.ble[i])) ok++;
  }
  _started = ok > 0;
  activeInstances = ok;
  _idx = 0;                                     // 当前组号（0 组已开播）
  Serial.printf("[BLE] %s ready: %u/%u instances active, beacons=%d\n",
                modeName(), ok, n, cfg.ble_count);
  return _started;
}

void BleBeaconBroadcaster::rotateOnce(const BeaconConfig& cfg) {
  if (!_ext || !_started || !cfg.schedule.ble_on) return;
  if (cfg.ble_count <= BLE_MAX_INSTANCES) return;          // 全部已并发，无需轮换
  if (millis() - _lastRotate < cfg.tx.slot_ms) return;

  // 信标数 > 实例数：按「组」轮换，保证每个信标都能轮到相等的空口时间
  uint8_t groups = (cfg.ble_count + BLE_MAX_INSTANCES - 1) / BLE_MAX_INSTANCES;
  uint8_t g = (uint8_t)((_idx + 1) % groups);

  for (uint8_t i = 0; i < BLE_MAX_INSTANCES; i++) _ext->stop(i);
  delay(2);
  for (uint8_t i = 0; i < BLE_MAX_INSTANCES; i++) {
    uint8_t bi = (uint8_t)(g * BLE_MAX_INSTANCES + i);
    if (bi < cfg.ble_count) startInstance(i, cfg.ble[bi]);
  }

  _idx = g;
  _lastRotate = millis();
  rotations++;
}

void BleBeaconBroadcaster::stop() {
  if (_ext && _started) { _ext->stop(); _started = false; }
}

// ---------------------------------------------------------------- BLE 4.2：时分轮播

#else

void BleBeaconBroadcaster::setRandomStaticAddr(const uint8_t mac[6]) {
  // 静态随机地址要求高两位 = 11；若配置给的是可解析地址则强制修正
  uint8_t addr[6];
  memcpy(addr, mac, 6);
  addr[5] |= 0xC0;   // NimBLEAddress 字符串为 XX:XX:XX:XX:XX:FF，最高字节在末尾

  NimBLEDevice::setOwnAddr(addr);                         // 2.x：先设地址
  NimBLEDevice::setOwnAddrType(BLE_OWN_ADDR_RANDOM);      // 再设类型
}

void BleBeaconBroadcaster::setBeaconPayload(const BleBeacon& b) {
  uint8_t mfg[25];
  buildMfgData(b, mfg);

  NimBLEAdvertisementData advData;
  advData.setManufacturerData(std::string((char*)mfg, 25));
  _adv->setAdvertisementData(advData);
}

bool BleBeaconBroadcaster::begin(const BeaconConfig& cfg) {
  NimBLEDevice::init("");                       // 不广播设备名
  NimBLEDevice::setPower((int8_t)cfg.tx.ble_power_dbm);

  _adv = NimBLEDevice::getAdvertising();
  _adv->setMinInterval(160);                    // 160 * 0.625ms = 100ms
  _adv->setMaxInterval(160);
  _adv->setConnectableMode(BLE_GAP_CONN_MODE_NON); // 纯 beacon，不可连接（NimBLE 2.x API）

  if (cfg.ble_count > 0) {
    setRandomStaticAddr(cfg.ble[0].mac);
    setBeaconPayload(cfg.ble[0]);
    _adv->start();
    _started = true;
    activeInstances = 1;
  }
  Serial.printf("[BLE] %s ready, beacons=%d（时分轮播，需逐个切换）\n",
                modeName(), cfg.ble_count);
  return true;
}

void BleBeaconBroadcaster::rotateOnce(const BeaconConfig& cfg) {
  if (!_adv || !_started || !cfg.schedule.ble_on || cfg.ble_count == 0) return;
  if (millis() - _lastRotate < cfg.tx.slot_ms) return;

  _adv->stop();
  delay(2);

  const BleBeacon& b = cfg.ble[_idx % cfg.ble_count];
  setRandomStaticAddr(b.mac);
  setBeaconPayload(b);

  _adv->start();
  _lastRotate = millis();
  _idx++;
  rotations++;
}

void BleBeaconBroadcaster::stop() {
  if (_adv) _adv->stop();
}

#endif
