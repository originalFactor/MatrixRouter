// Built-in provider task presets extracted from magpie-autocompact.
// Keep provider credentials in task.credentials. The provider inference key is
// available only as task.auth_value and is resolved by the host fetch bridge.
import { fetch, log } from "matrixrouter";

function text(value) {
  return typeof value === "string" ? value.trim() : "";
}

function number(value) {
  if (typeof value === "number" && Number.isFinite(value)) return value;
  if (typeof value === "string" && value.trim() && Number.isFinite(Number(value))) return Number(value);
  return null;
}

function object(value) {
  return value !== null && typeof value === "object" && !Array.isArray(value) ? value : {};
}

function rootOf(value) {
  const raw = text(value).replace(/[?#].*$/, "").replace(/\/v1\/?$/i, "").replace(/\/+$/, "");
  return /^https?:\/\//i.test(raw) ? raw + "/" : "";
}

function join(base, path) {
  return base.replace(/\/+$/, "") + "/" + path.replace(/^\/+/, "");
}

function authHeader(task) {
  const token = text(task.credentials?.token);
  if (token.includes("=") && !/^(Bearer|Basic)\s/i.test(token)) return "";
  if (token) {
    if (/^(Bearer|Basic)\s/i.test(token)) return token;
    return "Bearer " + token;
  }
  return task.auth_value || "";
}

function headersFor(task, extra = {}) {
  const headers = { accept: "application/json", ...extra };
  const authorization = authHeader(task);
  if (authorization) headers.authorization = authorization;
  const cookie = text(task.credentials?.cookie || task.credentials?.token);
  if (cookie && cookie.includes("=") && !authorization) headers.cookie = cookie;
  return headers;
}

async function request(task, url, method = "GET", body, extraHeaders = {}) {
  const headers = headersFor(task, extraHeaders);
  const init = { method, headers, timeoutMs: 60000 };
  if (body !== undefined) {
    headers["content-type"] = "application/json";
    init.body = JSON.stringify(body);
  }
  const response = await fetch(url, init);
  let payload = null;
  try { payload = await response.json(); } catch { payload = null; }
  return { response, payload: object(payload) };
}

function failure(message, status = 0, retryable = false) {
  return { ok: false, retryable, httpStatus: status, error: message };
}

async function newApiCheckin(task, base) {
  const status = await request(task, join(base, "api/user/checkin"));
  if (status.response.status === 401) return failure("NewAPI access token 已失效");
  if (!status.response.ok) return failure("读取 NewAPI 签到状态失败", status.response.status, status.response.status >= 500);
  const data = object(status.payload.data);
  const stats = object(data.stats);
  if (status.payload.success !== true || typeof data.enabled !== "boolean" || typeof stats.checked_in_today !== "boolean")
    return failure("NewAPI 签到状态响应无效");
  if (!data.enabled) return { ok: true, result: { message: "NewAPI 未开放签到" } };
  if (stats.checked_in_today) return { ok: true, result: { checked_in: true, message: "NewAPI 今日已签到" } };
  const claim = await request(task, join(base, "api/user/checkin"), "POST");
  if (!claim.response.ok) return failure("NewAPI 签到请求失败", claim.response.status, claim.response.status >= 500 || claim.response.status === 429);
  const quota = number(object(claim.payload.data).quota_awarded);
  if (claim.payload.success !== true || quota === null || quota < 0) return failure("NewAPI 签到响应缺少有效奖励");
  return { ok: true, result: { checked_in: true, credit: quota / 500000, message: "NewAPI 签到成功" } };
}

async function genericCheckin(task) {
  const url = text(task.request?.url) || text(task.request?.template_base_url);
  if (!/^https?:\/\//i.test(url)) return failure("签到目标 URL 无效");
  const method = text(task.request?.method) || "POST";
  const result = await request(task, url, method, task.request?.body);
  if (!result.response.ok) return failure(`签到请求 HTTP ${result.response.status}`, result.response.status, result.response.status >= 500 || result.response.status === 429);
  return { ok: true, result: { checked_in: true, http_status: result.response.status, value: result.payload } };
}

async function checkin(task) {
  const preset = text(task.credentials?.preset).toLowerCase();
  const base = rootOf(task.request?.template_base_url);
  if (preset === "newapi") return newApiCheckin(task, base);
  if (["generic", "http"].includes(preset)) return genericCheckin(task);
  return failure(`未知签到 preset：${preset}`);
}

async function readOpenAiBalance(task, base) {
  const subscription = await request(task, join(base, "dashboard/billing/subscription"));
  const endDate = new Date(Date.now() + 86400000).toISOString().slice(0, 10);
  const usage = await request(task, join(base, "dashboard/billing/usage") + "?start_date=1970-01-01&end_date=" + endDate);
  if (!subscription.response.ok || !usage.response.ok) return failure("OpenAI billing 接口查询失败", subscription.response.status || usage.response.status, true);
  const limit = number(subscription.payload.hard_limit_usd);
  const used = number(usage.payload.total_usage);
  if (limit === null || used === null) return failure("OpenAI billing 响应缺少额度字段");
  return { ok: true, result: { balance_micros: Math.round((limit - used / 100) * 1000000), currency: "USD" } };
}

async function balance(task) {
  const preset = text(task.credentials?.preset).toLowerCase();
  const base = rootOf(task.request?.template_base_url);
  if (!base) return failure("余额查询 Base URL 无效");
  if (preset === "openai") return readOpenAiBalance(task, base);
  if (preset === "sub2api") {
    const result = await request(task, join(base, "usage"));
    const value = number(result.payload.remaining);
    if (!result.response.ok || value === null) return failure("Sub2API usage 接口查询失败", result.response.status, true);
    return { ok: true, result: { balance_micros: Math.round(value * 1000000) } };
  }
  if (["newapi", "anyrouter"].includes(preset)) {
    const userId = text(task.credentials?.user_id);
    const headers = userId ? { "new-api-user": userId } : {};
    const result = await request(task, join(base, "api/user/self"), "GET", undefined, headers);
    const quota = number(object(result.payload.data).quota);
    if (!result.response.ok || quota === null) return failure(`${preset} user/self 接口查询失败`, result.response.status, true);
    return { ok: true, result: { balance_micros: Math.round((quota / 500000) * 1000000), currency: "USD" } };
  }
  if (["generic", "http"].includes(preset)) {
    const url = text(task.request?.url) || text(task.request?.template_base_url);
    const result = await request(task, url, text(task.request?.method) || "GET", task.request?.body);
    const value = number(result.payload.value ?? result.payload.balance ?? result.payload.data?.balance);
    if (!result.response.ok || value === null) return failure("通用余额响应缺少数字额度", result.response.status, true);
    const scale = number(task.request?.scale) ?? 1000000;
    return { ok: true, result: { balance_micros: Math.round(value * scale), ...(text(task.request?.currency) ? { currency: text(task.request.currency) } : {}) } };
  }
  return failure(`未知余额 preset：${preset}`);
}

export async function onPluginTask(task) {
  log.info(`magpie preset ${task.task_type} for account ${task.account_id}`);
  try {
    const outcome = task.task_type === "checkin" ? await checkin(task) : await balance(task);
    if (outcome.ok && outcome.result?.checked_in) outcome.result.message = outcome.result.message || "签到成功";
    return outcome;
  } catch (error) {
    return failure(`请求失败：${error?.message || error}`, 0, true);
  }
}
