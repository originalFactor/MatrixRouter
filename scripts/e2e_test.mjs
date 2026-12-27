#!/usr/bin/env node
// Live end-to-end test for MatrixRouter: spawns the gateway binary against a
// local mock upstream and verifies protocols, streaming, WebSocket, sessions,
// accounting, failures, sidecar integration and plugin loading.
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import crypto from "node:crypto";
import fs from "node:fs";
import http from "node:http";
import net from "node:net";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { createMockUpstream } from "./mock_upstream.mjs";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const E2E_DIR = path.join(ROOT, "build", "e2e");
const BINARY = process.env.MR_E2E_BINARY || path.join(ROOT, "build", process.platform === "win32" ? "matrixrouter.exe" : "matrixrouter");
const ADMIN_PASSWORD = "E2eAdminPass!";

let assertionCount = 0;
function ok(cond, message) {
  assertionCount++;
  assert.ok(cond, message);
}
function eq(actual, expected, message) {
  assertionCount++;
  assert.equal(actual, expected, message);
}

function freePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.on("error", reject);
    srv.listen(0, "127.0.0.1", () => {
      const port = srv.address().port;
      srv.close(() => resolve(port));
    });
  });
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

function createMockSmtp() {
  const messages = [];
  let connections = 0;
  const username = "e2e-smtp-user";
  const password = "e2e-smtp-pass";
  const verifyPlain = (b64) => {
    try {
      const decoded = Buffer.from(b64, "base64").toString("utf8");
      const parts = decoded.split("\0");
      return parts.length >= 3 && parts[1] === username && parts[2] === password;
    } catch {
      return false;
    }
  };
  return new Promise((resolve, reject) => {
    const server = net.createServer((socket) => {
      connections++;
      socket.write("220 mock ESMTP\r\n");
      let buffer = "";
      let inData = false;
      let dataLines = [];
      let authStep = 0;
      let authUser = "";
      const handleLine = (line) => {
        if (inData) {
          if (line === ".") {
            messages.push(dataLines.join("\r\n"));
            dataLines = [];
            inData = false;
            socket.write("250 2.0.0 OK queued\r\n");
          } else {
            dataLines.push(line.startsWith("..") ? line.slice(1) : line);
          }
          return;
        }
        if (authStep === 1) {
          authUser = Buffer.from(line, "base64").toString("utf8");
          authStep = 2;
          socket.write("334 UGFzc3dvcmQ6\r\n");
          return;
        }
        if (authStep === 2) {
          const pass = Buffer.from(line, "base64").toString("utf8");
          authStep = 0;
          if (authUser === username && pass === password) socket.write("235 2.7.0 OK\r\n");
          else socket.write("535 5.7.8 Authentication failed\r\n");
          return;
        }
        if (authStep === 3) {
          authStep = 0;
          if (verifyPlain(line)) socket.write("235 2.7.0 OK\r\n");
          else socket.write("535 5.7.8 Authentication failed\r\n");
          return;
        }
        const up = line.toUpperCase();
        if (up.startsWith("EHLO")) socket.write("250-mock\r\n250 AUTH PLAIN LOGIN\r\n");
        else if (up.startsWith("HELO")) socket.write("250 mock\r\n");
        else if (up.startsWith("AUTH PLAIN")) {
          const arg = line.slice(10).trim();
          if (!arg) {
            authStep = 3;
            socket.write("334 \r\n");
          } else if (verifyPlain(arg)) socket.write("235 2.7.0 OK\r\n");
          else socket.write("535 5.7.8 Authentication failed\r\n");
        } else if (up.startsWith("AUTH LOGIN")) {
          authStep = 1;
          socket.write("334 VXNlcm5hbWU6\r\n");
        } else if (up.startsWith("MAIL FROM")) socket.write("250 2.1.0 OK\r\n");
        else if (up.startsWith("RCPT TO")) socket.write("250 2.1.5 OK\r\n");
        else if (up === "DATA") {
          inData = true;
          socket.write("354 End data with <CR><LF>.<CR><LF>\r\n");
        } else if (up === "QUIT") {
          socket.write("221 2.0.0 Bye\r\n");
          socket.end();
        } else socket.write("500 Unknown command\r\n");
      };
      socket.on("data", (chunk) => {
        buffer += chunk.toString("utf8");
        let idx;
        while ((idx = buffer.indexOf("\r\n")) !== -1) {
          const line = buffer.slice(0, idx);
          buffer = buffer.slice(idx + 2);
          handleLine(line);
        }
      });
      socket.on("error", () => {});
    });
    server.on("error", reject);
    server.listen(0, "127.0.0.1", () => {
      resolve({
        port: server.address().port,
        messages,
        get connections() {
          return connections;
        },
        close: () => new Promise((r) => server.close(() => r())),
      });
    });
  });
}

function extractVerificationCode(rawMessage) {
  const plain = rawMessage.match(
    /Content-Type: text\/plain; charset=UTF-8\r\nContent-Transfer-Encoding: base64\r\n\r\n([\s\S]*?)\r\n--/,
  );
  if (plain) {
    const text = Buffer.from(plain[1].replace(/\r?\n/g, ""), "base64").toString("utf8");
    const m = text.match(/verification code is: (\d{6})/);
    if (m) return m[1];
  }
  return "";
}

async function waitFor(fn, timeoutMs = 15000, intervalMs = 150) {
  const deadline = Date.now() + timeoutMs;
  let lastErr;
  while (Date.now() < deadline) {
    try {
      const v = await fn();
      if (v) return v;
    } catch (err) {
      lastErr = err;
    }
    await sleep(intervalMs);
  }
  throw new Error(`waitFor timed out${lastErr ? `: ${lastErr.message}` : ""}`);
}

async function apiFetch(base, urlPath, { method = "GET", body, headers = {} } = {}) {
  const h = { ...headers };
  if (body !== undefined) h["content-type"] = "application/json";
  const res = await fetch(base + urlPath, {
    method,
    headers: h,
    body: body !== undefined ? JSON.stringify(body) : undefined,
  });
  const text = await res.text();
  let json = null;
  if (text) {
    try {
      json = JSON.parse(text);
    } catch {
      json = null;
    }
  }
  return { status: res.status, headers: res.headers, text, json };
}

async function adminReq(base, token, method, urlPath, body) {
  const res = await apiFetch(base, urlPath, {
    method,
    body,
    headers: { Authorization: `Bearer ${token}` },
  });
  if (res.status < 200 || res.status >= 300) {
    throw new Error(`admin ${method} ${urlPath} -> ${res.status}: ${res.text}`);
  }
  return res.json;
}

async function login(base, username, password) {
  const res = await apiFetch(base, "/api/auth/login", {
    method: "POST",
    body: { username, password },
  });
  if (res.status !== 200) throw new Error(`login ${username} failed: ${res.status} ${res.text}`);
  return res.json.token;
}

function sha256File(file) {
  return crypto.createHash("sha256").update(fs.readFileSync(file)).digest("hex");
}

function runProcess(command, args, { cwd, env, timeoutMs = 20000 } = {}) {
  return new Promise((resolve, reject) => {
    const child = spawn(command, args, { cwd, env, stdio: ["ignore", "pipe", "pipe"] });
    let stdout = "";
    let stderr = "";
    const timer = setTimeout(() => {
      child.kill();
      reject(new Error(`process timed out after ${timeoutMs}ms: ${command} ${args.join(" ")}`));
    }, timeoutMs);
    child.stdout.on("data", (d) => (stdout += d.toString()));
    child.stderr.on("data", (d) => (stderr += d.toString()));
    child.on("error", (err) => {
      clearTimeout(timer);
      reject(err);
    });
    child.on("close", (code, signal) => {
      clearTimeout(timer);
      resolve({ status: code, signal, stdout, stderr });
    });
  });
}

async function startGateway({ port, dbPath, keyPath, plugins, logName }) {
  const config = {
    listen: "127.0.0.1",
    port,
    threads: 2,
    database: dbPath,
    master_key_file: keyPath,
    log_level: "info",
    gateway: { worker_threads: 4, default_max_attempts: 3 },
    plugins: plugins || { enabled: false },
  };
  const cfgPath = path.join(E2E_DIR, `${logName}.config.json`);
  fs.writeFileSync(cfgPath, JSON.stringify(config, null, 2), "utf8");
  const logPath = path.join(E2E_DIR, `${logName}.log`);
  const logStream = fs.createWriteStream(logPath, { flags: "w" });
  const child = spawn(BINARY, ["--config", cfgPath], {
    cwd: ROOT,
    env: {
      ...process.env,
      MATRIXROUTER_ADMIN_PASSWORD: ADMIN_PASSWORD,
    },
    stdio: ["ignore", "pipe", "pipe"],
  });
  child.stdout.pipe(logStream);
  child.stderr.pipe(logStream);
  child.on("exit", () => logStream.end());
  const base = `http://127.0.0.1:${port}`;
  try {
    await waitFor(async () => {
      if (child.exitCode !== null) throw new Error(`gateway exited with code ${child.exitCode}`);
      const res = await apiFetch(base, "/health");
      return res.status === 200 && res.json?.status === "ok";
    }, 15000);
  } catch (err) {
    child.kill();
    const log = fs.existsSync(logPath) ? fs.readFileSync(logPath, "utf8") : "";
    throw new Error(`${err.message}\n--- ${logName}.log ---\n${log}`);
  }
  return { child, base, port, logPath };
}

async function setupProvider(base, adminToken, mockBase) {
  const mk = async (name, baseUrl, caps) => {
    const tpl = await adminReq(base, adminToken, "POST", "/api/provider-templates", {
      name,
    });
    const acct = await adminReq(base, adminToken, "POST", "/api/provider-accounts", {
      template_id: tpl.id,
      name: `${name}-acct`,
      base_urls: [baseUrl],
      models: caps.models,
      weight: 1,
    });
    return { tpl, acct };
  };
  const chat = await mk("chat", `${mockBase}/v1`, {
    models: ["chat-model", "chat-model-mini", "cron-only-model", "always-on-model", "slow-chat-model", "fail-model"],
  });
  await adminReq(base, adminToken, "POST", `/api/provider-accounts/${chat.acct.id}/keys`, {
    name: "k1",
    protocols: ["chat"],
    secret: "sk-e2e-key",
  });
  const resp = await mk("resp", `${mockBase}/v1`, {
    models: ["resp-model"],
  });
  await adminReq(base, adminToken, "POST", `/api/provider-accounts/${resp.acct.id}/keys`, {
    name: "k1",
    protocols: ["responses"],
    secret: "sk-e2e-key",
  });
  const anth = await mk("anth", `${mockBase}/v1`, {
    stream: true,
    tools: true,
    vision: false,
    models: ["claude-model"],
  });
  await adminReq(base, adminToken, "POST", `/api/provider-accounts/${anth.acct.id}/keys`, {
    name: "k1",
    protocols: ["messages"],
    auth_style: "x-api-key",
    secret: "sk-e2e-anthropic",
  });
  return { chat, resp, anth };
}

async function createUserWithKey(base, adminToken, username, creditMicros) {
  const created = await adminReq(base, adminToken, "POST", "/api/users", {
    username,
    role: "user",
  });
  const password = "UserPass123!";
  const accepted = await apiFetch(base, "/api/auth/accept-invite", {
    method: "POST",
    body: { token: created.invite_token, password },
  });
  eq(accepted.status, 200, `accept invite ${username}`);
  const userToken = await login(base, username, password);
  const userId = created.user.id;
  if (creditMicros) {
    await adminReq(base, adminToken, "POST", `/api/users/${userId}/wallet/adjust`, {
      amount_micros: creditMicros,
      idempotency_key: `e2e-credit-${username}-${Date.now()}`,
      note: "e2e credit",
    });
  }
  const keyRes = await apiFetch(base, "/api/me/api-keys", {
    method: "POST",
    body: { label: "e2e" },
    headers: { Authorization: `Bearer ${userToken}` },
  });
  eq(keyRes.status, 201, `create api key ${username}`);
  return { userId, userToken, apiKey: keyRes.json.key };
}

async function walletMicros(base, adminToken, userId) {
  const detail = await adminReq(base, adminToken, "GET", `/api/users/${userId}`);
  return detail.wallet.balance_micros;
}

// Minimal raw WebSocket client (Node's global WebSocket cannot set Authorization headers).
function wsConnect(port, urlPath, headers) {
  return new Promise((resolve, reject) => {
    const key = crypto.randomBytes(16).toString("base64");
    const req = http.request({
      host: "127.0.0.1",
      port,
      path: urlPath,
      headers: {
        Connection: "Upgrade",
        Upgrade: "websocket",
        "Sec-WebSocket-Key": key,
        "Sec-WebSocket-Version": "13",
        ...headers,
      },
    });
    req.on("error", reject);
    req.on("response", (res) => {
      reject(new Error(`websocket upgrade rejected with HTTP ${res.statusCode}`));
    });
    req.on("upgrade", (_res, socket, head) => {
      const messages = [];
      const waiters = [];
      let buf = Buffer.alloc(0);
      let closed = false;
      let frag = null;
      const notify = () => {
        for (let i = waiters.length - 1; i >= 0; i--) {
          const w = waiters[i];
          const hit = messages.find(w.predicate);
          if (hit) {
            clearTimeout(w.timer);
            waiters.splice(i, 1);
            w.resolve(hit);
          }
        }
      };
      const feed = (chunk) => {
        buf = Buffer.concat([buf, chunk]);
        while (true) {
          if (buf.length < 2) return;
          const b0 = buf[0];
          const b1 = buf[1];
          let len = b1 & 0x7f;
          let off = 2;
          if (len === 126) {
            if (buf.length < 4) return;
            len = buf.readUInt16BE(2);
            off = 4;
          } else if (len === 127) {
            if (buf.length < 10) return;
            len = Number(buf.readBigUInt64BE(2));
            off = 10;
          }
          const masked = (b1 & 0x80) !== 0;
          let maskKey = null;
          if (masked) {
            if (buf.length < off + 4) return;
            maskKey = buf.subarray(off, off + 4);
            off += 4;
          }
          if (buf.length < off + len) return;
          const payload = Buffer.from(buf.subarray(off, off + len));
          if (masked) {
            for (let i = 0; i < payload.length; i++) payload[i] ^= maskKey[i % 4];
          }
          const opcode = b0 & 0x0f;
          const fin = (b0 & 0x80) !== 0;
          buf = buf.subarray(off + len);
          if (opcode === 0x1 || opcode === 0x0) {
            frag = frag ? Buffer.concat([frag, payload]) : payload;
            if (fin) {
              messages.push(frag.toString("utf8"));
              frag = null;
              notify();
            }
          } else if (opcode === 0x8) {
            closed = true;
            notify();
          } else if (opcode === 0x9) {
            // Pong (masked empty payload).
            socket.write(Buffer.from([0x8a, 0x80, 0, 0, 0, 0]));
          }
        }
      };
      feed(head);
      socket.on("data", feed);
      socket.on("error", () => {
        closed = true;
        notify();
      });
      socket.on("close", () => {
        closed = true;
        notify();
      });
      const client = {
        messages,
        get closed() {
          return closed;
        },
        sendText(text) {
          const payload = Buffer.from(text, "utf8");
          const mask = crypto.randomBytes(4);
          let header;
          if (payload.length < 126) {
            header = Buffer.from([0x81, 0x80 | payload.length]);
          } else if (payload.length < 65536) {
            header = Buffer.alloc(4);
            header[0] = 0x81;
            header[1] = 0x80 | 126;
            header.writeUInt16BE(payload.length, 2);
          } else {
            header = Buffer.alloc(10);
            header[0] = 0x81;
            header[1] = 0x80 | 127;
            header.writeBigUInt64BE(BigInt(payload.length), 2);
          }
          const masked = Buffer.alloc(payload.length);
          for (let i = 0; i < payload.length; i++) masked[i] = payload[i] ^ mask[i % 4];
          socket.write(Buffer.concat([header, mask, masked]));
        },
        waitFor(predicate, timeoutMs = 8000) {
          const hit = messages.find(predicate);
          if (hit) return Promise.resolve(hit);
          return new Promise((resolve, reject) => {
            const timer = setTimeout(() => {
              reject(
                new Error(
                  `websocket waitFor timeout; closed=${closed}; messages=${JSON.stringify(messages)}`,
                ),
              );
            }, timeoutMs);
            waiters.push({ predicate, resolve, reject, timer });
          });
        },
        close() {
          socket.end();
        },
      };
      resolve(client);
    });
    req.end();
  });
}

