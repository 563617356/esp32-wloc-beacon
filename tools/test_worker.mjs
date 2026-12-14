/**
 * test_worker.mjs — 控制面自动化测试（无 Cloudflare、无网络）
 * ---------------------------------------------------------------------------
 * 覆盖点：
 *   1) 派生稳定性：同坐标必得同 BSSID 组，不同坐标必不同
 *   2) 配置契约：/api/config 的每个字段都能被固件 parseJson 接受
 *      （MAC 合法、信道 1..13、SSID <= 32、数量不超上限、version 不超 uint32）
 *   3) 闭环流转：POST /api/target -> GET /api/config -> POST /api/heartbeat -> GET /api/status
 *   4) WLOC 侧：/api/wloc-settings 与 /api/apply-link 的经纬度必须和目标一致
 *   5) imported 模式：非法输入被拒，合法输入覆盖派生组
 *
 * 用法：node tools/test_worker.mjs
 */

import { handle, deriveFromTarget, seedOf, beaconConfigFromState } from "../web/wloc-beacon.worker.js";

const MAX_WIFI_APS = 24;
const MAX_BLE_BEACONS = 16;
const MAX_SSID_LEN = 32;

let pass = 0;
let fail = 0;

function ok(name, cond, extra) {
  if (cond) {
    pass++;
    console.log(`  ✓ ${name}`);
  } else {
    fail++;
    console.log(`  ✗ ${name}${extra ? "  -> " + extra : ""}`);
  }
}

function eq(name, a, b) {
  ok(name, JSON.stringify(a) === JSON.stringify(b), `${JSON.stringify(a)} != ${JSON.stringify(b)}`);
}

// ---- 内存版 KV（接口对齐 Cloudflare KV）
function memEnv() {
  const data = new Map();
  return {
    WLOC_KV: {
      async get(k) {
        return data.has(k) ? data.get(k) : null;
      },
      async put(k, v) {
        data.set(k, v);
      },
      async delete(k) {
        data.delete(k);
      }
    }
  };
}

const MAC_RE = /^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$/;

function req(method, path, body, headers = {}) {
  const init = { method, headers: { "Content-Type": "application/json", ...headers } };
  if (body !== undefined) init.body = JSON.stringify(body);
  return new Request(`http://local.test${path}`, init);
}

async function readJson(resp) {
  return JSON.parse(await resp.text());
}

// ---------------------------------------------------------------- 1. 派生稳定性
console.log("\n[1] 派生稳定性");
{
  const a = deriveFromTarget(22.544577, 113.94114);
  const b = deriveFromTarget(22.544577, 113.94114);
  const c = deriveFromTarget(31.230416, 121.473701);

  eq("同坐标 wifi 组完全一致", a.wifi, b.wifi);
  eq("同坐标 ble 组完全一致", a.ble, b.ble);
  ok("不同坐标 BSSID 组不同", JSON.stringify(a.wifi) !== JSON.stringify(c.wifi));
  eq("seedOf 与恒等", seedOf(22.544577, 113.94114), seedOf(22.544577, 113.94114));
  ok("派生 seed 为十六进制字符串", /^[0-9a-f]+$/.test(a.seed), a.seed);
}

