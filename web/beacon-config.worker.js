/**
 * Cloudflare Worker — ESP32 配置下发端点
 * 可合并进 WLOC 已部署的 worker（worker/wloc-worker.js）。
 *
 * 路由：
 *   GET  /api/config    -> 返回当前目标配置 JSON（ESP32 拉取）
 *   POST /api/config    -> 选点页写入 {lat,lon,wifi[],ble[]} 到 KV
 *   GET  /api/config/sample -> 返回示例配置（调试用）
 *
 * 绑定 KV：BEACON_CFG（在 wrangler 配置里声明）
 */

const DEFAULT_CONFIG = {
  version: 1,
  updated_at: 0,
  target: { lat: 22.544577, lon: 113.94114, accuracy: 25 },
  wifi: [
    { bssid: "AA:BB:CC:DD:EE:01", ssid: "TargetAP-1", channel: 6, rssi: -45, auth: "wpa2" }
  ],
  ble: [
    { mac: "C2:00:00:00:00:01", uuid: "E2C56DB5-DFFB-48D2-B060-D0F5A71096E0", major: 1, minor: 1, power: -59 }
  ],
  tx: { wifi_power_dbm: 12, ble_power_dbm: 0, slot_ms: 120, frames_per_ap: 6 },
  schedule: { wifi_on: true, ble_on: true, duty_cycle: 100 }
};

function cors(resp) {
  const h = new Headers(resp.headers);
  h.set("Access-Control-Allow-Origin", "*");
  h.set("Access-Control-Allow-Methods", "GET,POST,OPTIONS");
  h.set("Access-Control-Allow-Headers", "Content-Type,X-Device-Token");
  return new Response(resp.body, { status: resp.status, headers: h });
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);

    if (request.method === "OPTIONS") {
      return cors(new Response(null, { status: 204 }));
    }

    if (url.pathname === "/api/config/sample" && request.method === "GET") {
      return cors(new Response(JSON.stringify(DEFAULT_CONFIG, null, 2), {
        headers: { "Content-Type": "application/json" }
      }));
    }

    if (url.pathname === "/api/config" && request.method === "GET") {
      // 可选鉴权：校验 X-Device-Token
      // const token = request.headers.get("X-Device-Token");
      // if (token !== env.DEVICE_TOKEN) return new Response("Forbidden", {status:403});

      let cfg = null;
      if (env.BEACON_CFG) cfg = await env.BEACON_CFG.get("current", "json");
      if (!cfg) cfg = DEFAULT_CONFIG;
      return cors(new Response(JSON.stringify(cfg), {
        headers: { "Content-Type": "application/json", "Cache-Control": "no-store" }
      }));
    }

    if (url.pathname === "/api/config" && request.method === "POST") {
      try {
        const body = await request.json();
        const cfg = {
          version: Date.now(),
          updated_at: Math.floor(Date.now() / 1000),
          target: body.target || DEFAULT_CONFIG.target,
          wifi: Array.isArray(body.wifi) ? body.wifi : DEFAULT_CONFIG.wifi,
          ble: Array.isArray(body.ble) ? body.ble : DEFAULT_CONFIG.ble,
          tx: { ...DEFAULT_CONFIG.tx, ...(body.tx || {}) },
          schedule: { ...DEFAULT_CONFIG.schedule, ...(body.schedule || {}) }
        };
        if (env.BEACON_CFG) await env.BEACON_CFG.put("current", JSON.stringify(cfg));
        return cors(new Response(JSON.stringify({ ok: true, version: cfg.version }), {
          headers: { "Content-Type": "application/json" }
        }));
      } catch (e) {
        return cors(new Response(JSON.stringify({ ok: false, error: String(e) }), { status: 400 }));
      }
    }

    // 其他路径交给 WLOC 原有 worker 处理
    return new Response("Not found", { status: 404 });
  }
};
