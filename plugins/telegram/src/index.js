import { Api, TelegramClient } from "teleproto";
import { StringSession } from "teleproto/sessions";
import { net, config, kv, log, registerRoute, registerFrontend } from "matrixrouter";
import { HostTransport, codedError, wait } from "./platform.js";
import { SESSION_PREFIX, META_PREFIX, PENDING_PREFIX, accountKey, floodWaitSeconds, selectReply, statusState, checkinResult } from "./state.js";
const ACCOUNT_RE = /^[A-Za-z0-9_-]{1,64}$/;
const locks = new Map();

function inputOf(value) {
  if (!value || typeof value !== "object") throw codedError("INVALID_ARGUMENT", "arguments must be an object");
  const account = String(value.account ?? value.accountId ?? value.account_id ?? "");
  if (!ACCOUNT_RE.test(account)) throw codedError("INVALID_ACCOUNT", "account must contain 1-64 letters, numbers, underscore or dash");
  return { ...value, account };
}

function pluginConfig() {
  const value = typeof config === "function" ? config() : config;
  return value && typeof value === "object" ? value : {};
}

function key(prefix, account) {
  return accountKey(prefix, account);
}

function readJson(name) {
  const value = kv?.get?.(name);
  if (value === null || value === undefined || value === "") return null;
  try {
    return JSON.parse(value);
  } catch {
    throw codedError("KV_CORRUPT", "Telegram plugin KV contains invalid data");
  }
}

function writeJson(name, value) {
  if (!kv?.set) throw codedError("KV_UNAVAILABLE", "persistent plugin KV is unavailable");
  kv.set(name, JSON.stringify(value));
}

function remove(name) {
  kv?.delete?.(name);
}

async function withAccountLock(account, operation) {
  const previous = locks.get(account) || Promise.resolve();
  let release;
  const current = new Promise((resolve) => { release = resolve; });
  const queued = previous.then(() => current);
  locks.set(account, queued);
  await previous;
  try {
    return await operation();
  } finally {
    release();
    if (locks.get(account) === queued) locks.delete(account);
  }
}

function proxyFromConfig(value) {
  const proxy = pluginConfig().proxy;
  if (!proxy) return undefined;
  if (!proxy || (proxy.type !== "socks5" && proxy.type !== "mtproxy")) {
    throw codedError("PROXY_INVALID", "proxy.type must be socks5 or mtproxy");
  }
  if (!proxy.host || !Number.isInteger(proxy.port)) throw codedError("PROXY_INVALID", "proxy host and port are required");
  if (proxy.type === "mtproxy" && !proxy.secret) throw codedError("PROXY_INVALID", "MTProxy secret is required");
  return {
    type: proxy.type,
    host: String(proxy.host),
    port: proxy.port,
    username: proxy.username,
    password: proxy.password,
    secret: proxy.secret
  };
}

function credentials() {
  const cfg = pluginConfig();
  const apiId = Number(cfg.api_id);
  const apiHash = String(cfg.api_hash || "");
  if (!Number.isSafeInteger(apiId) || apiId <= 0 || apiHash.length < 8) {
    throw codedError("CONFIG_INVALID", "api_id and api_hash must be configured");
  }
  return { apiId, apiHash, cfg };
}

function silentLogger() {
  return { info() {}, warn() {}, error() {}, debug() {} };
}

function createClient(account) {
  const { apiId, apiHash, cfg } = credentials();
  const session = readJson(key(SESSION_PREFIX, account))?.value || "";
  const timeoutMs = Number(cfg.connect_timeout_ms) || 30000;
  const proxy = proxyFromConfig(cfg);
  return new TelegramClient(new StringSession(session), apiId, apiHash, {
    transport: new HostTransport(proxy, timeoutMs),
    connectionRetries: 1,
    requestRetries: 1,
    reconnectRetries: 0,
    autoReconnect: false,
    catchUp: false,
    floodSleepThreshold: 0,
    baseLogger: silentLogger()
  });
}

function saveSession(account, client) {
  const value = client.session.save();
  if (value) writeJson(key(SESSION_PREFIX, account), { value, updatedAt: Date.now() });
}

async function connected(account, operation, { save = true } = {}) {
  return withAccountLock(account, async () => {
    const client = createClient(account);
    try {
      await client.connect();
      const result = await operation(client);
      if (save) saveSession(account, client);
      return result;
    } finally {
      await client.disconnect().catch(() => {});
    }
  });
}

function floodWait(error) {
  return floodWaitSeconds(error);
}

