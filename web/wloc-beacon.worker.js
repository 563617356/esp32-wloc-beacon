/**
 * wloc-beacon.worker.js — ESP32 × WLOC 统一控制面
 * ---------------------------------------------------------------------------
 * 设计原则：**一个目标坐标 = 唯一真值**，同时驱动两个面：
 *
 *   ① 射频面（ESP32）：/api/config  -> WiFi 注入 BSSID 组 + BLE iBeacon 组
 *   ② 软件面（WLOC）：/api/wloc-settings + /api/apply-link -> 需要写进
 *                     gs-loc.apple.com/wloc-settings/save 的经纬度
 *
 * 为什么是"控制面耦合"而不是数据面耦合（实测结论，勿再误解）：
 *   WLOC 的 wloc.js 里 BSSID/MAC 出现次数为 0 —— 它不看设备扫到了谁，
 *   只把 /clls/wloc 响应里的坐标字段原地改写。而且它的补丁函数在没有
 *   可改写条目时会抛 `no patchable wloc payload found`。
 *   => 前提是 **Apple 必须真的返回过位置条目**，才有东西可改。
 *   => 所以"发一堆伪造 BSSID 就能被 Apple 定位"不成立：这些 BSSID 不在
 *      Apple 库里，设备请求过去只会得到空结果。
 *
 * 由此派生两种明确的使用模式（面板可选，API 里是 mode 字段）：
 *   · derived（默认，实验室）：BSSID 由坐标哈希派生，Apple 库里不存在。
 *     位置完全由 WLOC 改写提供；设备必须同时能看到 ≥1 个 Apple 已知的
 *     真实 AP（家里的路由器就行），否则响应为空 → 无坐标可改。
 *   · imported（强模式）：导入目标区域**真实** AP 的 BSSID/信道/信号。
 *     此时坐标来自 Apple 库本身，即使不开代理也能定位到目标。
 *
 * 路由
 *   GET  /                      控制面板（HTML）
 *   GET  /api/status            目标 + 设备心跳 + 派生结果
 *   POST /api/target            设置目标坐标 {lat,lon,accuracy,name,mode,wifi[]}
 *   GET  /api/config            ESP32 拉取的注入配置
 *   GET  /api/config/sample     示例配置
 *   POST /api/heartbeat         设备上报发射统计
 *   GET  /api/wloc-settings     需要写入代理持久化存储的 {longitude,latitude,accuracy}
 *   GET  /api/apply-link        返回 gs-loc.apple.com/wloc-settings/save 链接（手机点一下生效）
 *   POST /api/reset             清除目标与心跳
 *
 * 绑定：KV 命名空间 WLOC_KV（wrangler.toml: [[kv_namespaces]] binding = "WLOC_KV"）
 * 可选：env.PANEL_TOKEN（保护写接口）、env.DEVICE_TOKEN（校验 X-Device-Token）
 */

const FIXED_UUID = "E2C56DB5-DFFB-48D2-B060-D0F5A71096E0";
const CHANNELS = [1, 6, 11];
// 常见厂商 OUI（研究用途，仅用于让注入帧在扫描器里看起来像普通 AP）
const OUIS = ["A4:2B:B0", "B0:95:8E", "8C:53:C3", "34:96:72", "F4:83:CD", "D8:47:32"];
const SSID_PREFIX = ["CMCC", "ChinaNet", "TP-LINK", "HUAWEI", "Xiaomi", "MERCURY"];

const DEFAULT_TARGET = {
  lat: 22.544577,
  lon: 113.94114,
  accuracy: 25,
  name: "默认演示点（深圳）",
  mode: "derived"
};

// ---------------------------------------------------------------- 工具函数

function fnv1a(str) {
  let h = 0x811c9dc5;
  for (let i = 0; i < str.length; i++) {
    h ^= str.charCodeAt(i);
    h = Math.imul(h, 0x01000193) >>> 0;
  }
  return h >>> 0;
}