// ---------------------------------------------------------------- 2. 配置契约
console.log("\n[2] 配置契约（固件 parseJson 的约束）");
{
  const env = memEnv();
  const resp = await handle(req("GET", "/api/config"), env);
  const cfg = await readJson(resp);

  eq("HTTP 200", resp.status, 200);
  ok("version 为 uint32 范围内", Number.isInteger(cfg.version) && cfg.version >= 0 && cfg.version < 4294967296, cfg.version);
  ok("updated_at >= 0", Number.isInteger(cfg.updated_at) && cfg.updated_at >= 0);

  ok("target.lat 数字", Number.isFinite(cfg.target.lat));
  ok("target.lon 数字", Number.isFinite(cfg.target.lon));
  ok("target.accuracy 整数", Number.isInteger(cfg.target.accuracy));

  ok("wifi 非空且不超上限", Array.isArray(cfg.wifi) && cfg.wifi.length > 0 && cfg.wifi.length <= MAX_WIFI_APS, cfg.wifi.length);
  ok("ble 非空且不超上限", Array.isArray(cfg.ble) && cfg.ble.length > 0 && cfg.ble.length <= MAX_BLE_BEACONS, cfg.ble.length);

  ok("每条 wifi.bssid 合法", cfg.wifi.every((w) => MAC_RE.test(w.bssid)));
  ok("每条 wifi.channel 在 1..13", cfg.wifi.every((w) => w.channel >= 1 && w.channel <= 13));
  ok("每条 wifi.ssid <= 32 字节", cfg.wifi.every((w) => Buffer.byteLength(w.ssid, "utf8") <= MAX_SSID_LEN));
  ok("每条 wifi.rssi 为负数", cfg.wifi.every((w) => w.rssi < 0));
  ok("每条 wifi.auth 为 open/wpa2", cfg.wifi.every((w) => ["open", "wpa2"].includes(w.auth)));

  ok("每条 ble.mac 合法", cfg.ble.every((b) => MAC_RE.test(b.mac)));
  ok("每条 ble.uuid 为 36 位", cfg.ble.every((b) => b.uuid.length === 36));
  ok("每条 ble.major/minor 为整数", cfg.ble.every((b) => Number.isInteger(b.major) && Number.isInteger(b.minor)));

  ok("tx.frames_per_ap 存在且 >= 3", cfg.tx.frames_per_ap >= 3, cfg.tx.frames_per_ap);
  ok("tx.slot_ms 存在", cfg.tx.slot_ms > 0, cfg.tx.slot_ms);
  ok("schedule.duty_cycle 在 1..100", cfg.schedule.duty_cycle >= 1 && cfg.schedule.duty_cycle <= 100);
}

// ---------------------------------------------------------------- 3. 闭环流转
console.log("\n[3] 闭环流转（坐标 -> 配置 -> 心跳 -> 状态）");
{
  const env = memEnv();

  const before = await readJson(await handle(req("GET", "/api/status"), env));
  ok("初始无心跳", before.heartbeat === null);

  const target = { lat: 39.908722, lon: 116.397499, accuracy: 18, name: "天安门", mode: "derived" };
  const set = await readJson(await handle(req("POST", "/api/target", target), env));
  ok("下发成功且已持久化", set.ok === true && set.persisted === true, JSON.stringify(set));
  ok("返回版本号", Number.isInteger(set.version) && set.version > 0);

  const cfg = await readJson(await handle(req("GET", "/api/config"), env));
  eq("配置目标 lat 与下发一致", cfg.target.lat, target.lat);
  eq("配置目标 lon 与下发一致", cfg.target.lon, target.lon);
  eq("配置精度与下发一致", cfg.target.accuracy, target.accuracy);
  eq("配置版本与下发一致", cfg.version, set.version);
  eq("bssid_source 标记模式", cfg.bssid_source, "derived");

  // 同坐标重复下发：BSSID 组不应变化（否则 iOS 侧看到的热点会跳变）
  const set2 = await readJson(await handle(req("POST", "/api/target", target), env));
  const cfg2 = await readJson(await handle(req("GET", "/api/config"), env));
  eq("重复下发不改变 BSSID 组", cfg2.wifi, cfg.wifi);
  ok("重复下发会推进版本号", set2.version >= set.version);

  const hb = {
    id: "esp32s3-lab",
    ts: 12345,
    version: cfg.version,
    mode: "legacy-rotate",
    wifi_frames: 4050,
    rounds: 4050,
    err: 0,
    heap: 157600,
    target_lat: cfg.target.lat,
    target_lon: cfg.target.lon
  };
  const hbr = await readJson(await handle(req("POST", "/api/heartbeat", hb), env));
  ok("心跳被接受", hbr.ok === true);
  ok("心跳带服务端时间戳", hbr.ts > 1600000000, hbr.ts);

  const st = await readJson(await handle(req("GET", "/api/status"), env));
  ok("状态里有心跳", st.heartbeat && st.heartbeat.id === "esp32s3-lab", JSON.stringify(st.heartbeat));
  eq("心跳里的帧数与上报一致", st.heartbeat.wifi_frames, 4050);
  eq("状态里的目标是新下发目标", st.target.lat, target.lat);
}