function publicError(error) {
  if (error?.code && /^[A-Z][A-Z0-9_]+$/.test(error.code)) {
    return { ok: false, code: error.code, message: String(error.message || "Telegram operation failed") };
  }
  const seconds = floodWait(error);
  if (seconds !== null) return { ok: false, code: "FLOOD_WAIT", message: "Telegram requested a wait", waitSeconds: seconds };
  const rpc = String(error?.errorMessage || "");
  if (rpc === "SESSION_PASSWORD_NEEDED") return { ok: false, code: "PASSWORD_REQUIRED", message: "Two-step verification password is required" };
  if (/PHONE_CODE_(?:INVALID|EXPIRED)/.test(rpc)) return { ok: false, code: "LOGIN_CODE_INVALID", message: "The Telegram login code is invalid or expired" };
  if (/PHONE_NUMBER_INVALID|PHONE_NUMBER_BANNED/.test(rpc)) return { ok: false, code: "PHONE_INVALID", message: "The Telegram phone number is invalid or blocked" };
  if (/AUTH_KEY|AUTH_RESTART/.test(rpc)) return { ok: false, code: "AUTH_FAILED", message: "Telegram authorization failed" };
  return { ok: false, code: "TELEGRAM_ERROR", message: "Telegram operation failed" };
}

async function runSafely(operation) {
  try {
    return await operation();
  } catch (error) {
    return publicError(error);
  }
}

function messageText(message) {
  return String(message?.message ?? message?.text ?? "");
}

function messageId(message) {
  const value = Number(message?.id);
  return Number.isSafeInteger(value) ? value : 0;
}

async function findReply(client, bot, afterId, timeoutMs, buttonText) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() <= deadline) {
    const messages = await client.getMessages(bot, { limit: 20 });
    const replay = [];
    for (const message of messages || []) {
      if (buttonText === undefined || typeof message.getButtons !== "function") {
        replay.push(message);
        continue;
      }
      const rows = await message.getButtons();
      replay.push({ ...message, buttons: rows || [] });
    }
    const match = selectReply(replay, afterId, buttonText);
    if (match) return match;
    await wait(500);
  }
  throw codedError(buttonText ? "CHECKIN_BUTTON_TIMEOUT" : "CHECKIN_REPLY_TIMEOUT", "Telegram bot reply timed out");
}

export async function loginStart(args) {
  return runSafely(async () => {
    const input = inputOf(args);
    const phone = String(input.phone || input.phoneNumber || "");
    if (!/^\+?[0-9][0-9 -]{5,31}$/.test(phone)) throw codedError("PHONE_INVALID", "phone is required");
    return connected(input.account, async (client) => {
      const sent = await client.sendCode(credentials(), phone, false);
      writeJson(key(PENDING_PREFIX, input.account), { phone, phoneCodeHash: sent.phoneCodeHash, updatedAt: Date.now() });
      writeJson(key(META_PREFIX, input.account), { state: "code_required", updatedAt: Date.now() });
      return { ok: true, state: "code_required", viaApp: !!sent.isCodeViaApp };
    });
  });
}

export async function loginCode(args) {
  return runSafely(async () => {
    const input = inputOf(args);
    const code = String(input.code || input.phoneCode || "").trim();
    if (!code) throw codedError("LOGIN_CODE_INVALID", "code is required");
    const pending = readJson(key(PENDING_PREFIX, input.account));
    if (!pending?.phone || !pending?.phoneCodeHash) throw codedError("LOGIN_STATE_MISSING", "loginStart must be called first");
    return connected(input.account, async (client) => {
      try {
        await client.invoke(new Api.auth.SignIn({ phoneNumber: pending.phone, phoneCodeHash: pending.phoneCodeHash, phoneCode: code }));
      } catch (error) {
        if (String(error?.errorMessage || "") === "SESSION_PASSWORD_NEEDED") {
          writeJson(key(META_PREFIX, input.account), { state: "password_required", updatedAt: Date.now() });
          return { ok: true, state: "password_required" };
        }
        throw error;
      }
      remove(key(PENDING_PREFIX, input.account));
      writeJson(key(META_PREFIX, input.account), { state: "authorized", updatedAt: Date.now() });
      return { ok: true, state: "authorized" };
    });
  });
}

export async function loginPassword(args) {
  return runSafely(async () => {
    const input = inputOf(args);
    const password = String(input.password || "");
    if (!password) throw codedError("PASSWORD_REQUIRED", "password is required");
    return connected(input.account, async (client) => {
      await client.signInWithPassword(credentials(), { password, onError: () => true });
      remove(key(PENDING_PREFIX, input.account));
      writeJson(key(META_PREFIX, input.account), { state: "authorized", updatedAt: Date.now() });
      return { ok: true, state: "authorized" };
    });
  });
}

export async function status(args) {
  return runSafely(async () => {
    const input = inputOf(args);
    if (!readJson(key(SESSION_PREFIX, input.account))?.value) return { ok: true, state: "logged_out", authorized: false };
    return connected(input.account, async (client) => {
      const authorized = await client.isUserAuthorized();
      const state = statusState(!!authorized);
      writeJson(key(META_PREFIX, input.account), { state, updatedAt: Date.now() });
      return { ok: true, state, authorized: !!authorized };
    });
  });
}

