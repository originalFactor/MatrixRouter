import { createClient, type Transport } from "wafer-ts";
import { fetch as backendFetch, log } from "matrixrouter";

type JsonObject = Record<string, unknown>;
type Task = {
  task_type?: string;
  account_id?: string;
  auth_value?: string;
  auth_style?: string;
  credentials?: Record<string, unknown>;
  request?: JsonObject;
  wafer?: ReturnType<typeof createClient>;
};

const text = (value: unknown) => typeof value === "string" ? value.trim() : "";

function number(value: unknown): number | null {
  if (typeof value === "number" && Number.isFinite(value)) return value;
  if (typeof value === "string" && value.trim() && Number.isFinite(Number(value))) return Number(value);
  return null;
}

function object(value: unknown): JsonObject {
  return value !== null && typeof value === "object" && !Array.isArray(value) ? value as JsonObject : {};
}

function rootOf(value: unknown): string {
  const raw = text(value).replace(/[?#].*$/, "").replace(/\/v1\/?$/i, "").replace(/\/+$/, "");
  return /^https?:\/\//i.test(raw) ? `${raw}/` : "";
}

function join(base: string, path: string): string {
  return `${base.replace(/\/+$/, "")}/${path.replace(/^\/+/, "")}`;
}

function authHeader(task: Task): string {
  const token = text(task.credentials?.token);
  if (token.includes("=") && !/^(Bearer|Basic)\s/i.test(token)) return "";
  if (token) return /^(Bearer|Basic)\s/i.test(token) ? token : `Bearer ${token}`;
  return text(task.auth_value);
}

function headersFor(task: Task, extra: Record<string, string> = {}): Record<string, string> {
  const headers: Record<string, string> = { accept: "application/json", ...extra };
  const authorization = authHeader(task);
  if (authorization) headers.authorization = authorization;
  const cookie = text(task.credentials?.cookie || task.credentials?.token);
  if (cookie && cookie.includes("=") && !authorization) headers.cookie = cookie;
  return headers;
}

// wafer-ts receives a transport instead of a global fetch. This keeps all
// network I/O on MatrixRouter's curl-impersonate-backed bridge.
const transport: Transport = {
  name: "matrixrouter-fetch",
  async fetch(request) {
    const headers: Record<string, string> = {};
    for (const [name, value] of request.headers) headers[name] = value;
    return backendFetch(request.url, {
      method: request.method,
      headers,
      ...(request.body === undefined ? {} : { body: request.body }),
      timeoutMs: 60000,
    }) as never;
  },
};

async function request(task: Task, url: string, method = "GET", body?: unknown, extraHeaders: Record<string, string> = {}) {
  const headers = headersFor(task, extraHeaders);
  const client = task.wafer ?? createClient({ transport, timeout: 60000, retries: 0, solveChallenges: true });
  const result = await client.fetch(url, {
    method,
    headers,
    ...(body === undefined ? {} : { body: JSON.stringify(body) }),
  });
  let payload: JsonObject = {};
  try { payload = object(await result.json()); } catch { /* Preserve the HTTP status for the caller. */ }
  return { response: result, payload };
}

function failure(message: string, status = 0, retryable = false) {
  return { ok: false, retryable, httpStatus: status, error: message };
}

async function newApiCheckin(task: Task, base: string) {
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

async function genericCheckin(task: Task) {
  const requestConfig = object(task.request);
  const url = text(requestConfig.url) || text(requestConfig.template_base_url);
  if (!/^https?:\/\//i.test(url)) return failure("签到目标 URL 无效");
  const method = text(requestConfig.method) || "POST";
  const result = await request(task, url, method, requestConfig.body);
  if (!result.response.ok) return failure(`签到请求 HTTP ${result.response.status}`, result.response.status, result.response.status >= 500 || result.response.status === 429);
  return { ok: true, result: { checked_in: true, http_status: result.response.status, value: result.payload } };
}

async function checkin(task: Task) {
  const preset = text(task.credentials?.preset).toLowerCase();
  const base = rootOf(task.request?.template_base_url);
  if (preset === "newapi") return newApiCheckin(task, base);
  if (preset === "generic" || preset === "http") return genericCheckin(task);
  return failure(`未知签到 preset：${preset}`);
}

async function readOpenAiBalance(task: Task, base: string) {
  const subscription = await request(task, join(base, "dashboard/billing/subscription"));
  const endDate = new Date(Date.now() + 86400000).toISOString().slice(0, 10);
  const usage = await request(task, `${join(base, "dashboard/billing/usage")}?start_date=1970-01-01&end_date=${endDate}`);
  if (!subscription.response.ok || !usage.response.ok) return failure("OpenAI billing 接口查询失败", subscription.response.status || usage.response.status, true);
  const limit = number(subscription.payload.hard_limit_usd);
  const used = number(usage.payload.total_usage);
  if (limit === null || used === null) return failure("OpenAI billing 响应缺少额度字段");
  return { ok: true, result: { balance_micros: Math.round((limit - used / 100) * 1000000), currency: "USD" } };
}

async function balance(task: Task) {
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
  if (preset === "newapi" || preset === "anyrouter") {
    const userId = text(task.credentials?.user_id);
    const headers = userId ? { "new-api-user": userId } : {};
    const result = await request(task, join(base, "api/user/self"), "GET", undefined, headers);
    const quota = number(object(result.payload.data).quota);
    if (!result.response.ok || quota === null) return failure(`${preset} user/self 接口查询失败`, result.response.status, true);
    return { ok: true, result: { balance_micros: Math.round((quota / 500000) * 1000000), currency: "USD" } };
  }
  if (preset === "generic" || preset === "http") {
    const requestConfig = object(task.request);
    const url = text(requestConfig.url) || text(requestConfig.template_base_url);
    const result = await request(task, url, text(requestConfig.method) || "GET", requestConfig.body);
    const value = number(result.payload.value ?? result.payload.balance ?? object(result.payload.data).balance);
    if (!result.response.ok || value === null) return failure("通用余额响应缺少数字额度", result.response.status, true);
    const scale = number(requestConfig.scale) ?? 1000000;
    const currency = text(requestConfig.currency);
    return { ok: true, result: { balance_micros: Math.round(value * scale), ...(currency ? { currency } : {}) } };
  }
  return failure(`未知余额 preset：${preset}`);
}

export async function onPluginTask(task: Task) {
  log.info(`magpie preset ${task.task_type || ""} for account ${task.account_id || ""}`);
  try {
    // Keep cookies and WAF state inside one task. Provider API keys must not
    // share a wafer client or its cookie jar.
    task.wafer = createClient({ transport, timeout: 60000, retries: 0, solveChallenges: true });
    const outcome = task.task_type === "checkin" ? await checkin(task) : await balance(task);
    if (outcome.ok && outcome.result?.checked_in) outcome.result.message = outcome.result.message || "签到成功";
    return outcome;
  } catch (error) {
    return failure(`请求失败：${error instanceof Error ? error.message : String(error)}`, 0, true);
  }
}