async function main() {
  if (!fs.existsSync(BINARY)) throw new Error(`gateway binary not found: ${BINARY}`);
  fs.rmSync(E2E_DIR, { recursive: true, force: true });
  fs.mkdirSync(E2E_DIR, { recursive: true });

  const mock = createMockUpstream();
  const mockPort = await mock.listen(0);
  const mockBase = `http://127.0.0.1:${mockPort}`;
  const mockSmtp = await createMockSmtp();
  const mainPort = await freePort();
  const pluginPort = await freePort();
  let gw;
  let gw2;
  const cleanup = () => {
    if (gw?.child && gw.child.exitCode === null) gw.child.kill();
    if (gw2?.child && gw2.child.exitCode === null) gw2.child.kill();
  };
  process.on("exit", cleanup);

  try {
    console.log(`[e2e] mock upstream ${mockBase}; gateway port ${mainPort}`);
    const checkinDir = path.join(ROOT, "plugins", "examples", "checkin-demo");
    const mainPlugins = {
      enabled: true,
      timeout_ms: 500,
      js_timeout_ms: 3000,
      slow_hook_warn_ms: 50,
      observation_fail_policy: "fail_open",
      allow: [
        {
          id: "checkin-demo",
          path: checkinDir.replace(/\\/g, "/"),
          net_allowlist: ["127.0.0.1"],
          allow_private: true,
          granted_capabilities: [
            "log",
            "metrics",
            "request_kv",
            "outbound_fetch",
            "persistent_kv",
            "timers",
            "provider_context",
            "secrets",
            "config_schema",
            "route_register",
            "frontend_assets",
          ],
        },
      ],
    };
    gw = await startGateway({
      port: mainPort,
      dbPath: path.join("build", "e2e", "main.db"),
      keyPath: path.join("build", "e2e", "main.key"),
      logName: "gateway",
      plugins: mainPlugins,
    });
    const base = gw.base;
    const home = await apiFetch(base, "/");
    eq(home.status, 200, "GET / serves the homepage");
    ok((home.headers.get("content-type") || "").includes("text/html"), "homepage is HTML");
    ok(home.text.includes('id="app"'), "homepage embeds the frontend entry");
    const adminToken = await login(base, "admin", ADMIN_PASSWORD);
    const providers = await setupProvider(base, adminToken, mockBase);

    await adminReq(base, adminToken, "POST", "/api/price-versions", {
      model_pattern: "*",
      input_per_million_micros: 1000000,
      output_per_million_micros: 2000000,
    });

    // Pricing semantics: longest model match, cron-gated windows, rejected removed fields.
    const pricingUser = await createUserWithKey(base, adminToken, "pricing-user", 5_000_000);
    const pricingAuth = { Authorization: `Bearer ${pricingUser.apiKey}` };
    const pMini = await adminReq(base, adminToken, "POST", "/api/price-versions", {
      model_pattern: "*chat-model-mini*",
      input_per_million_micros: 100000,
      output_per_million_micros: 100000,
    });
    const pBroad = await adminReq(base, adminToken, "POST", "/api/price-versions", {
      model_pattern: "*chat-model*",
      input_per_million_micros: 500000,
      output_per_million_micros: 500000,
    });
    // Both patterns are more specific than "*"; "chat-model-mini" must hit pMini.
    const miniReq = await apiFetch(base, "/v1/chat/completions", {
      method: "POST",
      headers: pricingAuth,
      body: { model: "chat-model-mini", messages: [{ role: "user", content: "hi" }] },
    });
    eq(miniReq.status, 200, `longest-match chat request (${miniReq.text})`);
    const miniDetail = await adminReq(base, adminToken, "GET", `/api/requests/${miniReq.headers.get("x-matrixrouter-request-id")}`);
    eq(miniDetail.usage.price_version_id, pMini.id, "longest match binds mini price version");
    eq(miniDetail.billing.amount_micros, 2, "mini price bills 10*0.1 + 5*0.1 micros (ceil -> 1+1)");
    ok(!("provider_cost_micros" in (miniDetail.usage || {})), "usage payload has no provider_cost_micros");
    ok(!("provider_cost_micros" in (miniDetail.billing || {})), "billing payload has no provider_cost_micros");

    // Remove the catch-all "*" so cron gating is observable: a cron-gated price
    // must not fall back to another pattern at evaluation time.
    const allPrices = await adminReq(base, adminToken, "GET", "/api/price-versions");
    const catchAll = allPrices.price_versions.find((p) => p.model_pattern === "*");
    await adminReq(base, adminToken, "DELETE", `/api/price-versions/${catchAll.id}`);
    // Cron-gated price: not active now (Jan 1 only), so the model is unpriced.
    const pCron = await adminReq(base, adminToken, "POST", "/api/price-versions", {
      model_pattern: "cron-only-model",
      effective_crons: ["0 0 1 1 *"],
      input_per_million_micros: 1000000,
      output_per_million_micros: 1000000,
    });
    const cronReq = await apiFetch(base, "/v1/chat/completions", {
      method: "POST",
      headers: pricingAuth,
      body: { model: "cron-only-model", messages: [{ role: "user", content: "hi" }] },
    });
    eq(cronReq.status, 400, "cron-gated inactive model rejected");
    eq(cronReq.json?.error?.code, "price_not_configured", "cron-gated inactive model code");
    // Always-on cron ("* * * * *") is active now.
    const pAlways = await adminReq(base, adminToken, "POST", "/api/price-versions", {
      model_pattern: "always-on-model",
      effective_crons: ["* * * * *"],
      input_per_million_micros: 1000000,
      output_per_million_micros: 1000000,
    });
    const alwaysReq = await apiFetch(base, "/v1/chat/completions", {
      method: "POST",
      headers: pricingAuth,
      body: { model: "always-on-model", messages: [{ role: "user", content: "hi" }] },
    });
    eq(alwaysReq.status, 200, `always-on cron model active (${alwaysReq.text})`);
    const alwaysDetail = await adminReq(base, adminToken, "GET", `/api/requests/${alwaysReq.headers.get("x-matrixrouter-request-id")}`);
    eq(alwaysDetail.usage.price_version_id, pAlways.id, "always-on cron binds its price version");
    await adminReq(base, adminToken, "POST", "/api/price-versions", {
      model_pattern: "*",
      input_per_million_micros: 1000000,
      output_per_million_micros: 2000000,
    });

    const pBadCron = await apiFetch(base, "/api/price-versions", {
      method: "POST",
      headers: { Authorization: `Bearer ${adminToken}` },
      body: { model_pattern: "bad-cron", effective_crons: ["not a cron"] },
    });
    eq(pBadCron.status, 400, "invalid effective cron rejected");
    const pRemoved = await apiFetch(base, "/api/price-versions", {
      method: "POST",
      headers: { Authorization: `Bearer ${adminToken}` },
      body: { model_pattern: "x", provider: "p1", input_per_million_micros: 1 },
    });
    eq(pRemoved.status, 400, "removed provider field rejected");
    const priceList = await adminReq(base, adminToken, "GET", "/api/price-versions");
    eq(priceList.limit, 20, "price list defaults to 20 per page");
    eq(priceList.offset, 0, "price list defaults to offset 0");
    eq(typeof priceList.total, "number", "price list exposes total");
    ok(priceList.total >= priceList.price_versions.length, "price list total covers page");
    const pricePage = await adminReq(base, adminToken, "GET", "/api/price-versions?limit=1&offset=1");
    eq(pricePage.limit, 1, "price list honors limit");
    eq(pricePage.offset, 1, "price list honors offset");
    eq(pricePage.price_versions.length, 1, "price page returns requested slice");
    const listedMini = priceList.price_versions.find((p) => p.id === pMini.id);
    ok(listedMini && Array.isArray(listedMini.effective_crons), "price list exposes effective_crons");
    ok(!("provider" in listedMini) && !("currency" in listedMini), "price list omits provider/currency");
    const listedCron = priceList.price_versions.find((p) => p.id === pCron.id);
    eq(listedCron.effective_crons.length, 1, "effective cron persisted");
    // Prices referenced by history cannot be deleted; park them on an unused
    // pattern so they do not interfere with the rest of the suite.
    for (const id of [pMini.id, pBroad.id, pCron.id, pAlways.id]) {
      await adminReq(base, adminToken, "PATCH", `/api/price-versions/${id}`, {
        model_pattern: `parked-${id}`,
        effective_crons: [],
      });
    }

    // Catalog sync: provider-qualified ids are normalized + deduplicated.
    const sync1 = await adminReq(base, adminToken, "POST", "/api/price-versions/sync-catalog", {
      url: `${mockBase}/catalog`,
    });
    eq(sync1.ok, true, "catalog sync ok");
    eq(sync1.created, 2, `catalog sync creates two deduped models (${JSON.stringify(sync1)})`);
    const syncedList = await adminReq(base, adminToken, "GET", "/api/price-versions");
    const syncedModel = syncedList.price_versions.find((p) => p.model_pattern === "claude-sync-model");
    ok(syncedModel, "synced model uses normalized name (no bedrock/openrouter prefix)");
    eq(syncedModel.input_per_million_micros, 2000000, "bedrock row wins duplicate (2 USD/M)");
    eq(syncedModel.output_per_million_micros, 8000000, "bedrock output price (8 USD/M)");
    ok(!syncedList.price_versions.some((p) => p.model_pattern.includes("anthropic.") ||
      p.model_pattern.includes("/")), "no provider-qualified patterns created");
    const syncedLatest = syncedList.price_versions.find((p) => p.model_pattern === "sync-latest");
    ok(syncedLatest, "openrouter '~vendor/sync-latest' normalizes to sync-latest");
    eq(syncedLatest.input_per_million_micros, 1000000, "sync-latest input price (1 USD/M)");
    const sync2 = await adminReq(base, adminToken, "POST", "/api/price-versions/sync-catalog", {
      url: `${mockBase}/catalog`,
    });
    eq(sync2.created, 0, "second sync creates nothing");
    eq(sync2.unchanged, 2, "second sync reports both unchanged");
    eq(sync2.updated, 0, "second sync updates nothing");
    const badSync = await apiFetch(base, "/api/price-versions/sync-catalog", {
      method: "POST",
      headers: { Authorization: `Bearer ${adminToken}` },
      body: { url: `${mockBase}/missing-catalog-path` },
    });
    eq(badSync.status, 502, "bad catalog URL returns 502");
    eq(badSync.json?.error?.code, "catalog_fetch_failed", "bad catalog URL error code");

    const bob = await createUserWithKey(base, adminToken, "bob", 10_000_000);
    const bobAuth = { Authorization: `Bearer ${bob.apiKey}` };
    console.log("[e2e] setup complete");

    // 1. Models list --------------------------------------------------------
    const models = await apiFetch(base, "/v1/models", { headers: bobAuth });
    eq(models.status, 200, "GET /v1/models");
    const modelIds = (models.json.data || []).map((m) => m.id);
    for (const m of ["chat-model", "resp-model", "claude-model", "fail-model"]) {
      ok(modelIds.includes(m), `/v1/models includes ${m}`);
    }

    // 2. OpenAI Chat non-stream + session + accounting ---------------------
    let beforeCount = mock.state.requests.length;
    const chat1 = await apiFetch(base, "/v1/chat/completions", {
      method: "POST",
      headers: bobAuth,
      body: { model: "chat-model", messages: [{ role: "user", content: "hi" }] },
    });
    eq(chat1.status, 200, `chat non-stream status (${chat1.text})`);
    eq(chat1.json.choices?.[0]?.message?.content, "Hello from mock", "chat content");
    ok(chat1.json.usage, "chat usage present");
    const sessionId = chat1.headers.get("x-matrixrouter-session-id");
    ok(sessionId && sessionId.length > 8, "gateway returns session id header");
    const requestId1 = chat1.headers.get("x-matrixrouter-request-id");
    ok(requestId1, "gateway returns request id header");

    const upstream1 = mock.state.requests.slice(beforeCount);
    eq(upstream1.length, 1, "one upstream call for chat");
    eq(upstream1[0].path, "/v1/chat/completions", "chat upstream path");
    eq(upstream1[0].headers.authorization, "Bearer sk-e2e-key", "provider bearer key injected");
    eq(upstream1[0].body.model, "chat-model", "upstream model");

    const reqDetail1 = await adminReq(base, adminToken, "GET", `/api/requests/${requestId1}`);
    eq(reqDetail1.request.status, "succeeded", "request succeeded");
    eq(reqDetail1.usage.total_tokens, 15, "usage total tokens");
    eq(reqDetail1.billing.amount_micros, 20, "billing amount (10*1 + 5*2 micros)");
    eq(reqDetail1.billing.status, "settled", "billing settled");
    eq(await walletMicros(base, adminToken, bob.userId), 10_000_000 - 20, "wallet charged 20 micros");

    const sessions1 = await adminReq(base, adminToken, "GET", `/api/sessions?user_id=${bob.userId}`);
    const sess = sessions1.sessions.find((s) => s.id === sessionId);
    ok(sess, "session created for user");
    const sessDetail1 = await adminReq(base, adminToken, "GET", `/api/sessions/${sessionId}`);
    eq(sessDetail1.messages.length, 2, "session has user+assistant messages");

    // 3. OpenAI Chat SSE stream in same session -----------------------------
    beforeCount = mock.state.requests.length;
    const chatStream = await apiFetch(base, "/v1/chat/completions", {
      method: "POST",
      headers: { ...bobAuth, "X-MatrixRouter-Session-Id": sessionId },
      body: { model: "chat-model", stream: true, messages: [{ role: "user", content: "stream hi" }] },
    });
    eq(chatStream.status, 200, "chat stream status");
    ok((chatStream.headers.get("content-type") || "").includes("text/event-stream"), "chat SSE content-type");
    ok(chatStream.text.includes("Hello "), "chat SSE first delta");
    ok(chatStream.text.includes("from mock"), "chat SSE second delta");
    ok(chatStream.text.includes("[DONE]"), "chat SSE [DONE]");
    const upstreamStream = mock.state.requests.slice(beforeCount);
    eq(upstreamStream.length, 1, "one upstream call for chat stream");
    ok(
      Array.isArray(upstreamStream[0].body.messages) && upstreamStream[0].body.messages.length >= 3,
      `session history sent upstream on second turn (${JSON.stringify(upstreamStream[0].body.messages)})`,
    );
    const sessDetail2 = await adminReq(base, adminToken, "GET", `/api/sessions/${sessionId}`);
    eq(sessDetail2.messages.length, 4, "session has 4 messages after second turn");

    // 3b. Slow upstream stream: frames are 400ms apart (> the 250ms read
    //     slice), exercising the pending-read continuation path.
    const slowStream = await apiFetch(base, "/v1/chat/completions", {
      method: "POST",
      headers: bobAuth,
      body: { model: "slow-chat-model", stream: true, messages: [{ role: "user", content: "slow" }] },
    });
    eq(slowStream.status, 200, "slow chat stream status");
    ok(slowStream.text.includes("Hello "), "slow stream first delta");
    ok(slowStream.text.includes("from mock"), "slow stream second delta");
    ok(slowStream.text.includes("[DONE]"), "slow stream [DONE]");

    // 4. OpenAI Responses same-protocol (non-stream + stream) --------------
    const resp1 = await apiFetch(base, "/v1/responses", {
      method: "POST",
      headers: bobAuth,
      body: { model: "resp-model", input: "hello responses" },
    });
    eq(resp1.status, 200, `responses non-stream status (${resp1.text})`);
    ok(resp1.text.includes("Hello from responses"), "responses output text");
    const respStream = await apiFetch(base, "/v1/responses", {
      method: "POST",
      headers: bobAuth,
      body: { model: "resp-model", input: "hello stream", stream: true },
    });
    eq(respStream.status, 200, "responses stream status");
    ok(respStream.text.includes("response.output_text.delta"), "responses SSE delta event");
    ok(respStream.text.includes("response.completed"), "responses SSE completed event");
    ok(respStream.text.includes("from responses"), "responses SSE text");

    // 5. Anthropic Messages same-protocol (non-stream + stream) ------------
    beforeCount = mock.state.requests.length;
    const anth1 = await apiFetch(base, "/v1/messages", {
      method: "POST",
      headers: { ...bobAuth, "anthropic-version": "2023-06-01" },
      body: { model: "claude-model", max_tokens: 64, messages: [{ role: "user", content: "hi" }] },
    });
    eq(anth1.status, 200, `anthropic non-stream status (${anth1.text})`);
    ok(anth1.text.includes("Hello from anthropic"), "anthropic content");
    const upstreamAnth = mock.state.requests.slice(beforeCount);
    eq(upstreamAnth.length, 1, "one upstream call for anthropic");
    eq(upstreamAnth[0].path, "/v1/messages", "anthropic upstream path");
    eq(upstreamAnth[0].headers["x-api-key"], "sk-e2e-anthropic", "x-api-key auth style");
    const anthStream = await apiFetch(base, "/v1/messages", {
      method: "POST",
      headers: { ...bobAuth, "anthropic-version": "2023-06-01" },
      body: { model: "claude-model", max_tokens: 64, stream: true, messages: [{ role: "user", content: "hi" }] },
    });
    eq(anthStream.status, 200, "anthropic stream status");
    ok(anthStream.text.includes("message_start"), "anthropic SSE message_start");
    ok(anthStream.text.includes("content_block_delta"), "anthropic SSE content_block_delta");
    ok(anthStream.text.includes("message_stop"), "anthropic SSE message_stop");
    ok(anthStream.text.includes("from anthropic"), "anthropic SSE text");

    // 6. Cross-protocol conversions ----------------------------------------
    beforeCount = mock.state.requests.length;
    const crossA = await apiFetch(base, "/v1/messages", {
      method: "POST",
      headers: { ...bobAuth, "anthropic-version": "2023-06-01" },
      body: { model: "chat-model", max_tokens: 64, messages: [{ role: "user", content: "hi" }] },
    });
    eq(crossA.status, 200, `anthropic client -> chat upstream (${crossA.text})`);
    ok(crossA.text.includes("Hello from mock"), "cross anthropic->chat content");
    eq(mock.state.requests[beforeCount].path, "/v1/chat/completions", "cross upstream uses chat path");
    eq(mock.state.requests[beforeCount].body.model, "chat-model", "cross upstream model chat-model");

    beforeCount = mock.state.requests.length;
    const crossB = await apiFetch(base, "/v1/chat/completions", {
      method: "POST",
      headers: bobAuth,
      body: { model: "claude-model", messages: [{ role: "user", content: "hi" }] },
    });
    eq(crossB.status, 200, `chat client -> anthropic upstream (${crossB.text})`);
    eq(crossB.json.choices?.[0]?.message?.content, "Hello from anthropic", "cross chat->anthropic content");
    eq(mock.state.requests[beforeCount].path, "/v1/messages", "cross upstream uses anthropic path");

    const crossStream = await apiFetch(base, "/v1/messages", {
      method: "POST",
      headers: { ...bobAuth, "anthropic-version": "2023-06-01" },
      body: {
        model: "chat-model",
        max_tokens: 64,
        stream: true,
        messages: [{ role: "user", content: "hi stream" }],
      },
    });
    eq(crossStream.status, 200, "cross anthropic stream status");
    ok(crossStream.text.includes("message_start"), "cross stream message_start");
    ok(crossStream.text.includes("content_block_delta"), "cross stream content_block_delta");
    ok(crossStream.text.includes("message_stop"), "cross stream message_stop");
    ok(crossStream.text.includes("Hello "), "cross stream text delta");
    console.log("[e2e] protocols and streaming ok");

    // 6a. Layered provider model: new-shape template (common config only),
    //     one provider with two keys overriding protocols/models/auth style,
    //     cross-protocol conversion through each key and /v1/models
    //     aggregation from effective per-key model lists.
    {
      const layerTpl = await adminReq(base, adminToken, "POST", "/api/provider-templates", {
        name: "layered-common",
        headers: { "X-Layer-Template": "1" },
        timeouts: { connect_ms: 5000 },
        retry: { max_attempts: 2, backoff_ms: 1 },
        compaction: { max_items: 50, target_ratio: 0.5 },
      });
      ok(!layerTpl.protocol && !layerTpl.base_url, "new-shape template omits protocol/base_url");
      eq(layerTpl.headers?.["X-Layer-Template"], "1", "template headers persisted");
      eq(layerTpl.compaction?.max_items, 50, "template compaction persisted");

      const layerProv = await adminReq(base, adminToken, "POST", "/api/provider-accounts", {
        name: "layered-provider",
        template_ids: [layerTpl.id],
        base_urls: [`${mockBase}/v1`],
        models: [],
        task_config: { custom: { enabled: false } },
        config: { headers: { "X-Layer-Provider": "1" } },
        weight: 1,
        status: "active",
      });
      eq(layerProv.base_urls?.[0], `${mockBase}/v1`, "provider base_urls persisted");
      eq(layerProv.template_ids?.[0], layerTpl.id, "provider template_ids persisted");
      eq(layerProv.models.length, 0, "provider uses per-key models");
      eq(layerProv.task_config?.custom?.enabled, false, "provider task_config persisted");

      const layerKeyChat = await adminReq(
        base,
        adminToken,
        "POST",
        `/api/provider-accounts/${layerProv.id}/keys`,
        {
          name: "chat-key",
          secret: "sk-e2e-key",
          protocols: ["chat"],
          models: ["layer-chat-model"],
        },
      );
      eq(layerKeyChat.protocols?.[0], "chat", "chat key protocols persisted");
      eq(layerKeyChat.models?.[0], "layer-chat-model", "chat key models persisted");
      ok(layerKeyChat.auth_style === null, "chat key uses default bearer");

      const layerKeyMsg = await adminReq(
        base,
        adminToken,
        "POST",
        `/api/provider-accounts/${layerProv.id}/keys`,
        {
          name: "messages-key",
          secret: "sk-e2e-anthropic",
          protocols: ["messages"],
          models: ["layer-claude-model"],
          auth_style: "x-api-key",
        },
      );
      eq(layerKeyMsg.protocols?.[0], "messages", "messages key protocols persisted");
      eq(layerKeyMsg.models?.[0], "layer-claude-model", "messages key models persisted");
      eq(layerKeyMsg.auth_style, "x-api-key", "messages key auth style override persisted");

      const layeredUser = await createUserWithKey(base, adminToken, "layered-user", 5_000_000);
      const layeredAuth = { Authorization: `Bearer ${layeredUser.apiKey}` };

      // Chat inbound, model owned by the messages-only key -> converted to
      // /v1/messages using the key-level x-api-key override; layered headers
      // from template + provider reach the upstream.
      beforeCount = mock.state.requests.length;
      const layerChat = await apiFetch(base, "/v1/chat/completions", {
        method: "POST",
        headers: layeredAuth,
        body: { model: "layer-claude-model", messages: [{ role: "user", content: "hi" }] },
      });
      eq(layerChat.status, 200, `layered chat -> messages status (${layerChat.text})`);
      eq(layerChat.json.choices?.[0]?.message?.content, "Hello from anthropic", "layered chat model conversation content");
      const layerUpA = mock.state.requests.slice(beforeCount);
      eq(layerUpA.length, 1, "one upstream call for layered chat model");
      eq(layerUpA[0].path, "/v1/messages", "chat inbound uses messages upstream for messages-only key");
      eq(layerUpA[0].headers["x-api-key"], "sk-e2e-anthropic", "key auth style override applies");
      eq(layerUpA[0].headers["x-layer-template"], "1", "template header reaches upstream");
      eq(layerUpA[0].headers["x-layer-provider"], "1", "provider header reaches upstream");
      eq(layerUpA[0].body.model, "layer-claude-model", "layered upstream model uses key model list");

      // Messages inbound, model owned by the chat-only key -> converted to
      // /v1/chat/completions with the provider's bearer auth.
      beforeCount = mock.state.requests.length;
      const layerMsg = await apiFetch(base, "/v1/messages", {
        method: "POST",
        headers: { ...layeredAuth, "anthropic-version": "2023-06-01" },
        body: {
          model: "layer-chat-model",
          max_tokens: 64,
          messages: [{ role: "user", content: "hi" }],
        },
      });
      eq(layerMsg.status, 200, `layered messages -> chat status (${layerMsg.text})`);
      ok(layerMsg.text.includes("Hello from mock"), "layered messages -> chat content");
      const layerUpB = mock.state.requests.slice(beforeCount);
      eq(layerUpB.length, 1, "one upstream call for layered messages model");
      eq(layerUpB[0].path, "/v1/chat/completions", "messages inbound uses chat upstream for chat-only key");
      eq(layerUpB[0].headers.authorization, "Bearer sk-e2e-key", "chat key uses provider bearer secret");
      eq(layerUpB[0].body.model, "layer-chat-model", "chat key upstream model");

      // Responses inbound, messages upstream conversion.
      beforeCount = mock.state.requests.length;
      const layerResp = await apiFetch(base, "/v1/responses", {
        method: "POST",
        headers: layeredAuth,
        body: { model: "layer-claude-model", input: "hello layered responses" },
      });
      eq(layerResp.status, 200, `layered responses -> messages status (${layerResp.text})`);
      ok(layerResp.text.includes("Hello from anthropic"), "layered responses -> messages content");
      eq(mock.state.requests[beforeCount]?.path, "/v1/messages", "responses inbound uses messages upstream");

      // Empty provider list enables per-key models.
      const layerModels = await apiFetch(base, "/v1/models", { headers: layeredAuth });
      eq(layerModels.status, 200, "layered GET /v1/models");
      const layerModelIds = (layerModels.json.data || []).map((m) => m.id);
      ok(layerModelIds.includes("layer-chat-model"), "/v1/models includes chat key model");
      ok(layerModelIds.includes("layer-claude-model"), "/v1/models includes messages key model");
      ok(!layerModelIds.includes("layer-provider-model"), "unconfigured model excluded");
      eq(new Set(layerModelIds).size, layerModelIds.length, "/v1/models ids are deduplicated");

      // Key model filters are enforced on routing: provider default model has
      // no eligible key and must fail before any upstream call.
      beforeCount = mock.state.requests.length;
      const layerFiltered = await apiFetch(base, "/v1/chat/completions", {
        method: "POST",
        headers: layeredAuth,
        body: { model: "layer-provider-model", messages: [{ role: "user", content: "hi" }] },
      });
      eq(layerFiltered.status, 400, "unrouted provider default model returns unsupported_capability");
      eq(layerFiltered.json?.error?.code, "unsupported_capability", "key model filter yields no eligible candidate");
      eq(mock.state.requests.length, beforeCount, "no upstream call for filtered model");
      const providerPath = `/api/provider-accounts/${layerProv.id}`;
      const modelNames = async () => {
        const response = await apiFetch(base, "/v1/models", { headers: layeredAuth });
        eq(response.status, 200, "list effective models");
        return response.json.data.map((m) => m.id);
      };
      const pool = await adminReq(base, adminToken, "PATCH", providerPath, {
        models: ["layer-provider-model"],
        model_mapping: { public: { upstream: "layer-provider-model", mode: "replace" } },
      });
      ok("priority" in pool && "model_mapping" in pool &&
        !("auth_style" in pool || "protocols" in pool), "provider DTO uses canonical account fields");
      ok(!("base_url" in layerKeyChat || "model_mapping" in layerTpl), "key and template fields removed");
      const pooled = await modelNames();
      ok(pooled.includes("public") && !pooled.includes("layer-provider-model"), "replace hides target");
      ok(!pooled.includes("layer-chat-model") && !pooled.includes("layer-claude-model"), "pool overrides both keys");
      await adminReq(base, adminToken, "PATCH", `/api/provider-keys/${layerKeyChat.id}`, { models: [] });
      beforeCount = mock.state.requests.length;
      await modelNames();
      eq(mock.state.requests.length, beforeCount, "pool suppresses discovery");
      await adminReq(base, adminToken, "PATCH", providerPath, {
        models: [],
        model_mapping: { public: { upstream: "discovered", mode: "alias" } },
      });
      const discovered = await modelNames();
      ok(discovered.includes("public") && discovered.includes("discovered"), "alias retains discovered target");
      ok(discovered.includes("layer-claude-model"), "manual key list restored");
      const mapped = await apiFetch(base, "/v1/chat/completions", {
        method: "POST", headers: layeredAuth,
        body: { model: "public", messages: [{ role: "user", content: "hi" }] },
      });
      eq(mapped.status, 200, "discovered alias routes");
      eq(mock.state.requests.at(-1).body.model, "discovered", "mapped upstream model");
      eq(mock.state.requests.slice(beforeCount).filter((r) => r.path === "/v1/models").length, 1, "discovery cached");
      await adminReq(base, adminToken, "PATCH", providerPath, { status: "disabled" });
      console.log("[e2e] layered provider routing ok");
    }

    // 6b. Auto-compaction: item-count trigger, stateless cache hit/rebuild,
    //     four-level degradation chain, cross-provider summary, fail-open and
    //     manual compaction with seq ordering.
    {
      const cmpDefaults = await adminReq(base, adminToken, "GET", "/api/compaction-config");
      eq(cmpDefaults.max_requests, 0, "rotation disabled by default");
      eq(cmpDefaults.max_ratio, null, "forced compression disabled by default");
      eq(cmpDefaults.timeout_ms, 15000, "shared compaction timeout");
      eq(cmpDefaults.max_items, 80, "compaction default max_items");
      eq(cmpDefaults.target_ratio, 0.5, "compaction default target_ratio");
      ok(cmpDefaults.summary_prompt.includes("{conversation}"), "compaction default summary prompt template");
      const cmpBad = await apiFetch(base, "/api/compaction-config", {
        method: "PUT",
        headers: { Authorization: `Bearer ${adminToken}` },
        body: { max_items: 4, target_ratio: 1.1 },
      });
      eq(cmpBad.status, 400, "compaction config rejects target_ratio > 1");
      eq(cmpBad.json?.error?.code, "invalid_argument", "compaction config validation error code");
      for (const patch of [
        { max_ratio: 0 },
        { max_requests: -1 },
        { timeout_ms: 99 },
        { compact_endpoint_path: "https://another.example/compact" },
      ]) {
        const invalid = await apiFetch(base, "/api/compaction-config", {
          method: "PUT",
          headers: { Authorization: `Bearer ${adminToken}` },
          body: patch,
        });
        eq(invalid.status, 400, `reject invalid compaction field ${Object.keys(patch)[0]}`);
      }
      const setCompaction = async (patch) => {
        const res = await apiFetch(base, "/api/compaction-config", {
          method: "PUT",
          headers: { Authorization: `Bearer ${adminToken}` },
          body: { ...cmpDefaults, ...patch },
        });
        eq(res.status, 200, `compaction config update (${res.text})`);
        return res.json;
      };

      const cmpSummaryTpl = await adminReq(base, adminToken, "POST", "/api/provider-templates", {
        name: "summary-provider",
      });
      const cmpSummaryAcct = await adminReq(base, adminToken, "POST", "/api/provider-accounts", {
        template_id: cmpSummaryTpl.id,
        name: "summary-acct",
        base_urls: [`${mockBase}/v1`],
        models: ["summary-model"],
        weight: 1,
      });
      await adminReq(base, adminToken, "POST", `/api/provider-accounts/${cmpSummaryAcct.id}/keys`, {
        name: "k1",
        protocols: ["chat"],
        secret: "sk-e2e-key",
      });

      try {
        await setCompaction({ max_requests: 2, max_items: 80 });
        const rotate = async (thread) => {
          const result = await apiFetch(base, "/v1/chat/completions", {
            method: "POST",
            headers: { ...bobAuth, "session-id": "rotation-test", "thread-id": thread },
            body: {
              model: "chat-model",
              messages: [{ role: "user", content: "rotate" }],
              metadata: { session_id: "rotation-test" },
            },
          });
          eq(result.status, 200, "rotation inference");
          return result.headers.get("x-matrixrouter-session-id");
        };
        const rotationStart = mock.state.requests.length;
        const clientId = await rotate("a");
        await rotate("b");
        eq(await rotate("c"), clientId, "rotation preserves gateway ID");
        await rotate("d");
        const calls = mock.state.requests.slice(rotationStart);
        eq(calls.length, 4, "rotation independent of compression");
        eq(calls[0].headers["session-id"], "rotation-test", "initial session");
        eq(calls[1].headers["session-id"], "rotation-test", "same generation across threads");
        const nextId = calls[2].headers["session-id"];
        ok(nextId && nextId !== "rotation-test", "rotate before third request");
        eq(calls[2].headers["thread-id"], nextId, "thread header follows rotation");
        eq(calls[2].headers.session_id, nextId, "session header alias updated");
        eq(calls[2].body.metadata.session_id, nextId, "body session updated");
        eq(calls[3].headers["session-id"], nextId, "new session reused");

        await Promise.all([rotate("e"), rotate("f"), rotate("g")]);
        const concurrent = mock.state.requests.slice(rotationStart + 4);
        eq(concurrent.length, 3, "all concurrent calls reached the upstream");
        eq(concurrent[0].headers["session-id"], concurrent[1].headers["session-id"], "share a fresh generation");
        ok(concurrent[1].headers["session-id"] !== concurrent[2].headers["session-id"], "concurrent calls honor cap");

        await setCompaction({ max_items: 4, max_requests: 1, summary_model: "chat-model" });
        const summaryStart = mock.state.requests.length;
        const sameProvider = await apiFetch(base, "/v1/chat/completions", {
          method: "POST",
          headers: { ...bobAuth, "session-id": "same-provider-summary" },
          body: {
            model: "chat-model",
            messages: ["first", "second", "third", "fourth", "current"].map((content) => ({ role: "user", content })),
          },
        });
        eq(sameProvider.status, 200, "same-provider summary");
        const summarized = mock.state.requests.slice(summaryStart);
        eq(summarized.length, 2, "one summary plus one inference");
        eq(summarized[0].headers["session-id"], "same-provider-summary", "summary uses original session");
        ok(summarized[1].headers["session-id"] !== "same-provider-summary", "summary consumes the last request");
        eq(summarized[1].body.messages.at(-1).content, "current", "preserve current user instruction");

        // 6b-1. Stateless chat multi-turn cache: turn1 builds pack cache,
        // turn2 hits it, turn3 rewrites a prefix item and rebuilds + overwrites.
        await setCompaction({
          max_items: 4,
          target_ratio: 0.5,
          native_trigger_enabled: true,
          compact_endpoint_enabled: true,
          summary_enabled: false,
          summary_model: "",
          summary_provider: "",
          pack_enabled: true,
          cache_ttl_hours: 24,
          max_requests: 0,
        });
        mock.state.failNativeTrigger = false;
        mock.state.failCompactEndpoint = false;
        mock.state.failSummary = false;

        const cmpHistory = ["m0", "m1", "m2", "m3", "m4"];
        let cmpIdx = mock.state.requests.length;
        const cmpTurn1 = await apiFetch(base, "/v1/chat/completions", {
          method: "POST",
          headers: bobAuth,
          body: {
            model: "chat-model",
            messages: cmpHistory.map((content) => ({ role: "user", content })),
          },
        });
        eq(cmpTurn1.status, 200, `stateless compaction turn1 (${cmpTurn1.text})`);
        const cmpStSession = cmpTurn1.headers.get("x-matrixrouter-session-id");
        ok(cmpStSession && cmpStSession.startsWith("st_"), "stateless session id derived as st_<sha256>");
        const cmpTurn1Up = mock.state.requests.slice(cmpIdx);
        eq(cmpTurn1Up.length, 1, "non-Responses skips native trigger and compact endpoint");
        eq(cmpTurn1Up[0].path, "/v1/chat/completions", "chat compaction uses main upstream only");
        eq(cmpTurn1Up[0].body.messages.length, 2, "chat compaction sends compressed prefix + retained suffix");
        ok(
          JSON.stringify(cmpTurn1Up[0].body.messages[0]).includes("Gateway compacted summary"),
          "pack fallback text sent upstream",
        );
        const cmpDetail1 = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpStSession}`);
        ok(cmpDetail1.compaction_cache, "stateless session persists compaction cache");
        eq(cmpDetail1.compaction_cache.level, "pack", "turn1 cache level pack");
        eq(cmpDetail1.compaction_cache.replaced_count, 4, "turn1 cache replaced_count");
        const cmpPrefix1 = cmpDetail1.compaction_cache.prefix_hash;
        const cmpActive1 = cmpDetail1.messages.filter((m) => m.active);
        eq(cmpActive1.length, 3, "stateless active rows = compacted + retained + assistant");
        eq(cmpActive1[0].source, "gateway_summary", "compacted item stored first");
        ok(
          cmpActive1[0].seq < cmpActive1[1].seq && cmpActive1[1].seq < cmpActive1[2].seq,
          "active session seq strictly increasing with compacted item first",
        );

        cmpIdx = mock.state.requests.length;
        const cmpTurn2 = await apiFetch(base, "/v1/chat/completions", {
          method: "POST",
          headers: bobAuth,
          body: {
            model: "chat-model",
            messages: [
              ...cmpHistory.map((content) => ({ role: "user", content })),
              { role: "assistant", content: "Hello from mock" },
              { role: "user", content: "turn2" },
            ],
          },
        });
        eq(cmpTurn2.status, 200, `stateless compaction turn2 (${cmpTurn2.text})`);
        eq(cmpTurn2.headers.get("x-matrixrouter-session-id"), cmpStSession, "stateless session id stable across turns");
        const cmpTurn2Up = mock.state.requests.slice(cmpIdx);
        eq(cmpTurn2Up.length, 1, "cache hit makes no extra compaction upstream calls");
        eq(cmpTurn2Up[0].body.messages.length, 4, "cache hit sends cached compressed item + new suffix");
        const cmpDetail2 = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpStSession}`);
        eq(cmpDetail2.compaction_cache.replaced_count, 4, "cache hit keeps replaced_count");
        eq(cmpDetail2.compaction_cache.prefix_hash, cmpPrefix1, "cache hit keeps prefix hash");
        eq(cmpDetail2.messages.filter((m) => m.active).length, 5, "cache hit rewrites active context + assistant");

        cmpIdx = mock.state.requests.length;
        const cmpTurn3 = await apiFetch(base, "/v1/chat/completions", {
          method: "POST",
          headers: bobAuth,
          body: {
            model: "chat-model",
            messages: [
              { role: "user", content: "m0" },
              { role: "user", content: "m1-rewritten" },
              { role: "user", content: "m2" },
              { role: "user", content: "m3" },
              { role: "user", content: "m4" },
              { role: "assistant", content: "Hello from mock" },
              { role: "user", content: "turn2" },
              { role: "assistant", content: "Hello from mock" },
              { role: "user", content: "turn3" },
            ],
          },
        });
        eq(cmpTurn3.status, 200, `stateless compaction turn3 (${cmpTurn3.text})`);
        eq(cmpTurn3.headers.get("x-matrixrouter-session-id"), cmpStSession, "first-item session derivation survives prefix rewrite");
        const cmpTurn3Up = mock.state.requests.slice(cmpIdx);
        eq(cmpTurn3Up.length, 1, "prefix rewrite rebuild runs locally and makes one upstream call");
        eq(cmpTurn3Up[0].body.messages.length, 2, "rebuild reaches target_ratio");
        const cmpDetail3 = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpStSession}`);
        ok(cmpDetail3.compaction_cache, "rebuilt cache present");
        eq(cmpDetail3.compaction_cache.level, "pack", "rebuilt cache level pack");
        eq(cmpDetail3.compaction_cache.replaced_count, 8, "prefix rebuild expands replaced_count");
        ok(cmpDetail3.compaction_cache.prefix_hash !== cmpPrefix1, "prefix rewrite overwrites cache with new prefix hash");
        const cmpActive3 = cmpDetail3.messages.filter((m) => m.active);
        eq(cmpActive3.length, 3, "rebuilt active context + assistant rows");
        eq(cmpActive3[0].source, "gateway_summary", "rebuilt compacted item remains first");
        ok(
          cmpActive3.every((m, i) => i === 0 || m.seq > cmpActive3[i - 1].seq),
          "rebuilt active seq order ascending",
        );

        // 6b-2. Responses levels a/b/c/d + fail-open.
        await setCompaction({
          max_items: 4,
          target_ratio: 0.5,
          native_trigger_enabled: true,
          compact_endpoint_enabled: true,
          summary_enabled: true,
          summary_model: "summary-model",
          summary_provider: cmpSummaryAcct.id,
          summary_prompt: cmpDefaults.summary_prompt,
          pack_enabled: true,
          cache_ttl_hours: 24,
          max_requests: 1,
        });
        const cmpRespInput = (tag) => [0, 1, 2, 3, 4].map((i) => `${tag}-${i}`);

        // Level a: native compaction trigger succeeds.
        mock.state.failNativeTrigger = false;
        mock.state.failCompactEndpoint = false;
        mock.state.failSummary = false;
        cmpIdx = mock.state.requests.length;
        const cmpNative = await apiFetch(base, "/v1/responses", {
          method: "POST",
          headers: bobAuth,
          body: { model: "resp-model", input: cmpRespInput("native") },
        });
        eq(cmpNative.status, 200, `native compaction request (${cmpNative.text})`);
        const cmpNativeSession = cmpNative.headers.get("x-matrixrouter-session-id");
        const cmpNativeUp = mock.state.requests.slice(cmpIdx);
        ok(cmpNativeUp[0].headers["session-id"] &&
          cmpNativeUp[0].headers["session-id"] !== cmpNativeUp[1].headers["session-id"],
          "native compaction consumes a request before inference");
        eq(cmpNativeUp.length, 2, "level a uses trigger request + main request");
        eq(cmpNativeUp[0].path, "/v1/responses", "level a trigger path");
        const cmpTriggerInput = cmpNativeUp[0].body.input;
        ok(
          Array.isArray(cmpTriggerInput) &&
            cmpTriggerInput[cmpTriggerInput.length - 1]?.type === "compaction_trigger",
          "level a appends compaction_trigger as last input item",
        );
        eq(cmpNativeUp[1].path, "/v1/responses", "level a main request path");
        eq(cmpNativeUp[1].body.input.length, 2, "level a main request has compaction item + retained");
        eq(cmpNativeUp[1].body.input[0].type, "compaction", "level a keeps compaction item for Responses upstream");
        eq(cmpNativeUp[1].body.input[0].encrypted_content, "enc_trigger_mock", "level a preserves encrypted_content");
        const cmpNativeDetail = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpNativeSession}`);
        eq(cmpNativeDetail.compaction_cache.level, "native_trigger", "level a cache level");
        eq(cmpNativeDetail.compaction_cache.replaced_count, 4, "level a cache replaced_count");
        eq(cmpNativeDetail.messages.filter((m) => m.active)[0].source, "gateway_summary", "level a active order");

        // Level b: native trigger fails, compact endpoint succeeds.
        mock.state.failNativeTrigger = true;
        mock.state.failCompactEndpoint = false;
        cmpIdx = mock.state.requests.length;
        const cmpEndpoint = await apiFetch(base, "/v1/responses", {
          method: "POST",
          headers: bobAuth,
          body: { model: "resp-model", input: cmpRespInput("compact") },
        });
        eq(cmpEndpoint.status, 200, `compact endpoint request (${cmpEndpoint.text})`);
        const cmpEndpointSession = cmpEndpoint.headers.get("x-matrixrouter-session-id");
        const cmpEndpointUp = mock.state.requests.slice(cmpIdx);
        eq(cmpEndpointUp[0].headers["session-id"], cmpEndpointUp[1].headers["session-id"],
          "failed native trigger does not consume a request");
        ok(cmpEndpointUp[1].headers["session-id"] !== cmpEndpointUp[2].headers["session-id"],
          "compact endpoint consumes a request");
        eq(cmpEndpointUp.length, 3, "level b uses failed trigger + compact endpoint + main");
        eq(cmpEndpointUp[0].path, "/v1/responses", "level b tried trigger first");
        eq(cmpEndpointUp[1].path, "/v1/responses/compact", "level b calls /responses/compact");
        ok(
          !cmpEndpointUp[1].body.input.some((i) => i && i.type === "compaction_trigger"),
          "level b body has no compaction_trigger",
        );
        eq(cmpEndpointUp[2].body.input.length, 2, "level b main request has compacted item + retained");
        eq(cmpEndpointUp[2].body.input[0].type, "compaction", "level b returns compaction item");
        eq(cmpEndpointUp[2].body.input[0].encrypted_content, "enc_endpoint_mock", "level b encrypted_content preserved");
        const cmpEndpointDetail = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpEndpointSession}`);
        eq(cmpEndpointDetail.compaction_cache.level, "compact_endpoint", "level b cache level");

        // Level c: a + b fail, summary model succeeds on a separate provider.
        mock.state.failNativeTrigger = true;
        mock.state.failCompactEndpoint = true;
        mock.state.failSummary = false;
        cmpIdx = mock.state.requests.length;
        const cmpSummary = await apiFetch(base, "/v1/responses", {
          method: "POST",
          headers: bobAuth,
          body: { model: "resp-model", input: cmpRespInput("summary") },
        });
        eq(cmpSummary.status, 200, `summary compaction request (${cmpSummary.text})`);
        const cmpSummarySession = cmpSummary.headers.get("x-matrixrouter-session-id");
        const cmpSummaryUp = mock.state.requests.slice(cmpIdx);
        eq(cmpSummaryUp[2].headers["session-id"], undefined, "external summary receives no session binding");
        eq(cmpSummaryUp[0].headers["session-id"], cmpSummaryUp[3].headers["session-id"],
          "external summary does not consume a request");
        eq(cmpSummaryUp.length, 4, "level c uses failed a + failed b + summary + main");
        eq(cmpSummaryUp[0].path, "/v1/responses", "level c order a");
        eq(cmpSummaryUp[1].path, "/v1/responses/compact", "level c order b");
        eq(cmpSummaryUp[2].path, "/v1/chat/completions", "level c summary uses chat completions");
        eq(cmpSummaryUp[2].body.model, "summary-model", "level c summary model");
        ok(
          String(cmpSummaryUp[2].body.messages?.[0]?.content || "").includes("summary-0"),
          "level c summary prompt contains transcript",
        );
        eq(cmpSummaryUp[3].path, "/v1/responses", "level c main request last");
        eq(cmpSummaryUp[3].body.input.length, 2, "level c main input compacted + retained");
        ok(
          JSON.stringify(cmpSummaryUp[3].body.input[0]).includes("SUMMARY_OK"),
          "level c summary text sent to upstream",
        );
        const cmpSummaryDetail = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpSummarySession}`);
        eq(cmpSummaryDetail.compaction_cache.level, "summary", "level c cache level");
        const cmpSummaryActive = cmpSummaryDetail.messages.filter((m) => m.active);
        eq(cmpSummaryActive[0].source, "gateway_summary", "level c active order");
        ok(JSON.stringify(cmpSummaryActive[0].content).includes("SUMMARY_OK"), "level c summary persisted in session");
        // Summary call went through normal executor accounting against the
        // configured cross-provider account (not the primary chat provider).
        const cmpReqList = await adminReq(base, adminToken, "GET", `/api/requests?limit=100&user_id=${bob.userId}`);
        const cmpSummaryReqs = cmpReqList.requests.filter((r) => r.model === "summary-model" && r.status === "succeeded");
        eq(cmpSummaryReqs.length, 1, "one summary model request recorded");
        const cmpSummaryReq = cmpSummaryReqs[0];
        eq(cmpSummaryReq.provider_account_id, cmpSummaryAcct.id, "summary routed to configured account");
        eq(cmpSummaryReq.provider_template_id, cmpSummaryTpl.id, "summary routed to configured template");
        eq(cmpSummaryReq.session_id, null, "summary call is not recorded as a user session turn");
        const cmpSummaryReqDetail = await adminReq(base, adminToken, "GET", `/api/requests/${cmpSummaryReq.id}`);
        eq(cmpSummaryReqDetail.usage.total_tokens, 15, "summary call usage recorded");
        ok(cmpSummaryReqDetail.billing.amount_micros > 0, "summary call billed through wallet");
        eq(cmpSummaryReqDetail.billing.status, "settled", "summary call billing settled");

        // Level d: a + b + c fail, local pack fallback succeeds.
        mock.state.failNativeTrigger = true;
        mock.state.failCompactEndpoint = true;
        mock.state.failSummary = true;
        cmpIdx = mock.state.requests.length;
        const cmpPack = await apiFetch(base, "/v1/responses", {
          method: "POST",
          headers: bobAuth,
          body: { model: "resp-model", input: cmpRespInput("pack") },
        });
        eq(cmpPack.status, 200, `pack fallback request (${cmpPack.text})`);
        const cmpPackSession = cmpPack.headers.get("x-matrixrouter-session-id");
        const cmpPackUp = mock.state.requests.slice(cmpIdx);
        eq(
          cmpPackUp.map((r) => r.path).join(","),
          "/v1/responses,/v1/responses/compact,/v1/chat/completions,/v1/responses",
          "fixed degradation order a -> b -> c -> d",
        );
        eq(cmpPackUp[3].body.input.length, 2, "pack fallback main input compacted + retained");
        ok(
          JSON.stringify(cmpPackUp[3].body.input[0]).includes("Gateway compacted summary"),
          "pack fallback text sent upstream",
        );
        const cmpPackDetail = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpPackSession}`);
        eq(cmpPackDetail.compaction_cache.level, "pack", "level d cache level");

        // Fail-open: all levels fail and pack disabled => original context is
        // sent uncompressed, request succeeds and no cache entry is written.
        await setCompaction({
          max_items: 4,
          target_ratio: 0.5,
          native_trigger_enabled: true,
          compact_endpoint_enabled: true,
          summary_enabled: true,
          summary_model: "summary-model",
          summary_provider: cmpSummaryAcct.id,
          pack_enabled: false,
          cache_ttl_hours: 24,
          max_requests: 0,
        });
        mock.state.failNativeTrigger = true;
        mock.state.failCompactEndpoint = true;
        mock.state.failSummary = true;
        cmpIdx = mock.state.requests.length;
        const cmpFailOpen = await apiFetch(base, "/v1/responses", {
          method: "POST",
          headers: bobAuth,
          body: { model: "resp-model", input: cmpRespInput("failopen") },
        });
        eq(cmpFailOpen.status, 200, `fail-open request still succeeds (${cmpFailOpen.text})`);
        const cmpFailSession = cmpFailOpen.headers.get("x-matrixrouter-session-id");
        const cmpFailUp = mock.state.requests.slice(cmpIdx);
        eq(
          cmpFailUp.map((r) => r.path).join(","),
          "/v1/responses,/v1/responses/compact,/v1/chat/completions,/v1/responses",
          "fail-open attempts a -> b -> c then sends main request",
        );
        eq(cmpFailUp[3].body.input.length, 5, "fail-open sends original uncompressed context");
        const cmpFailDetail = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpFailSession}`);
        ok(!cmpFailDetail.compaction_cache, "fail-open writes no compaction cache");
        await waitFor(
          async () => fs.readFileSync(gw.logPath, "utf8").includes("compaction fail-open"),
          3000,
        );
        ok(true, "fail-open warning logged");
        mock.state.failNativeTrigger = false;
        mock.state.failCompactEndpoint = false;
        mock.state.failSummary = false;
        mock.state.rejectNativeTrigger = false;

        // 6b-2b. Native compaction capability rejection -> learned marker and
        // fallback to /responses/compact; subsequent request skips trigger.
        await setCompaction({
          max_items: 4,
          target_ratio: 0.5,
          native_trigger_enabled: true,
          compact_endpoint_enabled: true,
          summary_enabled: true,
          summary_model: "summary-model",
          summary_provider: cmpSummaryAcct.id,
          summary_prompt: cmpDefaults.summary_prompt,
          pack_enabled: true,
          cache_ttl_hours: 24,
          max_requests: 0,
        });
        mock.state.rejectNativeTrigger = true;
        cmpIdx = mock.state.requests.length;
        const cmpRejected = await apiFetch(base, "/v1/responses", {
          method: "POST",
          headers: bobAuth,
          body: { model: "resp-model", input: cmpRespInput("reject-native") },
        });
        eq(cmpRejected.status, 200, `native trigger rejection falls back (${cmpRejected.text})`);
        const cmpRejectedUp = mock.state.requests.slice(cmpIdx);
        eq(
          cmpRejectedUp.map((r) => r.path).join(","),
          "/v1/responses,/v1/responses/compact,/v1/responses",
          "rejected native trigger degrades to compact endpoint",
        );
        const cmpRejectedDetail = await adminReq(
          base,
          adminToken,
          "GET",
          `/api/sessions/${cmpRejected.headers.get("x-matrixrouter-session-id")}`,
        );
        eq(
          cmpRejectedDetail.compaction_cache.level,
          "compact_endpoint",
          "rejected trigger cache level compact_endpoint",
        );
        const cmpMarkerList = await adminReq(base, adminToken, "GET", "/api/capability-markers");
        const cmpMarker = cmpMarkerList.markers.find(
          (m) => m.model === "resp-model" && m.protocol === "responses" && m.feature === "native_compaction",
        );
        ok(cmpMarker, "native compaction rejection learned a marker");
        ok(cmpMarker?.expires_at && cmpMarker?.marked_at, "marker has timestamps");
        ok(cmpMarker?.provider_name, "marker exposes provider name");
        ok(
          typeof cmpMarker?.key_prefix === "string" && !cmpMarker.key_prefix.includes("sk-e2e-key"),
          "marker key prefix is masked",
        );

        // Second request uses the active marker: skips native trigger.
        cmpIdx = mock.state.requests.length;
        const cmpMarkerHit = await apiFetch(base, "/v1/responses", {
          method: "POST",
          headers: bobAuth,
          body: { model: "resp-model", input: cmpRespInput("marker-hit") },
        });
        eq(cmpMarkerHit.status, 200, `marker hit request (${cmpMarkerHit.text})`);
        eq(
          mock.state.requests.slice(cmpIdx).map((r) => r.path).join(","),
          "/v1/responses/compact,/v1/responses",
          "active native_compaction marker skips trigger",
        );
        // Clear marker through admin API; next request probes trigger again.
        const cmpClear = await apiFetch(base, `/api/capability-markers/${cmpMarker.id}`, {
          method: "DELETE",
          headers: { Authorization: `Bearer ${adminToken}` },
        });
        eq(cmpClear.status, 200, "admin clears capability marker");
        eq(cmpClear.json.deleted, true, "clear marker reports deleted");
        cmpIdx = mock.state.requests.length;
        const cmpAfterClear = await apiFetch(base, "/v1/responses", {
          method: "POST",
          headers: bobAuth,
          body: { model: "resp-model", input: cmpRespInput("marker-cleared") },
        });
        eq(cmpAfterClear.status, 200, `marker cleared request (${cmpAfterClear.text})`);
        eq(
          mock.state.requests.slice(cmpIdx).map((r) => r.path).join(","),
          "/v1/responses,/v1/responses/compact,/v1/responses",
          "cleared marker re-attempts native trigger",
        );
        mock.state.rejectNativeTrigger = false;

        // 6b-3. Manual compaction API (admin "Compact now"): rewrites active
        // rows with compacted item first and persists cache/audit.
        await setCompaction({
          max_items: 100,
          target_ratio: 0.03,
          native_trigger_enabled: false,
          compact_endpoint_enabled: false,
          summary_enabled: false,
          summary_model: "",
          summary_provider: "",
          pack_enabled: true,
          cache_ttl_hours: 24,
          max_requests: 0,
        });
        const cmpManualFirst = await apiFetch(base, "/v1/chat/completions", {
          method: "POST",
          headers: bobAuth,
          body: {
            model: "chat-model",
            messages: ["manual-0", "manual-1", "manual-2", "manual-3", "manual-4"].map((content) => ({
              role: "user",
              content,
            })),
          },
        });
        eq(cmpManualFirst.status, 200, `manual compaction seed request (${cmpManualFirst.text})`);
        const cmpManualSession = cmpManualFirst.headers.get("x-matrixrouter-session-id");
        const cmpManualSecond = await apiFetch(base, "/v1/chat/completions", {
          method: "POST",
          headers: { ...bobAuth, "X-MatrixRouter-Session-Id": cmpManualSession },
          body: { model: "chat-model", messages: [{ role: "user", content: "manual-5" }] },
        });
        eq(cmpManualSecond.status, 200, `manual compaction second turn (${cmpManualSecond.text})`);
        const cmpManualBefore = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpManualSession}`);
        eq(cmpManualBefore.messages.filter((m) => m.active).length, 8, "manual session has 8 active items");
        const cmpMissing = await apiFetch(base, "/api/sessions/does-not-exist/compact", {
          method: "POST",
          headers: { Authorization: `Bearer ${adminToken}` },
        });
        eq(cmpMissing.status, 404, "manual compaction missing session returns 404");
        const cmpManual = await apiFetch(base, `/api/sessions/${cmpManualSession}/compact`, {
          method: "POST",
          headers: { Authorization: `Bearer ${adminToken}` },
        });
        eq(cmpManual.status, 200, `manual compaction API (${cmpManual.text})`);
        eq(cmpManual.json.ok, true, "manual compaction ok");
        eq(cmpManual.json.level, "pack", "manual compaction level");
        eq(cmpManual.json.before_items, 8, "manual compaction before items");
        eq(cmpManual.json.after_items, 3, "manual compaction after items");
        eq(cmpManual.json.replaced_count, 6, "manual compaction replaced_count");
        eq(cmpManual.json.fail_open, false, "manual compaction not fail-open");
        const cmpManualAfter = await adminReq(base, adminToken, "GET", `/api/sessions/${cmpManualSession}`);
        const cmpManualActive = cmpManualAfter.messages.filter((m) => m.active);
        eq(cmpManualActive.length, 3, "manual compaction rewrote active rows");
        eq(cmpManualActive[0].source, "gateway_summary", "manual compacted item first");
        ok(
          JSON.stringify(cmpManualActive[0].content).includes("Gateway compacted summary"),
          "manual compacted content stored",
        );
        ok(
          JSON.stringify(cmpManualActive[1].content).includes("manual-5"),
          "manual compaction keeps recent user message",
        );
        ok(
          JSON.stringify(cmpManualActive[2].content).includes("Hello from mock"),
          "manual compaction keeps recent assistant message",
        );
        ok(
          cmpManualActive[0].seq < cmpManualActive[1].seq && cmpManualActive[1].seq < cmpManualActive[2].seq,
          "manual compaction active seq order ascending",
        );
        eq(cmpManualAfter.compaction_cache.level, "pack", "manual compaction cache level");
        eq(cmpManualAfter.compaction_cache.replaced_count, 6, "manual compaction cache replaced_count");
        const cmpAudit = await adminReq(base, adminToken, "GET", "/api/audit?action=session_compacted");
        ok(
          cmpAudit.events.some((e) => e.object_id === cmpManualSession),
          "manual compaction audit event recorded",
        );
      } finally {
        mock.state.failNativeTrigger = false;
        mock.state.failCompactEndpoint = false;
        mock.state.failSummary = false;
        mock.state.rejectNativeTrigger = false;
        await apiFetch(base, "/api/compaction-config", {
          method: "PUT",
          headers: { Authorization: `Bearer ${adminToken}` },
          body: cmpDefaults,
        });
      }
      const cmpRestored = await adminReq(base, adminToken, "GET", "/api/compaction-config");
      eq(cmpRestored.max_items, 80, "compaction config restored max_items");
      eq(cmpRestored.target_ratio, 0.5, "compaction config restored target_ratio");
      console.log("[e2e] compaction ok");
    }

    // 7. Responses WebSocket (ingress + upstream WS egress) ----------------
    const oldWs = await apiFetch(base, "/v1/ws/chat/completions");
    eq(oldWs.status, 404, "legacy /v1/ws/* endpoint removed");
    const ws = await wsConnect(mainPort, "/v1/responses", bobAuth);
    const parseFrame = (m) => {
      try {
        return JSON.parse(m);
      } catch {
        return null;
      }
    };
    ws.sendText(
      JSON.stringify({
        type: "response.create",
        stream_id: "main",
        model: "resp-model",
        input: "ws hello",
      }),
    );
    const completed1 = await ws.waitFor(
      (m) => {
        const j = parseFrame(m);
        return j && j.type === "response.completed" && j.stream_id === "main";
      },
      10000,
    );
    const joinedWs = ws.messages.join("\n");
    ok(joinedWs.includes("response.output_text.delta"), "ws response has text delta event");
    ok(joinedWs.includes("Hello "), "ws response delta carries first chunk");
    ok(joinedWs.includes("Hello from responses ws"), "upstream Responses WS egress used");
    ok(joinedWs.includes('"sequence_number"'), "ws response events carry sequence_number");
    const firstCompleted = parseFrame(completed1);
    ok(firstCompleted?.response?.id?.startsWith("resp_"), "ws completed response has gateway id");
    const upstreamWsReq = mock.state.requests.find((r) => r.websocket && r.path === "/v1/responses");
    ok(upstreamWsReq, "upstream Responses WebSocket upgrade observed");

    // previous_response_id incremental continuation on the same connection.
    ws.sendText(
      JSON.stringify({
        type: "response.create",
        stream_id: "main",
        model: "resp-model",
        previous_response_id: firstCompleted.response.id,
        input: [{ type: "function_call_output", call_id: "call_x", output: "ok" }],
      }),
    );
    await ws.waitFor(
      (m) => {
        const j = parseFrame(m);
        return (
          j &&
          j.type === "response.completed" &&
          j.stream_id === "main" &&
          j.response?.id !== firstCompleted.response.id
        );
      },
      10000,
    );

    // Parallel lanes multiplex on one connection.
    ws.sendText(
      JSON.stringify({
        type: "response.create",
        stream_id: "lane_a",
        model: "resp-model",
        input: "lane a",
      }),
    );
    ws.sendText(
      JSON.stringify({
        type: "response.create",
        stream_id: "lane_b",
        model: "resp-model",
        input: "lane b",
      }),
    );
    await waitFor(() => {
      const hasA = ws.messages.some((m) => {
        const j = parseFrame(m);
        return j && j.type === "response.completed" && j.stream_id === "lane_a";
      });
      const hasB = ws.messages.some((m) => {
        const j = parseFrame(m);
        return j && j.type === "response.completed" && j.stream_id === "lane_b";
      });
      return hasA && hasB;
    }, 10000, 50);

    // Warmup generate:false returns an empty response id usable for chaining.
    ws.sendText(
      JSON.stringify({
        type: "response.create",
        stream_id: "warm",
        model: "resp-model",
        generate: false,
      }),
    );
    const warmDone = await ws.waitFor(
      (m) => {
        const j = parseFrame(m);
        return j && j.type === "response.completed" && j.stream_id === "warm";
      },
      8000,
    );
    const warmResp = JSON.parse(warmDone);
    const afterWarmup = ws.messages.length;
    ok(warmResp.response.output.length === 0, "warmup response has empty output");
    ws.sendText(
      JSON.stringify({
        type: "response.create",
        stream_id: "main",
        model: "resp-model",
        previous_response_id: warmResp.response.id,
        input: "after warmup",
      }),
    );
    await ws.waitFor(
      (m, index) => {
        if (index < afterWarmup) return false;
        const j = parseFrame(m);
        return (
          j &&
          j.type === "response.completed" &&
          j.stream_id === "main" &&
          j.response?.output_text === "Hello from responses ws"
        );
      },
      10000,
    );

    // Unsupported WS event yields an error event without closing the socket.
     ws.sendText(JSON.stringify({ type: "response.steer", stream_id: "lane_a" }));
    const steerErr = await ws.waitFor((m) => {
      const j = parseFrame(m);
      return j && j.type === "error" && j.error?.code === "unsupported_event";
    }, 8000);
    ok(steerErr.includes("lane_a"), "unsupported event error carries stream_id");
    ws.close();
    console.log("[e2e] responses websocket ok");

    // 7b. Learned WebSocket fallback: upstream WS upgrade rejected -> HTTP/SSE.
    {
      mock.state.rejectWebSocketUpgrade = true;
      const wsAttemptsBefore = mock.state.wsUpgradeAttempts || 0;
      const beforeWs = mock.state.requests.length;
      const wsFallback = await wsConnect(mainPort, "/v1/responses", bobAuth);
      wsFallback.sendText(
        JSON.stringify({
          type: "response.create",
          stream_id: "wsfb",
          model: "resp-model",
          input: "ws fallback",
        }),
      );
      const wsFbDone = await wsFallback.waitFor((m) => {
        const j = parseFrame(m);
        return j && j.type === "response.completed" && j.stream_id === "wsfb";
      }, 10000);
      const wsFbText = wsFallback.messages.join("\n");
      ok(wsFbText.includes("response.output_text.delta"), "ws fallback still emits WS response events");
      ok(wsFbText.includes("Hello from responses"), "ws fallback synthesized from HTTP/SSE upstream");
      ok(
        parseFrame(wsFbDone)?.response?.output_text?.includes("Hello from responses"),
        "ws fallback completed response text",
      );
      const wsFbRequests = mock.state.requests.slice(beforeWs);
      ok(
        wsFbRequests.some((r) => r.websocket && r.websocketRejected),
        "upstream WS upgrade was rejected",
      );
      ok(
        wsFbRequests.some((r) => !r.websocket && r.path === "/v1/responses" && r.method === "POST"),
        "fallback used HTTP POST /v1/responses",
      );
      eq(
        (mock.state.wsUpgradeAttempts || 0) - wsAttemptsBefore,
        1,
        "one upstream WS upgrade attempt on first request",
      );
      const wsMarkerList = await adminReq(base, adminToken, "GET", "/api/capability-markers");
      const wsMarker = wsMarkerList.markers.find(
        (m) => m.model === "resp-model" && m.protocol === "responses" && m.feature === "websocket",
      );
      ok(wsMarker, "websocket rejection learned a marker");

      // Second request must skip WS and go straight to HTTP/SSE.
      const wsAttemptsBefore2 = mock.state.wsUpgradeAttempts || 0;
      const beforeWs2 = mock.state.requests.length;
      wsFallback.sendText(
        JSON.stringify({
          type: "response.create",
          stream_id: "wsfb2",
          model: "resp-model",
          input: "ws fallback 2",
        }),
      );
      await wsFallback.waitFor((m) => {
        const j = parseFrame(m);
        return j && j.type === "response.completed" && j.stream_id === "wsfb2";
      }, 10000);
      eq(
        (mock.state.wsUpgradeAttempts || 0) - wsAttemptsBefore2,
        0,
        "second request skips upstream WS upgrade",
      );
      const wsFb2 = mock.state.requests.slice(beforeWs2);
      ok(
        wsFb2.some((r) => !r.websocket && r.path === "/v1/responses" && r.method === "POST"),
        "second request directly uses HTTP/SSE",
      );
      wsFallback.close();
      if (wsMarker) {
        await apiFetch(base, `/api/capability-markers/${wsMarker.id}`, {
          method: "DELETE",
          headers: { Authorization: `Bearer ${adminToken}` },
        });
      }
      mock.state.rejectWebSocketUpgrade = false;
      console.log("[e2e] websocket capability fallback ok");
    }

    // 7c. Passthrough + adaptive streaming/tool capability fallback + markers.
    {
      const mkCap = async (name, models, weight, secrets) => {
        const tpl = await adminReq(base, adminToken, "POST", "/api/provider-templates", {
          name,
        });
        const acct = await adminReq(base, adminToken, "POST", "/api/provider-accounts", {
          template_id: tpl.id,
          name: `${name}-acct`,
          base_urls: [`${mockBase}/v1`],
          models,
          weight,
        });
        for (let i = 0; i < secrets.length; i++) {
          await adminReq(base, adminToken, "POST", `/api/provider-accounts/${acct.id}/keys`, {
            name: `k${i + 1}`,
            secret: secrets[i],
            protocols: ["chat"],
          });
        }
        return { tpl, acct };
      };

      await mkCap(
        "cap-stream",
        ["stream-reject-model", "stream-reject-tools-model", "stream-only-model"],
        5,
        ["sk-e2e-key"],
      );

      // Stream rejection: same candidate retried non-stream once, then
      // synthesized SSE. The rejection is learned and the second request goes
      // straight to non-stream.
      let capIdx = mock.state.requests.length;
      const sr1 = await apiFetch(base, "/v1/chat/completions", {
        method: "POST",
        headers: bobAuth,
        body: {
          model: "stream-reject-model",
          stream: true,
          messages: [{ role: "user", content: "stream reject 1" }],
        },
      });
      eq(sr1.status, 200, `stream rejection fallback status (${sr1.text})`);
      ok(
        (sr1.headers.get("content-type") || "").includes("text/event-stream"),
        "stream rejection fallback returns SSE",
      );
      ok(sr1.text.includes("Hello from non-stream fallback"), "synthesized SSE carries text delta");
      ok(sr1.text.includes('"finish_reason":"stop"'), "synthesized SSE carries finish reason");
      ok(sr1.text.includes("[DONE]"), "synthesized SSE ends with [DONE]");
      const sr1Up = mock.state.requests.slice(capIdx);
      eq(sr1Up.length, 2, "stream rejection retries same candidate once");
      eq(sr1Up[0].body.stream, true, "first attempt requested upstream stream=true");
      eq(sr1Up[1].body.stream, false, "fallback attempt requested upstream stream=false");

      const capMarkers1 = await adminReq(base, adminToken, "GET", "/api/capability-markers");
      const srMarker = capMarkers1.markers.find(
        (m) =>
          m.model === "stream-reject-model" &&
          m.protocol === "chat" &&
          m.feature === "streaming",
      );
      ok(srMarker, "streaming capability rejection learned a marker");
      ok(srMarker?.marked_at && srMarker?.expires_at, "streaming marker has timestamps");
      ok(srMarker?.provider_name, "streaming marker exposes provider name");
      ok(
        typeof srMarker?.key_prefix === "string" && !srMarker.key_prefix.includes("sk-e2e-key"),
        "streaming marker key prefix is masked",
      );

      capIdx = mock.state.requests.length;
      const sr2 = await apiFetch(base, "/v1/chat/completions", {
        method: "POST",
        headers: bobAuth,
        body: {
          model: "stream-reject-model",
          stream: true,
          messages: [{ role: "user", content: "stream reject 2" }],
        },
      });
      eq(sr2.status, 200, `second stream request status (${sr2.text})`);
      ok(sr2.text.includes("Hello from non-stream fallback"), "second request synthesized SSE text");
      const sr2Up = mock.state.requests.slice(capIdx);
      eq(sr2Up.length, 1, "learned marker makes second request skip stream=true");
      eq(sr2Up[0].body.stream, false, "second request directly uses non-stream upstream");

      // Synthesized tool-call SSE chunks (Chat client, usage chunk requested).
      capIdx = mock.state.requests.length;
      const stChat = await apiFetch(base, "/v1/chat/completions", {
        method: "POST",
        headers: bobAuth,
        body: {
          model: "stream-reject-tools-model",
          stream: true,
          stream_options: { include_usage: true },
          tools: [
            {
              type: "function",
              function: {
                name: "lookup",
                parameters: { type: "object", properties: { q: { type: "string" } } },
              },
            },
          ],
          messages: [{ role: "user", content: "use tool" }],
        },
      });
      eq(stChat.status, 200, `tool-call synthesized SSE status (${stChat.text})`);
      ok(stChat.text.includes('"tool_calls"'), "synthesized Chat SSE carries tool_calls delta");
      ok(stChat.text.includes('"id":"call_mock_tool"'), "synthesized tool call carries id");
      ok(stChat.text.includes('"name":"lookup"'), "synthesized tool call carries name");
      ok(stChat.text.includes('"finish_reason":"tool_calls"'), "synthesized tool finish reason");
      ok(stChat.text.includes('"usage"'), "synthesized Chat SSE carries usage chunk");
      ok(stChat.text.includes("[DONE]"), "synthesized Chat SSE ends with [DONE]");
      eq(mock.state.requests.slice(capIdx).length, 2, "tool model rejection retried non-stream");

      // Anthropic client streaming: marker active -> direct non-stream upstream,
      // synthesized tool_use block carries id/name/input_json_delta.
      capIdx = mock.state.requests.length;
      const stAnth = await apiFetch(base, "/v1/messages", {
        method: "POST",
        headers: { ...bobAuth, "anthropic-version": "2023-06-01" },
        body: {
          model: "stream-reject-tools-model",
          max_tokens: 64,
          stream: true,
          tools: [
            {
              name: "lookup",
              description: "lookup",
              input_schema: { type: "object", properties: { q: { type: "string" } } },
            },
          ],
          messages: [{ role: "user", content: "use tool" }],
        },
      });
      eq(stAnth.status, 200, `Anthropic synthesized tool SSE status (${stAnth.text})`);
      ok(stAnth.text.includes("content_block_start"), "Anthropic synthesized SSE content_block_start");
      ok(stAnth.text.includes('"type":"tool_use"'), "Anthropic synthesized SSE tool_use block");
      ok(stAnth.text.includes('"id":"call_mock_tool"'), "Anthropic synthesized tool_use id");
      ok(stAnth.text.includes('"name":"lookup"'), "Anthropic synthesized tool_use name");
      ok(stAnth.text.includes("input_json_delta"), "Anthropic synthesized input_json_delta");
      ok(stAnth.text.includes("message_stop"), "Anthropic synthesized SSE message_stop");
      const stAnthUp = mock.state.requests.slice(capIdx);
      eq(stAnthUp.length, 1, "active marker skips stream=true for Anthropic client");
      eq(stAnthUp[0].body.stream, false, "Anthropic client uses non-stream upstream");

      // Streaming-only upstream + non-streaming client aggregates to JSON.
      capIdx = mock.state.requests.length;
      const so = await apiFetch(base, "/v1/chat/completions", {
        method: "POST",
        headers: bobAuth,
        body: {
          model: "stream-only-model",
          messages: [{ role: "user", content: "aggregate me" }],
        },
      });
      eq(so.status, 200, `stream-only aggregate status (${so.text})`);
      eq(so.json?.choices?.[0]?.message?.content, "Hello from mock", "stream-only upstream aggregated");
      ok(so.json?.usage?.total_tokens === 15, "aggregated response keeps usage");
      const soUp = mock.state.requests.slice(capIdx);
      eq(soUp.length, 1, "stream-only aggregate uses one upstream call");
      eq(soUp[0].body.stream, true, "gateway still requests upstream streaming");

      // Tools rejection switches to the next candidate without a marker.
      await mkCap("cap-tools-reject", ["tools-switch-model"], 3, ["sk-reject-tools"]);
      await mkCap("cap-tools-ok", ["tools-switch-model"], 2, ["sk-e2e-key"]);
      capIdx = mock.state.requests.length;
      const ts = await apiFetch(base, "/v1/chat/completions", {
        method: "POST",
        headers: bobAuth,
        body: {
          model: "tools-switch-model",
          messages: [{ role: "user", content: "switch tools" }],
          tools: [
            {
              type: "function",
              function: { name: "lookup", parameters: { type: "object" } },
            },
          ],
        },
      });
      eq(ts.status, 200, `tools rejection candidate switch status (${ts.text})`);
      eq(ts.json?.choices?.[0]?.message?.content, "Hello from mock", "second candidate served tools request");
      const tsUp = mock.state.requests
        .slice(capIdx)
        .filter((r) => r.path === "/v1/chat/completions");
      eq(tsUp.length, 2, "tools rejection switched candidates once");
      eq(tsUp[0].headers.authorization, "Bearer sk-reject-tools", "first candidate rejected tools");
      eq(tsUp[1].headers.authorization, "Bearer sk-e2e-key", "second candidate succeeded");
      const capMarkersTools = await adminReq(base, adminToken, "GET", "/api/capability-markers");
      ok(
        !capMarkersTools.markers.some((m) => m.model === "tools-switch-model"),
        "tools rejection does not learn a marker",
      );

      // All candidates reject: passthrough upstream status/message/code.
      await mkCap("cap-all-reject", ["all-reject-model"], 1, ["sk-reject-tools", "sk-reject-tools2"]);
      capIdx = mock.state.requests.length;
      const allReject = await apiFetch(base, "/v1/chat/completions", {
        method: "POST",
        headers: bobAuth,
        body: {
          model: "all-reject-model",
          messages: [{ role: "user", content: "all reject" }],
          tools: [
            {
              type: "function",
              function: { name: "lookup", parameters: { type: "object" } },
            },
          ],
        },
      });
      eq(allReject.status, 400, "all-rejected request preserves upstream status");
      eq(allReject.json?.error?.code, "tools_not_supported", "all-rejected preserves upstream code");
      eq(
        allReject.json?.error?.message,
        "all-reject-model does not support tools",
        "all-rejected preserves upstream message",
      );
      const allRejectUp = mock.state.requests
        .slice(capIdx)
        .filter((r) => r.path === "/v1/chat/completions");
      eq(allRejectUp.length, 2, "all candidates were attempted once");
      ok(
        !allReject.json?.error?.message?.includes("No provider supports"),
        "upstream rejection is not rewritten as gateway unsupported_capability",
      );

      // 429 rate limit: existing retry/cooldown path, no capability marker.
      await mkCap("cap-rate-limit", ["rate-limit-model"], 1, ["sk-rate-limit"]);
      capIdx = mock.state.requests.length;
      const rl = await apiFetch(base, "/v1/chat/completions", {
        method: "POST",
        headers: bobAuth,
        body: { model: "rate-limit-model", messages: [{ role: "user", content: "rate limit" }] },
      });
      eq(rl.status, 429, `rate limit status (${rl.text})`);
      eq(rl.json?.error?.code, "upstream_rate_limited", "rate limit gateway code");
      ok(mock.state.requests.slice(capIdx).length >= 1, "rate limit hit upstream");
      const capMarkersRl = await adminReq(base, adminToken, "GET", "/api/capability-markers");
      ok(
        !capMarkersRl.markers.some((m) => m.model === "rate-limit-model"),
        "429 rate limit does not create a capability marker",
      );
      console.log("[e2e] capability adaptive fallback ok");
    }

    // 8. QuickJS plugin check-in/balance integration ------------------------
    await adminReq(base, adminToken, "PATCH", `/api/provider-accounts/${providers.chat.acct.id}`, {
      nonsecret_config: {
        sidecar: {
          checkin: {
            url: `${mockBase}/checkin`,
            method: "POST",
            headers: { "X-Sidecar-Test": "1" },
            body: { hello: "checkin-plugin" },
          },
          balance: {
            url: `${mockBase}/balance`,
            method: "GET",
            response_path: "data.balance",
            scale: 1000000,
          },
        },
      },
    });
    // Wait until the plugin is loaded and able to run tasks.
    await waitFor(async () => {
      const pl = await adminReq(base, adminToken, "GET", "/api/plugins");
      return pl.plugins.some((p) => p.id === "checkin-demo" && p.status === "loaded");
    }, 10000);
    await adminReq(base, adminToken, "POST", `/api/provider-accounts/${providers.chat.acct.id}/tasks`, {
      type: "checkin",
      idempotency_key: `e2e-checkin-${Date.now()}`,
    });
    await adminReq(base, adminToken, "POST", `/api/provider-accounts/${providers.chat.acct.id}/tasks`, {
      type: "balance",
      idempotency_key: `e2e-balance-${Date.now()}`,
    });
    // The gateway's plugin task scheduler runs every 5s; wait for completion.
    const tasks = await waitFor(async () => {
      const res = await adminReq(base, adminToken, "GET", "/api/plugin-tasks?limit=50");
      const done = res.tasks.filter((t) => t.task_type === "checkin" || t.task_type === "balance")
        .filter((t) => t.status === "completed" || t.status === "failed");
      return done.length >= 2 ? done : null;
    }, 30000);
    const completed = tasks.filter((t) => t.status === "completed");
    ok(completed.length >= 2, "plugin tasks completed");
    const scReqs = mock.state.requests.filter((r) => r.path === "/checkin" || r.path === "/balance");
    eq(scReqs.length, 2, "plugin executed checkin and balance");
    ok(
      scReqs.every((r) => r.headers.authorization === "Bearer sk-e2e-key"),
      "plugin sent decrypted provider key",
    );
    ok(
      scReqs.every((r) => typeof r.headers["idempotency-key"] === "string" && r.headers["idempotency-key"].length > 0),
      "plugin sent idempotency key",
    );
    const chatAcct = await adminReq(
      base,
      adminToken,
      "GET",
      `/api/provider-accounts/${providers.chat.acct.id}`,
    );
    ok(chatAcct.last_checkin_at, "account last_checkin_at updated");
    eq(chatAcct.balance_micros, 12_500_000, "account balance_micros updated (12.5 * 1e6)");
    eq(chatAcct.balance_currency, "CNY", "account balance currency updated");
    // Plugin route and frontend asset are reachable with CSP headers.
    const lastCheckin = await apiFetch(base, "/p-checkin-demo/api/last-checkin", {
      headers: { Authorization: `Bearer ${adminToken}` },
    });
    eq(lastCheckin.status, 200, "plugin route returns 200");
    // CORS: only the opaque-origin plugin iframe (`Origin: null`) gets a grant,
    // and only on public routes. A real origin gets no ACAO.
    const corsNull = await apiFetch(base, "/p-checkin-demo/api/last-checkin", {
      headers: { Authorization: `Bearer ${adminToken}`, Origin: "null" },
    });
    eq(corsNull.status, 200, "public route with opaque origin returns 200");
    eq(corsNull.headers.get("access-control-allow-origin"), "null", "opaque origin gets CORS grant");
    eq(corsNull.headers.get("access-control-allow-credentials"), null, "no Allow-Credentials on plugin CORS");
    const corsEvil = await apiFetch(base, "/p-checkin-demo/api/last-checkin", {
      headers: { Authorization: `Bearer ${adminToken}`, Origin: "https://evil.example" },
    });
    eq(corsEvil.status, 200, "public route with foreign origin returns 200");
    eq(corsEvil.headers.get("access-control-allow-origin"), null, "foreign origin gets no CORS grant");
    // Preflight: Drogon auto-answers OPTIONS (200 + Allow/ACAM) before the
    // handler; it never echoes a foreign origin. The opaque origin is the only
    // one for which a CORS grant may appear.
    const preflightNull = await apiFetch(base, "/p-checkin-demo/api/last-checkin", {
      method: "OPTIONS",
      headers: { Origin: "null", "Access-Control-Request-Method": "GET" },
    });
    ok(preflightNull.status === 200 || preflightNull.status === 204,
       `preflight for public route returns 200/204 (got ${preflightNull.status})`);
    const preflightEvil = await apiFetch(base, "/p-checkin-demo/api/last-checkin", {
      method: "OPTIONS",
      headers: { Origin: "https://evil.example", "Access-Control-Request-Method": "GET" },
    });
    ok(preflightEvil.status === 200 || preflightEvil.status === 204,
       `preflight with foreign origin returns 200/204 (got ${preflightEvil.status})`);
    eq(preflightEvil.headers.get("access-control-allow-origin"), null,
       "preflight with foreign origin grants no CORS origin");
    // 404 probes share ONE per-IP bucket across namespaces: walking namespace
    // names must not yield a fresh budget (the 60-budget bucket is per IP).
    let probeAllowed = 0;
    let probeLimited = 0;
    for (let i = 0; i < 65; i++) {
      const ns = `zz${i}`; // different namespace each probe
      const r = await apiFetch(base, `/${ns}/api/probe-${i}`, { method: "GET" });
      if (r.status === 429) probeLimited++;
      else if (r.status === 404) probeAllowed++;
    }
    eq(probeAllowed, 60, "cross-namespace 404 probes share one 60/min per-IP bucket");
    ok(probeLimited >= 5, `404 probes turn into 429 after the bucket is exhausted (limited=${probeLimited})`);
    const frontendAnon = await apiFetch(base, "/plugins/checkin-demo/index.html");
    eq(frontendAnon.status, 401, "plugin frontend requires admin auth");
    const frontend = await apiFetch(base, "/plugins/checkin-demo/index.html", {
      headers: { Authorization: `Bearer ${adminToken}` },
    });
    eq(frontend.status, 200, "plugin frontend entry served");
    const manifestLeak = await apiFetch(base, "/plugins/checkin-demo/manifest.json", {
      headers: { Authorization: `Bearer ${adminToken}` },
    });
    eq(manifestLeak.status, 404, "manifest.json is not exposed as a frontend asset");
    const pkgLeak = await apiFetch(base, "/plugins/checkin-demo/index.js", {
      headers: { Authorization: `Bearer ${adminToken}` },
    });
    eq(pkgLeak.status, 404, "package code is not exposed as frontend asset");
    const appJs = await apiFetch(base, "/plugins/checkin-demo/app.js", {
      headers: { Authorization: `Bearer ${adminToken}` },
    });
    eq(appJs.status, 200, "assetsDir file served with auth");
    ok(
      (frontend.headers.get("content-security-policy") || "").includes("frame-ancestors 'self'"),
      "plugin frontend has CSP header",
    );
    // The removed sidecar internal endpoint must be gone.
    const noSidecar = await apiFetch(base, "/internal/sidecar/heartbeat", { method: "POST", body: {} });
    ok(noSidecar.status === 404 || noSidecar.status === 405, "sidecar internal endpoint removed");
    const catalog = await adminReq(base, adminToken, "GET", "/api/provider-accounts");
    const forms = catalog.task_forms;
    eq(forms.checkin["checkin-demo"].fields[1].name, "cookie", "check-in credential form");
    eq(forms.balance["checkin-demo"].fields.length, 1, "balance credential form");
    const bound = await adminReq(base, adminToken, "POST", "/api/provider-accounts", {
      name: "task-only",
      base_urls: [mockBase],
      task_config: {
        checkin: {
          plugin_id: "checkin-demo",
          credentials: { authorization: "Bearer test-task-checkin", cookie: "session=test-task-cookie" },
        },
        balance: {
          plugin_id: "checkin-demo",
          credentials: { authorization: "Bearer test-task-balance" },
        },
      },
    });
    ok(!JSON.stringify(bound).includes("test-task-"), "credential values hidden");
    eq(bound.task_config.checkin.configured_credentials.length, 2, "saved fields");
    const accountPath = `/api/provider-accounts/${bound.id}`;
    for (const [url, method, body] of [
      [accountPath, "PATCH", { task_config: { checkin: { plugin_id: "checkin-demo", credentials: { authorization: null } } } }],
      [accountPath + "/tasks", "POST", { type: "checkin", plugin_id: "other" }],
    ]) {
      const invalid = await apiFetch(base, url, {
        method, body, headers: { Authorization: `Bearer ${adminToken}` },
      });
      eq(invalid.status, 400, "reject missing required field or conflicting task plugin");
    }
    bound.task_config.balance.enabled = true;
    await adminReq(base, adminToken, "PATCH", accountPath, { task_config: bound.task_config });
    await adminReq(base, adminToken, "POST", accountPath + "/tasks", { type: "checkin" });
    const runs = await waitFor(async () => {
      const res = await adminReq(base, adminToken, "GET", "/api/plugin-tasks");
      const done = res.tasks.filter((task) => task.account_id === bound.id && task.status === "completed");
      return done.length >= 2 ? done : null;
    }, 30000);
    ok(!JSON.stringify(runs).includes("test-task-"), "task payloads hide credential values");
    for (const type of ["checkin", "balance"]) {
      const sent = mock.state.requests.filter((r) => r.headers.authorization === "Bearer test-task-" + type);
      eq(sent.length, 1, "one delegated " + type);
      eq(sent[0].path, "/" + type, "plugin chose endpoint");
      if (type === "checkin") eq(sent[0].headers.cookie, "session=test-task-cookie", "cookie resolved");
    }
    const updated = await adminReq(base, adminToken, "GET", accountPath);
    ok(updated.last_checkin_at, "bound task recorded check-in");
    eq(updated.balance_micros, 12_500_000, "scheduled plugin balance");
    console.log("[e2e] checkin plugin ok");

    // 9. Auth and balance errors -------------------------------------------
    const noKey = await apiFetch(base, "/v1/models");
    eq(noKey.status, 401, "missing API key rejected");
    const badKey = await apiFetch(base, "/v1/models", { headers: { Authorization: "Bearer mr_invalid" } });
    eq(badKey.status, 401, "invalid API key rejected");
    const carol = await createUserWithKey(base, adminToken, "carol", 0);
    beforeCount = mock.state.requests.length;
    const broke = await apiFetch(base, "/v1/chat/completions", {
      method: "POST",
      headers: { Authorization: `Bearer ${carol.apiKey}` },
      body: { model: "chat-model", messages: [{ role: "user", content: "hi" }] },
    });
    ok(broke.status >= 400 && broke.status < 500, `zero balance rejected with 4xx (got ${broke.status})`);
    eq(mock.state.requests.length, beforeCount, "no upstream call for zero balance user");

    // 10. Failure path, retries, no charge ---------------------------------
    const walletBeforeFail = await walletMicros(base, adminToken, bob.userId);
    beforeCount = mock.state.requests.length;
    const failed = await apiFetch(base, "/v1/chat/completions", {
      method: "POST",
      headers: bobAuth,
      body: { model: "fail-model", messages: [{ role: "user", content: "fail" }] },
    });
    ok(failed.status >= 500, `upstream failure surfaces 5xx (got ${failed.status})`);
    const failAttempts = mock.state.requests.slice(beforeCount).filter((r) => r.path === "/v1/chat/completions");
    ok(failAttempts.length >= 1 && failAttempts.length <= 3, `failure retried within budget (${failAttempts.length})`);
    eq(await walletMicros(base, adminToken, bob.userId), walletBeforeFail, "wallet unchanged on failure");
    console.log("[e2e] failure path ok");

    // 10b. SMTP delivery + email-verification open registration ---------------
    {
      console.log("[e2e] smtp + registration");
      const optsOff = await apiFetch(base, "/api/auth/registration-options");
      eq(optsOff.status, 200, "registration options available");
      eq(optsOff.json.enabled, false, "open registration disabled by default");
      const sendOff = await apiFetch(base, "/api/auth/register/send-code", {
        method: "POST",
        body: { email: "someone@example.com" },
      });
      eq(sendOff.status, 403, "send-code rejected when registration disabled");
      eq(sendOff.json.error.code, "registration_disabled", "disabled error code");
      const registerOff = await apiFetch(base, "/api/auth/register", {
        method: "POST",
        body: { email: "someone@example.com", username: "someone", password: "StrongPass1!", code: "123456" },
      });
      eq(registerOff.status, 403, "register rejected when registration disabled");

      const smtpSaved = await adminReq(base, adminToken, "PUT", "/api/smtp-config", {
        enabled: true,
        host: "127.0.0.1",
        port: mockSmtp.port,
        security: "none",
        username: "e2e-smtp-user",
        password: "e2e-smtp-pass",
        from_address: "no-reply@example.com",
        from_display_name: "MatrixRouter E2E",
        reply_to: "",
        connect_timeout_ms: 3000,
        send_timeout_ms: 5000,
      });
      eq(smtpSaved.enabled, true, "smtp enabled");
      eq(smtpSaved.password_configured, true, "smtp password configured");
      ok(!("password" in smtpSaved), "smtp API never returns plaintext password");
      ok(!("password_ciphertext" in smtpSaved), "smtp API never returns ciphertext");
      const smtpFetched = await adminReq(base, adminToken, "GET", "/api/smtp-config");
      ok(!("password" in smtpFetched), "smtp GET omits password");
      ok(!JSON.stringify(smtpFetched).includes("e2e-smtp-pass"), "smtp GET never echoes password");

      const beforeTest = mockSmtp.messages.length;
      const testMail = await apiFetch(base, "/api/smtp-config/test", {
        method: "POST",
        headers: { Authorization: `Bearer ${adminToken}` },
        body: { to: "smtp-test@example.com" },
      });
      eq(testMail.status, 200, "smtp test endpoint responds");
      eq(testMail.json.ok, true, `smtp test accepted (${testMail.text})`);
      eq(testMail.json.category, "none", "smtp test category none");
      await waitFor(() => mockSmtp.messages.length > beforeTest, 5000);
      ok(
        mockSmtp.messages[mockSmtp.messages.length - 1].includes("smtp-test@example.com"),
        "mock SMTP captured test email",
      );

      await adminReq(base, adminToken, "PUT", "/api/registration-config", {
        enabled: true,
        allowed_email_domains: ["example.com"],
        code_ttl_seconds: 600,
        resend_cooldown_seconds: 60,
        email_hourly_limit: 10,
        ip_hourly_limit: 100,
        max_code_attempts: 5,
        product_name: "MatrixRouter E2E",
      });
      const optsOn = await apiFetch(base, "/api/auth/registration-options");
      eq(optsOn.status, 200, "registration options after enable");
      eq(optsOn.json.enabled, true, "open registration enabled");
      ok(optsOn.json.allowed_email_domains.includes("example.com"), "domain whitelist exposed");

      const badDomain = await apiFetch(base, "/api/auth/register/send-code", {
        method: "POST",
        body: { email: "user@other.com" },
      });
      eq(badDomain.status, 400, "domain whitelist rejects other domain");
      eq(badDomain.json.error.code, "email_domain_not_allowed", "domain whitelist error code");

      // Cooldown enforcement to the same address.
      const coolBefore = mockSmtp.messages.length;
      const coolFirst = await apiFetch(base, "/api/auth/register/send-code", {
        method: "POST",
        body: { email: "cooldown@example.com" },
      });
      eq(coolFirst.status, 200, "first code request accepted");
      await waitFor(
        () => mockSmtp.messages.slice(coolBefore).some((m) => m.includes("To: <cooldown@example.com>")),
        5000,
      );
      const coolSecond = await apiFetch(base, "/api/auth/register/send-code", {
        method: "POST",
        body: { email: "cooldown@example.com" },
      });
      eq(coolSecond.status, 429, "resend cooldown enforced");
      eq(coolSecond.json.error.code, "rate_limit_exceeded", "cooldown error code");

      // Full registration flow: send code -> wrong code rejected -> correct code
      // creates account + session -> new credentials can log in.
      const beforeRegMail = mockSmtp.messages.length;
      const sendReg = await apiFetch(base, "/api/auth/register/send-code", {
        method: "POST",
        body: { email: "e2e-register@example.com" },
      });
      eq(sendReg.status, 200, "send registration code");
      eq(sendReg.json.ok, true, "send registration code ok");
      await waitFor(
        () =>
          mockSmtp.messages
            .slice(beforeRegMail)
            .some((m) => m.includes("To: <e2e-register@example.com>")),
        5000,
      );
      const regMail = mockSmtp.messages
        .slice(beforeRegMail)
        .reverse()
        .find((m) => m.includes("To: <e2e-register@example.com>"));
      const regCode = extractVerificationCode(regMail);
      ok(/^\d{6}$/.test(regCode), "verification code extracted from email");

      const wrongCode = regCode === "000000" ? "111111" : "000000";
      const badCodeRes = await apiFetch(base, "/api/auth/register", {
        method: "POST",
        body: {
          email: "e2e-register@example.com",
          username: "e2ereg",
          password: "E2ePass123!",
          code: wrongCode,
        },
      });
      eq(badCodeRes.status, 400, "wrong verification code rejected");
      eq(badCodeRes.json.error.code, "invalid_verification_code", "wrong code error code");

      const registerRes = await apiFetch(base, "/api/auth/register", {
        method: "POST",
        body: {
          email: "e2e-register@example.com",
          username: "e2ereg",
          password: "E2ePass123!",
          code: regCode,
        },
      });
      eq(registerRes.status, 201, `registration succeeded (${registerRes.text})`);
      ok(typeof registerRes.json.token === "string" && registerRes.json.token.length > 0, "registration issues session token");
      eq(registerRes.json.user.email, "e2e-register@example.com", "registered user email");
      eq(registerRes.json.user.role, "user", "registered user role");
      const regMe = await apiFetch(base, "/api/auth/me", {
        headers: { Authorization: `Bearer ${registerRes.json.token}` },
      });
      eq(regMe.status, 200, "registration session token authenticates");
      eq(regMe.json.user.username, "e2ereg", "session belongs to new user");
      const newLoginToken = await login(base, "e2ereg", "E2ePass123!");
      ok(newLoginToken.length > 0, "new account can log in");

      // Expired code is rejected (short TTL configured by admin).
      await adminReq(base, adminToken, "PUT", "/api/registration-config", {
        code_ttl_seconds: 1,
        resend_cooldown_seconds: 0,
      });
      const beforeExpiredMail = mockSmtp.messages.length;
      const expiredSend = await apiFetch(base, "/api/auth/register/send-code", {
        method: "POST",
        body: { email: "expired@example.com" },
      });
      eq(expiredSend.status, 200, "send code for expiry test");
      await waitFor(
        () =>
          mockSmtp.messages
            .slice(beforeExpiredMail)
            .some((m) => m.includes("To: <expired@example.com>")),
        5000,
      );
      const expiredMail = mockSmtp.messages
        .slice(beforeExpiredMail)
        .reverse()
        .find((m) => m.includes("To: <expired@example.com>"));
      const expiredCode = extractVerificationCode(expiredMail);
      ok(/^\d{6}$/.test(expiredCode), "expired-test code extracted");
      await sleep(1300);
      const expiredRes = await apiFetch(base, "/api/auth/register", {
        method: "POST",
        body: {
          email: "expired@example.com",
          username: "expireduser",
          password: "E2ePass123!",
          code: expiredCode,
        },
      });
      eq(expiredRes.status, 400, "expired verification code rejected");
      eq(expiredRes.json.error.code, "invalid_verification_code", "expired code error code");

      // Anti-enumeration: sending to an existing address returns the exact same
      // response body as an unregistered address.
      await adminReq(base, adminToken, "PUT", "/api/registration-config", {
        code_ttl_seconds: 600,
        resend_cooldown_seconds: 0,
      });
      const enumBefore = mockSmtp.messages.length;
      const enumExisting = await apiFetch(base, "/api/auth/register/send-code", {
        method: "POST",
        body: { email: "e2e-register@example.com" },
      });
      const enumFresh = await apiFetch(base, "/api/auth/register/send-code", {
        method: "POST",
        body: { email: "fresh-enum@example.com" },
      });
      eq(enumExisting.status, 200, "existing email send-code status");
      eq(enumFresh.status, 200, "fresh email send-code status");
      eq(enumExisting.text, enumFresh.text, "send-code responses identical (anti-enumeration)");
      await waitFor(
        () =>
          mockSmtp.messages
            .slice(enumBefore)
            .some((m) => m.includes("To: <e2e-register@example.com>")) &&
          mockSmtp.messages
            .slice(enumBefore)
            .some((m) => m.includes("To: <fresh-enum@example.com>")),
        5000,
      );
      const existingNotice = mockSmtp.messages
        .slice(enumBefore)
        .find((m) => m.includes("To: <e2e-register@example.com>"));
      const freshCodeMail = mockSmtp.messages
        .slice(enumBefore)
        .find((m) => m.includes("To: <fresh-enum@example.com>"));
      ok(extractVerificationCode(existingNotice) === "", "existing address receives no code");
      ok(/^\d{6}$/.test(extractVerificationCode(freshCodeMail)), "fresh address receives a code");
      await adminReq(base, adminToken, "PUT", "/api/registration-config", {
        resend_cooldown_seconds: 60,
      });
      console.log("[e2e] smtp + registration ok");
    }

    // 11. Plugin loading and hooks (separate gateway instance) -------------
    const cDll = path.join(ROOT, "build", "gw_example_c.dll");
    const cppDll = path.join(ROOT, "build", "gw_example_cpp.dll");
    if (!fs.existsSync(cDll) || !fs.existsSync(cppDll)) {
      throw new Error("example plugin DLLs are missing; build them first");
    }
    const caps = [
      "log",
      "metrics",
      "request_kv",
      "candidate_select",
      "request_header_modify",
      "response_observe",
    ];
    const pluginConfig = {
      enabled: true,
      timeout_ms: 500,
      slow_hook_warn_ms: 50,
      observation_fail_policy: "fail_open",
      allow: [
        {
          id: "gw_example_c",
          path: cDll.replace(/\\/g, "/"),
          factory_id: "default",
          sha256: sha256File(cDll),
          granted_capabilities: caps,
          fail_policy: "fail_open",
        },
        {
          id: "gw_example_cpp",
          path: cppDll.replace(/\\/g, "/"),
          factory_id: "default",
          sha256: sha256File(cppDll),
          granted_capabilities: caps,
          fail_policy: "fail_open",
        },
        {
          id: "provider-demo",
          path: path.join(ROOT, "plugins", "examples", "provider-demo").replace(/\\/g, "/"),
          granted_capabilities: ["provider_register", "provider_custom_protocol", "log", "config_schema"],
          fail_policy: "fail_open",
        },
      ],
    };
    gw2 = await startGateway({
      port: pluginPort,
      dbPath: path.join("build", "e2e", "plugins.db"),
      keyPath: path.join("build", "e2e", "plugins.key"),
      logName: "gateway-plugins",
      sidecar: false,
      plugins: pluginConfig,
    });
    const health2 = await apiFetch(gw2.base, "/health");
    eq(health2.json.plugins_loaded, true, "plugins_loaded true on gateway2");
    const adminToken2 = await login(gw2.base, "admin", ADMIN_PASSWORD);
    await setupProvider(gw2.base, adminToken2, mockBase);
    await adminReq(gw2.base, adminToken2, "POST", "/api/price-versions", {
      model_pattern: "*",
      input_per_million_micros: 1000000,
      output_per_million_micros: 2000000,
    });
    const dave = await createUserWithKey(gw2.base, adminToken2, "dave", 5_000_000);
    const pChat = await apiFetch(gw2.base, "/v1/chat/completions", {
      method: "POST",
      headers: { Authorization: `Bearer ${dave.apiKey}` },
      body: { model: "chat-model", messages: [{ role: "user", content: "plugins" }] },
    });
    eq(pChat.status, 200, `chat request with plugins (${pChat.text})`);
    const pluginList = await adminReq(gw2.base, adminToken2, "GET", "/api/plugins");
    const loaded = pluginList.plugins.filter((p) => p.status === "loaded");
    const nativeLoaded = loaded.filter((p) => p.kind === "native");
    eq(nativeLoaded.length, 2, `both C and C++ plugins loaded (${JSON.stringify(pluginList.plugins)})`);
    ok(loaded.some((p) => p.id === "provider-demo" && p.kind === "quickjs"), "provider-demo quickjs plugin loaded");
    for (const p of nativeLoaded) {
      ok(p.hook_calls > 0, `plugin ${p.id} hooks called (${p.hook_calls})`);
      eq(p.active_calls, 0, `plugin ${p.id} no active calls after request`);
    }
    console.log("[e2e] plugins ok");

    // 12. Custom providers (phase 4): mode A (built-in protocol adapter) and
    //     mode B (custom protocol buildRequest/parseResponse).
    {
      const pl2 = await adminReq(gw2.base, adminToken2, "GET", "/api/plugins");
      ok(pl2.plugins.some((p) => p.id === "provider-demo" && p.status === "loaded"), "provider-demo plugin loaded");
      const mkProvider = async (name, protocol, models) => {
        const tpl = await adminReq(gw2.base, adminToken2, "POST", "/api/provider-templates", {
          name,
        });
        const acct = await adminReq(gw2.base, adminToken2, "POST", "/api/provider-accounts", {
          template_id: tpl.id,
          name: `${name}-acct`,
          base_urls: [mockBase],
          models,
        });
        await adminReq(gw2.base, adminToken2, "POST", `/api/provider-accounts/${acct.id}/keys`, {
          name: "k1",
          protocols: [protocol],
          secret: "sk-e2e-key",
        });
        return { tpl, acct };
      };
      await mkProvider("demo-a", "provider-demo.demo-chat", ["demo-model"]);
      const modeA = await apiFetch(gw2.base, "/v1/chat/completions", {
        method: "POST",
        headers: { Authorization: `Bearer ${dave.apiKey}` },
        body: { model: "demo-model", stream: false, messages: [{ role: "user", content: "hi" }] },
      });
      eq(modeA.status, 200, `custom provider mode A returns 200 (${modeA.text})`);
      ok(modeA.text.includes("custom-mode-a"), "mode A response text transformed by endpoint template");
      const aReq = mock.state.requests.find((r) => r.path === "/custom/chat");
      ok(aReq && aReq.headers["x-demo-provider"] === "mode-a", "mode A transform header observed");

      await mkProvider("demo-b", "provider-demo.demo-custom", ["demo-custom-model"]);
      const modeB = await apiFetch(gw2.base, "/v1/chat/completions", {
        method: "POST",
        headers: { Authorization: `Bearer ${dave.apiKey}` },
        body: { model: "demo-custom-model", stream: false, messages: [{ role: "user", content: "hi" }] },
      });
      eq(modeB.status, 200, `custom provider mode B returns 200 (${modeB.text})`);
      ok(modeB.text.includes("custom-mode-b"), `mode B parseResponse produced client response text (${modeB.text})`);
      const bReq = mock.state.requests.find((r) => r.path === "/custom/proto");
      ok(bReq && typeof bReq.headers.authorization === "string", "mode B request carried auth header");
      console.log("[e2e] custom providers ok");
    }

    console.log(`\nE2E OK: ${assertionCount} assertions passed`);
  } finally {
    cleanup();
    await mock.close().catch(() => {});
    await mockSmtp.close().catch(() => {});
    await sleep(150);
  }
}

main().catch((err) => {
  console.error("\nE2E FAILED:", err?.stack || err);
  process.exitCode = 1;
});
