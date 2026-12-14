/**
 * dev-server.mjs — 本地闭环服务（无需 Cloudflare 账号）
 * ---------------------------------------------------------------------------
 * 复用与 Worker 完全相同的 handler，只把 KV 换成文件存储，方便：
 *   1) ESP32 直接 http://<本机IP>:8787/api/config 拉配置（固件已支持明文 http）
 *   2) 浏览器打开 http://localhost:8787/ 用控制面板
 *
 * 用法：
 *   node web/dev-server.mjs [--port 8787] [--host 0.0.0.0] [--kv web/.kv.json]
 *
 * 说明：只监听局域网，无 TLS。仅用于本机/局域网的开发验证，不要暴露到公网。
 */

import http from "node:http";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { handle } from "./wloc-beacon.worker.js";

const __dirname = path.dirname(fileURLToPath(import.meta.url));

function arg(name, dflt) {
  const i = process.argv.indexOf(`--${name}`);
  return i > 0 && process.argv[i + 1] ? process.argv[i + 1] : dflt;
}

const PORT = parseInt(arg("port", "8787"), 10);
const HOST = arg("host", "0.0.0.0");
const KV_FILE = path.resolve(arg("kv", path.join(__dirname, ".kv.json")));

// ---- 文件版 KV（接口与 Cloudflare KV 一致：get/put/delete）
function loadKv() {
  try {
    return JSON.parse(fs.readFileSync(KV_FILE, "utf8"));
  } catch {
    return {};
  }
}

function saveKv(data) {
  fs.writeFileSync(KV_FILE, JSON.stringify(data, null, 2));
}

const env = {
  WLOC_KV: {
    async get(key) {
      const data = loadKv();
      const v = data[key];
      return v === undefined ? null : JSON.stringify(v);
    },
    async put(key, value) {
      const data = loadKv();
      data[key] = JSON.parse(value);
      saveKv(data);
    },
    async delete(key) {
      const data = loadKv();
      delete data[key];
      saveKv(data);
    }
  }
};

function bodyOf(req) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    req.on("data", (c) => chunks.push(c));
    req.on("end", () => resolve(Buffer.concat(chunks).toString("utf8")));
    req.on("error", reject);
  });
}

const server = http.createServer(async (req, res) => {
  const host = req.headers.host || `${HOST}:${PORT}`;
  const url = `http://${host}${req.url}`;

  const init = { method: req.method, headers: req.headers };
  if (req.method !== "GET" && req.method !== "HEAD") init.body = await bodyOf(req);

  let resp;
  try {
    resp = await handle(new Request(url, init), env);
  } catch (e) {
    res.writeHead(500, { "Content-Type": "application/json" });
    res.end(JSON.stringify({ ok: false, error: String(e && e.stack ? e.stack : e) }));
    return;
  }

  const headers = {};
  resp.headers.forEach((v, k) => { headers[k] = v; });
  const buf = Buffer.from(await resp.arrayBuffer());
  res.writeHead(resp.status, headers);
  res.end(buf);

  const tag = `${req.method} ${req.url} -> ${resp.status}`;
  console.log(`[${new Date().toLocaleTimeString()}] ${tag}`);
});

server.listen(PORT, HOST, () => {
  const nets = [];
  for (const list of Object.values(os.networkInterfaces())) {
    for (const n of list || []) {
      if (n.family === "IPv4" && !n.internal) nets.push(n.address);
    }
  }
  console.log("本地闭环服务已启动");
  console.log(`  面板      http://localhost:${PORT}/`);
  for (const ip of nets) console.log(`  局域网    http://${ip}:${PORT}/   <- ESP32 用这个`);
  console.log(`  ESP32     CONFIG_URL  = http://${nets[0] || "127.0.0.1"}:${PORT}/api/config`);
  console.log(`            HEARTBEAT_URL = http://${nets[0] || "127.0.0.1"}:${PORT}/api/heartbeat`);
  console.log(`  KV 文件   ${KV_FILE}`);
});