export async function sendMessage(args) {
  return runSafely(async () => {
    const input = inputOf(args);
    const bot = String(input.bot || "");
    const message = String(input.message || input.text || "");
    if (!bot || !message) throw codedError("INVALID_ARGUMENT", "bot and message are required");
    return connected(input.account, async (client) => {
      const sent = await client.sendMessage(bot, { message });
      return { ok: true, messageId: messageId(sent) };
    });
  });
}

export async function checkin(args) {
  return runSafely(async () => {
    const input = inputOf(args);
    const bot = String(input.bot || "");
    const command = String(input.command || "");
    const buttonText = input.buttonText === undefined ? undefined : String(input.buttonText);
    if (!bot || !command) throw codedError("INVALID_ARGUMENT", "bot and command are required");
    const timeoutMs = Math.min(120000, Math.max(1000, Number(input.timeoutMs) || Number(pluginConfig().response_timeout_ms) || 30000));
    return connected(input.account, async (client) => {
      const sent = await client.sendMessage(bot, { message: command });
      const first = await findReply(client, bot, messageId(sent), timeoutMs, buttonText);
      let final = first;
      if (buttonText !== undefined) {
        await first.click({ text: buttonText });
        final = await findReply(client, bot, messageId(first), timeoutMs);
      }
      return checkinResult(messageText(final), buttonText);
    });
  });
}

export async function logout(args) {
  return runSafely(async () => {
    const input = inputOf(args);
    const sessionName = key(SESSION_PREFIX, input.account);
    if (!readJson(sessionName)?.value) {
      remove(key(META_PREFIX, input.account));
      remove(key(PENDING_PREFIX, input.account));
      return { ok: true, state: "logged_out" };
    }
    await connected(input.account, async (client) => {
      await client.logOut();
      return null;
    }, { save: false });
    remove(sessionName);
    remove(key(META_PREFIX, input.account));
    remove(key(PENDING_PREFIX, input.account));
    return { ok: true, state: "logged_out" };
  });
}

function routeResponse(status, value) {
  return {
    status,
    contentType: "application/json; charset=utf-8",
    body: JSON.stringify(value)
  };
}

function routeBody(request) {
  if (!request || typeof request.body !== "string" || request.body.length > 16384) {
    throw codedError("INVALID_ARGUMENT", "JSON request body is required");
  }
  try {
    const value = JSON.parse(request.body);
    if (!value || typeof value !== "object" || Array.isArray(value)) throw new Error("object required");
    return value;
  } catch {
    throw codedError("INVALID_ARGUMENT", "request body must be valid JSON");
  }
}

function listAccounts() {
  const keys = [...(kv?.list?.(SESSION_PREFIX) || []), ...(kv?.list?.(PENDING_PREFIX) || [])];
  const seen = new Set();
  const accounts = [];
  for (const rawKey of keys) {
    const sessionKey = String(rawKey);
    const prefix = sessionKey.startsWith(SESSION_PREFIX) ? SESSION_PREFIX : PENDING_PREFIX;
    const account = sessionKey.slice(prefix.length);
    if (!ACCOUNT_RE.test(account) || seen.has(account)) continue;
    seen.add(account);
    const meta = readJson(key(META_PREFIX, account));
    accounts.push({ account, state: meta?.state || (prefix === PENDING_PREFIX ? "code_required" : "unknown") });
  }
  return accounts;
}

async function accountListRoute() {
  try {
    return routeResponse(200, { ok: true, accounts: listAccounts() });
  } catch (error) {
    return routeResponse(500, publicError(error));
  }
}

registerRoute("GET", "/p-telegram/api/accounts", { auth: "admin", maxBodyBytes: 1024 }, accountListRoute);
registerRoute("GET", "/p-telegram/api/status", { auth: "admin", maxBodyBytes: 1024 }, accountListRoute);

registerRoute("POST", "/p-telegram/api/action", { auth: "admin", maxBodyBytes: 16384 }, async (request) => {
  try {
    const body = routeBody(request);
    const action = String(body.action || "");
    const args = body.args && typeof body.args === "object" ? body.args : body;
    let result;
    switch (action) {
      case "loginStart": result = await loginStart(args); break;
      case "loginCode": result = await loginCode(args); break;
      case "loginPassword": result = await loginPassword(args); break;
      case "status": result = await status(args); break;
      case "sendMessage": result = await sendMessage(args); break;
      case "checkin": result = await checkin(args); break;
      case "logout": result = await logout(args); break;
      default: return routeResponse(400, { ok: false, code: "INVALID_ACTION", message: "unknown Telegram action" });
    }
    return routeResponse(result?.ok === false ? 400 : 200, result);
  } catch (error) {
    return routeResponse(400, publicError(error));
  }
});

registerFrontend({ navLabel: "Telegram", navKey: "telegram", icon: "Send", assetsDir: "web" });

void net;
void log;