function mulberry32(seed) {
  let a = seed >>> 0;
  return function () {
    a = (a + 0x6d2b79f5) | 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

const hex2 = (n) => n.toString(16).toUpperCase().padStart(2, "0");

function isMac(s) {
  return typeof s === "string" && /^([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}$/.test(s);
}

function clampChannel(ch) {
  const n = parseInt(ch, 10);
  return Number.isFinite(n) && n >= 1 && n <= 13 ? n : 6;
}

// 坐标 → 稳定种子：同一坐标任何时候派生出完全相同的 BSSID 组
export function seedOf(lat, lon) {
  return fnv1a(`${Number(lat).toFixed(5)},${Number(lon).toFixed(5)}`);
}

/**
 * 由坐标派生射频组（derived 模式）
 * 同样的坐标 → 同样的 BSSID / SSID / 信道 / BLE 地址，重启、换设备都不变，
 * 这样 iOS 端反复扫描看到的是同一组"热点"，定位表现才稳定。
 */
export function deriveFromTarget(lat, lon, apCount = 4, bleCount = 4) {
  const seed = seedOf(lat, lon);
  const rnd = mulberry32(seed);
  const tag = (seed >>> 8).toString(16).toUpperCase().padStart(4, "0").slice(-4);

  const wifi = [];
  for (let i = 0; i < apCount; i++) {
    const oui = OUIS[Math.floor(rnd() * OUIS.length)];
    const tail = [Math.floor(rnd() * 256), Math.floor(rnd() * 256), i + 1];
    const bssid = `${oui}:${hex2(tail[0])}:${hex2(tail[1])}:${hex2(tail[2])}`;
    const prefix = SSID_PREFIX[Math.floor(rnd() * SSID_PREFIX.length)];
    wifi.push({
      bssid,
      ssid: `${prefix}-${tag}${i > 0 ? i : ""}`,
      channel: CHANNELS[i % CHANNELS.length],
      rssi: -45 - Math.floor(rnd() * 25),
      auth: rnd() > 0.2 ? "wpa2" : "open"
    });
  }

  const ble = [];
  for (let i = 0; i < bleCount; i++) {
    const mac = ["C2", hex2(Math.floor(rnd() * 256)), hex2(Math.floor(rnd() * 256)),
      hex2(Math.floor(rnd() * 256)), hex2(Math.floor(rnd() * 256)), hex2(i + 1)].join(":");
    ble.push({ mac, uuid: FIXED_UUID, major: 100, minor: i + 1, power: -59 });
  }

  return { seed: seed.toString(16), tag, wifi, ble };
}

/** 把 imported 模式传进来的真实 AP 列表规整成固件能吃的格式 */
function normalizeImported(list, fallback) {
  if (!Array.isArray(list) || list.length === 0) return null;
  const out = [];
  for (const raw of list.slice(0, 24)) {
    if (!raw || !isMac(raw.bssid)) continue;
    out.push({
      bssid: raw.bssid.toUpperCase(),
      ssid: String(raw.ssid || "").slice(0, 32),
      channel: clampChannel(raw.channel),
      rssi: Number.isFinite(Number(raw.rssi)) ? Number(raw.rssi) : -60,
      auth: raw.auth === "open" ? "open" : "wpa2"
    });
  }
  return out.length ? out : null;
}

// ---------------------------------------------------------------- 存储层

/** 读取 KV 并统一成对象（Cloudflare 传 "json" 直接返回对象，本地/其他实现可能返回字符串） */
async function kvGet(env, key) {
  if (!env || !env.WLOC_KV) return null;
  try {
    const raw = await env.WLOC_KV.get(key, "json");
    if (raw == null) return null;
    if (typeof raw === "string") {
      try {
        return JSON.parse(raw);
      } catch {
        return null;
      }
    }
    return raw;
  } catch {
    return null;
  }
}

async function kvPut(env, key, value) {
  if (!env || !env.WLOC_KV) return false;
  try {
    await env.WLOC_KV.put(key, JSON.stringify(value));
    return true;
  } catch {
    return false;
  }
}

export async function kvDelete(env, key) {
  if (!env || !env.WLOC_KV) return false;
  try {
    await env.WLOC_KV.delete(key);
    return true;
  } catch {
    return false;
  }
}

/** 当前目标（含派生出的射频组），无存储时回落到默认目标 */
export async function getTargetState(env) {
  const saved = await kvGet(env, "target");
  if (saved && Number.isFinite(saved.lat) && Number.isFinite(saved.lon)) return saved;

  const d = deriveFromTarget(DEFAULT_TARGET.lat, DEFAULT_TARGET.lon);
  return {
    ...DEFAULT_TARGET,
    version: 0,
    updated_at: 0,
    seed: d.seed,
    wifi: d.wifi,
    ble: d.ble
  };
}

/** 生成固件要拉的完整配置（字段与 include/config.h 的 parseJson 严格对应） */
export function beaconConfigFromState(state) {
  const storable = state.wifi && state.wifi.length ? state.wifi : [];
  return {
    version: state.version || 0,
    updated_at: state.updated_at || 0,
    target: { lat: state.lat, lon: state.lon, accuracy: state.accuracy || 25 },
    // 设备据此判断自身该走哪种模式，仅用于日志
    bssid_source: state.mode || "derived",
    wifi: storable,
    ble: state.ble || [],
    tx: { wifi_power_dbm: 12, ble_power_dbm: 0, slot_ms: 300, frames_per_ap: 10 },
    schedule: { wifi_on: true, ble_on: true, duty_cycle: 100 }
  };
}

// ---------------------------------------------------------------- HTTP 工具

function json(body, status = 200) {
  return new Response(JSON.stringify(body, null, 2), {
    status,
    headers: {
      "Content-Type": "application/json; charset=utf-8",
      "Cache-Control": "no-store",
      "Access-Control-Allow-Origin": "*",
      "Access-Control-Allow-Methods": "GET,POST,OPTIONS",
      "Access-Control-Allow-Headers": "Content-Type,X-Device-Token,X-Panel-Token"
    }
  });
}

function html(body) {
  return new Response(body, {
    headers: { "Content-Type": "text/html; charset=utf-8", "Cache-Control": "no-store" }
  });
}

async function readJson(request) {
  try {
    return await request.json();
  } catch {
    return null;
  }
}

function deviceAuthOk(request, env) {
  if (!env || !env.DEVICE_TOKEN) return true; // 未配置则不校验
  return request.headers.get("X-Device-Token") === env.DEVICE_TOKEN;
}

function panelAuthOk(request, env) {
  if (!env || !env.PANEL_TOKEN) return true;
  return request.headers.get("X-Panel-Token") === env.PANEL_TOKEN;
}

// ---------------------------------------------------------------- 控制面板

function renderPanel(state) {
  const init = JSON.stringify({
    lat: state.lat,
    lon: state.lon,
    accuracy: state.accuracy,
    name: state.name || "",
    mode: state.mode || "derived",
    version: state.version || 0,
    seed: state.seed || "",
    wifi: state.wifi || [],
    ble: state.ble || []
  });

  return `<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32 × WLOC 控制面</title>
<style>
  :root { --bg:#f6f7f9; --card:#fff; --line:#e3e6ea; --txt:#1c1f23; --dim:#6b7280;
          --acc:#2563eb; --warn:#b45309; --warnbg:#fff7ed; --ok:#128a4a; }
  @media (prefers-color-scheme:dark) {
    :root { --bg:#16181c; --card:#1e2126; --line:#2e3238; --txt:#e6e8eb; --dim:#9aa2ad;
            --acc:#5b8def; --warn:#f0b357; --warnbg:#2a2318; --ok:#54c98a; }
  }
  * { box-sizing:border-box; }
  body { margin:0; padding:20px; background:var(--bg); color:var(--txt);
         font:14px/1.6 -apple-system,Segoe UI,Roboto,"Microsoft YaHei",sans-serif; }
  .wrap { max-width:960px; margin:0 auto; display:grid; gap:14px;
          grid-template-columns:repeat(auto-fit,minmax(300px,1fr)); }
  .card { background:var(--card); border:1px solid var(--line); border-radius:12px; padding:16px; }
  .full { grid-column:1/-1; }
  h1 { font-size:17px; margin:0 0 4px; }
  h2 { font-size:13px; margin:0 0 10px; color:var(--dim); font-weight:600;
       letter-spacing:.04em; text-transform:uppercase; }
  label { display:block; font-size:12px; color:var(--dim); margin:10px 0 4px; }
  input,select,textarea { width:100%; padding:8px 10px; border:1px solid var(--line);
       border-radius:8px; background:var(--bg); color:var(--txt); font:inherit; }
  textarea { height:104px; font-family:ui-monospace,Consolas,monospace; font-size:12px; }
  button { padding:9px 16px; border:0; border-radius:8px; background:var(--acc);
           color:#fff; font:inherit; font-weight:600; cursor:pointer; }
  button.ghost { background:transparent; border:1px solid var(--line); color:var(--txt); }
  .row { display:flex; gap:8px; align-items:center; flex-wrap:wrap; margin-top:12px; }
  .kv { display:grid; grid-template-columns:auto 1fr; gap:6px 12px; font-size:13px; }
  .kv b { color:var(--dim); font-weight:500; }
  code { font-family:ui-monospace,Consolas,monospace; font-size:12px; word-break:break-all; }
  .warn { background:var(--warnbg); border:1px solid var(--warn); color:var(--warn);
          border-radius:10px; padding:12px; font-size:13px; }
  .dot { display:inline-block; width:8px; height:8px; border-radius:50%;
         background:var(--dim); margin-right:6px; }
  .dot.on { background:var(--ok); }
  table { width:100%; border-collapse:collapse; font-size:12px; }
  th,td { text-align:left; padding:5px 6px; border-bottom:1px solid var(--line); }
  th { color:var(--dim); font-weight:600; }
  .muted { color:var(--dim); font-size:12px; }
</style></head><body>
<div class="wrap">

  <div class="card full">
    <h1>ESP32 × WLOC 控制面</h1>
    <div class="muted">一个目标坐标同时驱动射频面（ESP32 注入）与软件面（WLOC 坐标改写）。</div>
  </div>

  <div class="card">
    <h2>目标坐标</h2>
    <label>纬度 lat</label><input id="lat" type="number" step="0.000001" value="${state.lat}">
    <label>经度 lon</label><input id="lon" type="number" step="0.000001" value="${state.lon}">
    <label>精度 accuracy (m)</label><input id="acc" type="number" step="1" value="${state.accuracy || 25}">
    <label>备注名</label><input id="name" type="text" value="${(state.name || "").replace(/"/g, "&quot;")}">
    <label>BSSID 模式</label>
    <select id="mode">
      <option value="derived">derived — 由坐标派生（需 WLOC 改写）</option>
      <option value="imported">imported — 导入真实 BSSID（Apple 库可定位）</option>
    </select>
    <label>导入真实 AP（每行 <code>BSSID,SSID,信道,RSSI</code>，仅 imported 模式使用）</label>
    <textarea id="imported" placeholder="A4:2B:B0:11:22:33,CMCC-XXXX,6,-52"></textarea>
    <div class="row">
      <button id="apply">下发到双端</button>
      <button id="reset" class="ghost">清除</button>
    </div>
    <div class="muted" id="msg" style="margin-top:8px"></div>
  </div>

  <div class="card">
    <h2>设备状态</h2>
    <div class="kv">
      <b>在线</b><span id="hbState"><span class="dot"></span>—</span>
      <b>心跳时间</b><span id="hbAge">—</span>
      <b>配置版本</b><span id="ver">—</span>
      <b>运行模式</b><span id="hbmode">—</span>
      <b>WiFi 帧 / 错误</b><span id="frames">—</span>
      <b>空闲堆</b><span id="heap">—</span>
    </div>
    <h2 style="margin-top:16px">WLOC 需要写入的坐标</h2>
    <div class="kv">
      <b>longitude</b><code id="wlon">—</code>
      <b>latitude</b><code id="wlat">—</code>
    </div>
    <div class="row">
      <button id="applyLink" class="ghost">生成手机一键生效链接</button>
    </div>
    <div id="linkBox" class="muted" style="margin-top:8px"></div>
  </div>

  <div class="card full">
    <h2>当前射频组（ESP32 正在广播的 BSSID）</h2>
    <table id="wifiTable"><thead><tr><th>BSSID</th><th>SSID</th><th>信道</th><th>RSSI</th><th>认证</th></tr></thead><tbody></tbody></table>
    <div class="muted" id="bleLine" style="margin-top:8px"></div>
  </div>

  <div class="card full">
    <div class="warn">
      <b>必须知道的前提</b>：WLOC 的脚本里<b>不看 BSSID</b>（源码中 MAC 出现次数为 0），只把 Apple 返回的坐标原地改写；
      而没有可改写条目时它会直接放弃。所以：
      <br>· <b>derived 模式</b>下这些 BSSID 不在 Apple 库里，设备必须同时能看到至少 1 个 Apple 已知的真实 AP（家里路由器即可），
      否则 Apple 返回空 → WLOC 没有坐标可改。
      <br>· 想让坐标<b>不依赖代理</b>，用 <b>imported 模式</b>导入目标区域真实 AP 的 BSSID。
      <br>· iOS 26+ 有强定位缓存，切换坐标后通常需要重启设备才生效。
    </div>
  </div>

</div>
<script>
const INIT = ${init};
const $ = (id) => document.getElementById(id);

function fmtAge(ts) {
  if (!ts) return "从未上报";
  const s = Math.max(0, Math.floor(Date.now() / 1000 - ts));
  if (s < 90) return s + " 秒前";
  if (s < 5400) return Math.floor(s / 60) + " 分钟前";
  return Math.floor(s / 3600) + " 小时前";
}

function renderWifi(list) {
  const tb = document.querySelector("#wifiTable tbody");
  tb.innerHTML = "";
  (list || []).forEach((ap) => {
    const tr = document.createElement("tr");
    [ap.bssid, ap.ssid, "ch" + ap.channel, ap.rssi + " dBm", ap.auth]
      .forEach((v) => {
        const td = document.createElement("td");
        td.textContent = v == null ? "—" : v;
        tr.appendChild(td);
      });
    tb.appendChild(tr);
  });
}

async function refresh() {
  try {
    const r = await fetch("/api/status", { cache: "no-store" });
    const s = await r.json();
    const hb = s.heartbeat || null;
    const online = hb && (Date.now() / 1000 - hb.ts) < 600;
    $("hbState").innerHTML = '<span class="dot ' + (online ? "on" : "") + '"></span>' +
      (online ? "在线" : (hb ? "离线（心跳过期）" : "未连接"));
    $("hbAge").textContent = hb ? fmtAge(hb.ts) : "从未上报";
    $("ver").textContent = s.target.version || 0;
    $("hbmode").textContent = hb ? (hb.mode || "—") : "—";
    $("frames").textContent = hb ? (hb.wifi_frames + " / " + hb.err) : "—";
    $("heap").textContent = hb && hb.heap ? hb.heap + " B" : "—";
    $("wlon").textContent = String(s.wloc.longitude);
    $("wlat").textContent = String(s.wloc.latitude);
    renderWifi(s.target.wifi);
    const ble = s.target.ble || [];
    $("bleLine").textContent = ble.length
      ? "BLE iBeacon：" + ble.map((b) => b.mac + " (minor " + b.minor + ")").join("，")
      : "BLE：无";
  } catch (e) {
    $("msg").textContent = "状态读取失败：" + e;
  }
}

function parseImported(text) {
  const out = [];
  text.split("\n").forEach((line) => {
    const parts = line.split(",").map((x) => x.trim());
    if (parts.length < 3 || !parts[0]) return;
    out.push({ bssid: parts[0], ssid: parts[1] || "", channel: parts[2], rssi: parts[3] || -60 });
  });
  return out;
}

$("apply").addEventListener("click", async () => {
  const mode = $("mode").value;
  const body = {
    lat: parseFloat($("lat").value),
    lon: parseFloat($("lon").value),
    accuracy: parseInt($("acc").value, 10) || 25,
    name: $("name").value,
    mode
  };
  if (mode === "imported") body.wifi = parseImported($("imported").value);
  const r = await fetch("/api/target", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body)
  });
  const j = await r.json();
  $("msg").textContent = j.ok
    ? "已下发 v" + j.version + "（wifi " + j.wifi_count + " 个，ble " + j.ble_count + " 个）"
    : "失败：" + (j.error || r.status);
  refresh();
});

$("reset").addEventListener("click", async () => {
  await fetch("/api/reset", { method: "POST" });
  location.reload();
});

$("applyLink").addEventListener("click", async () => {
  const r = await fetch("/api/apply-link");
  const j = await r.json();
  const box = $("linkBox");
  box.innerHTML = "";
  const a = document.createElement("a");
  a.href = j.url;
  a.textContent = j.url;
  box.appendChild(a);
  const tip = document.createElement("div");
  tip.textContent = "在开启代理的 iPhone 上打开这个链接即可写入坐标（WLOC 的 settings 规则会拦截并落盘）。";
  box.appendChild(tip);
});

renderWifi(INIT.wifi);
refresh();
setInterval(refresh, 5000);
</script>
</body></html>`;
}

// ---------------------------------------------------------------- 主入口

export async function handle(request, env = {}) {
  const url = new URL(request.url);
  const path = url.pathname;
  const method = request.method.toUpperCase();

  if (method === "OPTIONS") {
    return new Response(null, {
      status: 204,
      headers: {
        "Access-Control-Allow-Origin": "*",
        "Access-Control-Allow-Methods": "GET,POST,OPTIONS",
        "Access-Control-Allow-Headers": "Content-Type,X-Device-Token,X-Panel-Token"
      }
    });
  }

  // --- 控制面板
  if (path === "/" && method === "GET") {
    const state = await getTargetState(env);
    return html(renderPanel(state));
  }

  // --- 设备拉取配置
  if (path === "/api/config" && method === "GET") {
    const state = await getTargetState(env);
    return json(beaconConfigFromState(state));
  }

  if (path === "/api/config/sample" && method === "GET") {
    const d = deriveFromTarget(DEFAULT_TARGET.lat, DEFAULT_TARGET.lon);
    return json(beaconConfigFromState({
      ...DEFAULT_TARGET,
      version: 1,
      updated_at: Math.floor(Date.now() / 1000),
      seed: d.seed,
      wifi: d.wifi,
      ble: d.ble
    }));
  }

  // --- 设置目标
  if (path === "/api/target" && method === "POST") {
    if (!panelAuthOk(request, env)) return json({ ok: false, error: "forbidden" }, 403);
    const body = await readJson(request);
    if (!body) return json({ ok: false, error: "invalid json" }, 400);

    const lat = Number(body.lat);
    const lon = Number(body.lon);
    if (!Number.isFinite(lat) || lat < -90 || lat > 90) {
      return json({ ok: false, error: "lat out of range" }, 400);
    }
    if (!Number.isFinite(lon) || lon < -180 || lon > 180) {
      return json({ ok: false, error: "lon out of range" }, 400);
    }

    const mode = body.mode === "imported" ? "imported" : "derived";
    const derived = deriveFromTarget(lat, lon);
    const imported = mode === "imported" ? normalizeImported(body.wifi, derived.wifi) : null;

    if (mode === "imported" && !imported) {
      return json({ ok: false, error: "imported 模式需要至少一条合法的 BSSID" }, 400);
    }

    const state = {
      lat,
      lon,
      accuracy: Number.isFinite(Number(body.accuracy)) ? Number(body.accuracy) : 25,
      name: String(body.name || "").slice(0, 64),
      mode,
      seed: derived.seed,
      updated_at: Math.floor(Date.now() / 1000),
      version: Math.floor(Date.now() / 1000),
      wifi: imported || derived.wifi,
      ble: derived.ble
    };

    const saved = await kvPut(env, "target", state);
    return json({
      ok: true,
      persisted: saved,
      version: state.version,
      mode,
      wifi_count: state.wifi.length,
      ble_count: state.ble.length,
      note: saved ? undefined : "未绑定 KV，配置仅本次响应有效"
    });
  }

  // --- 设备心跳
  if (path === "/api/heartbeat" && method === "POST") {
    if (!deviceAuthOk(request, env)) return json({ ok: false, error: "forbidden" }, 403);
    const body = (await readJson(request)) || {};
    const hb = {
      id: String(body.id || "esp32").slice(0, 32),
      ts: Math.floor(Date.now() / 1000),
      device_ts: Number(body.ts) || 0,
      version: Number(body.version) || 0,
      mode: String(body.mode || "").slice(0, 32),
      wifi_frames: Number(body.wifi_frames) || 0,
      rounds: Number(body.rounds) || 0,
      err: Number(body.err) || 0,
      heap: Number(body.heap) || 0,
      target_lat: Number(body.target_lat) || 0,
      target_lon: Number(body.target_lon) || 0
    };
    await kvPut(env, "heartbeat", hb);
    return json({ ok: true, ts: hb.ts });
  }

  // --- 汇总状态
  if (path === "/api/status" && method === "GET") {
    const state = await getTargetState(env);
    const heartbeat = await kvGet(env, "heartbeat");
    return json({
      target: {
        lat: state.lat,
        lon: state.lon,
        accuracy: state.accuracy,
        name: state.name || "",
        mode: state.mode || "derived",
        version: state.version || 0,
        seed: state.seed || "",
        wifi: state.wifi || [],
        ble: state.ble || []
      },
      wloc: { longitude: state.lon, latitude: state.lat, accuracy: state.accuracy || 25 },
      heartbeat: heartbeat || null
    });
  }

  // --- WLOC 持久化设置
  if (path === "/api/wloc-settings" && method === "GET") {
    const state = await getTargetState(env);
    return json({
      longitude: state.lon,
      latitude: state.lat,
      accuracy: state.accuracy || 25
    });
  }

  // --- 手机一键生效链接（指向 gs-loc.apple.com，由代理的 settings 规则拦截）
  if (path === "/api/apply-link" && method === "GET") {
    const state = await getTargetState(env);
    const u = new URL("https://gs-loc.apple.com/wloc-settings/save");
    u.searchParams.set("lon", String(state.lon));
    u.searchParams.set("lat", String(state.lat));
    return json({ url: u.toString(), longitude: state.lon, latitude: state.lat });
  }

  if (path === "/api/reset" && method === "POST") {
    if (!panelAuthOk(request, env)) return json({ ok: false, error: "forbidden" }, 403);
    await kvDelete(env, "target");
    await kvDelete(env, "heartbeat");
    return json({ ok: true });
  }

  return json({ ok: false, error: "not found", path }, 404);
}

export default { fetch: handle };