// ---------------------------------------------------------------- 4. WLOC 侧一致性
console.log("\n[4] WLOC 侧坐标一致性");
{
  const env = memEnv();
  const target = { lat: -33.86882, lon: 151.20929, accuracy: 30, name: "Sydney", mode: "derived" };
  await handle(req("POST", "/api/target", target), env);

  const w = await readJson(await handle(req("GET", "/api/wloc-settings"), env));
  eq("wloc longitude == 目标 lon", w.longitude, target.lon);
  eq("wloc latitude == 目标 lat", w.latitude, target.lat);
  eq("wloc accuracy == 目标精度", w.accuracy, 30);

  const link = await readJson(await handle(req("GET", "/api/apply-link"), env));
  const u = new URL(link.url);
  eq("生效链接指向 gs-loc.apple.com", u.hostname, "gs-loc.apple.com");
  eq("生效链接路径为 /wloc-settings/save", u.pathname, "/wloc-settings/save");
  eq("链接里 lon 与目标一致", parseFloat(u.searchParams.get("lon")), target.lon);
  eq("链接里 lat 与目标一致", parseFloat(u.searchParams.get("lat")), target.lat);
}

// ---------------------------------------------------------------- 5. imported 模式
console.log("\n[5] imported 模式");
{
  const env = memEnv();
  const real = [
    { bssid: "b0:95:8e:11:22:33", ssid: "RealAP-1", channel: 6, rssi: -52 },
    { bssid: "8C:53:C3:44:55:66", ssid: "RealAP-2", channel: "11", rssi: -61 }
  ];

  const bad = await readJson(await handle(req("POST", "/api/target", { lat: 1, lon: 1, mode: "imported" }), env));
  ok("imported 缺少 wifi 列表时被拒", bad.ok === false && /BSSID/.test(bad.error || ""), JSON.stringify(bad));

  const got = await readJson(await handle(req("POST", "/api/target", { lat: 1, lon: 1, mode: "imported", wifi: real }), env));
  ok("imported 合法时接受", got.ok === true && got.mode === "imported", JSON.stringify(got));
  eq("导入两个 AP", got.wifi_count, 2);

  const cfg = await readJson(await handle(req("GET", "/api/config"), env));
  eq("配置使用导入的 BSSID（大写归一）", cfg.wifi.map((w) => w.bssid), ["B0:95:8E:11:22:33", "8C:53:C3:44:55:66"]);
  eq("字符串信道被转成数字", cfg.wifi[1].channel, 11);
  eq("bssid_source 标记为 imported", cfg.bssid_source, "imported");
  ok("非法 MAC 被过滤", cfg.wifi.every((w) => MAC_RE.test(w.bssid)));
}

// ---------------------------------------------------------------- 6. 边界与面板
console.log("\n[6] 边界与面板");
{
  const env = memEnv();
  const r1 = await handle(req("POST", "/api/target", { lat: 91, lon: 0 }), env);
  eq("纬度越界返回 400", r1.status, 400);
  const r2 = await handle(req("POST", "/api/target", { lat: 0, lon: 181 }), env);
  eq("经度越界返回 400", r2.status, 400);
  const r3 = await handle(req("POST", "/api/target", null), env);
  eq("非法 JSON 返回 400", r3.status, 400);

  const page = await handle(req("GET", "/"), env);
  const body = await page.text();
  ok("面板返回 200", page.status === 200);
  ok("面板是 HTML", /text\/html/.test(page.headers.get("Content-Type") || ""));
  ok("面板含关键区块", /目标坐标/.test(body) && /设备状态/.test(body) && /必须知道的前提/.test(body));

  const nf = await handle(req("GET", "/nope"), env);
  eq("未知路径 404", nf.status, 404);

  await handle(req("POST", "/api/heartbeat", { id: "x" }), env);
  const st1 = await readJson(await handle(req("GET", "/api/status"), env));
  ok("重置前有心跳", st1.heartbeat !== null);
  await handle(req("POST", "/api/reset"), env);
  const st2 = await readJson(await handle(req("GET", "/api/status"), env));
  ok("重置后心跳清空", st2.heartbeat === null);
}

// ---------------------------------------------------------------- 汇总
console.log(`\n结果：${pass} 通过，${fail} 失败`);
process.exit(fail === 0 ? 0 : 1);
