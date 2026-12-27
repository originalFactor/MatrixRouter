import { createClient, type Transport } from "wafer-ts";
import { fetch as backendFetch, log, plugin, registerTaskForm } from "matrixrouter";

// QuickJS does not provide the browser URL global used by wafer-ts. Keep the
// native implementation when available and supply only the fields wafer-ts
// reads when the plugin runtime has no URL implementation.
class RuntimeUrl {
  href: string;
  protocol: string;
  host: string;
  hostname: string;
  pathname: string;

  constructor(input: string | RuntimeUrl, base?: string | RuntimeUrl) {
    const raw = String(input instanceof RuntimeUrl ? input.href : input);
    let value = raw;
    if (!/^[a-z][a-z\d+.-]*:\/\//i.test(value)) {
      if (base === undefined) throw new TypeError(`Invalid URL: ${raw}`);
      const parent = new RuntimeUrl(base);
      if (value.startsWith("/")) {
        value = `${parent.protocol}//${parent.host}${value}`;
      } else {
        const directory = parent.pathname.slice(0, parent.pathname.lastIndexOf("/") + 1);
        value = `${parent.protocol}//${parent.host}${directory}${value}`;
      }
    }
    const match = /^([a-z][a-z\d+.-]*):\/\/([^/?#]*)([^?#]*)(\?[^#]*)?(#.*)?$/i.exec(value);
    if (!match || !match[2]) throw new TypeError(`Invalid URL: ${raw}`);
    this.protocol = `${match[1].toLowerCase()}:`;
    this.host = match[2];
    this.hostname = this.host.startsWith("[")
      ? this.host.slice(1, this.host.indexOf("]"))
      : this.host.split(":")[0];
    this.pathname = match[3] || "/";
    this.href = `${this.protocol}//${this.host}${this.pathname}${match[4] || ""}${match[5] || ""}`;
  }

  toString() {
    return this.href;
  }
}

const runtimeGlobal = globalThis as unknown as Record<string, unknown>;
if (typeof runtimeGlobal.URL !== "function") runtimeGlobal.URL = RuntimeUrl;

registerTaskForm("checkin", [
  {
    name: "preset",
    label: "签到 preset",
    type: "enum",
    required: true,
    secret: false,
    options: [
      { value: "newapi", label: "NewAPI" },
      { value: "agentrouter-account", label: "AgentRouter" },
      { value: "anyrouter", label: "AnyRouter" },
      { value: "apifuli", label: "AI福利站" },
      { value: "apikey-casa", label: "apikey.casa" },
      { value: "chatflowsai", label: "ChatflowsAI" },
      { value: "jarvis", label: "Jarvis" },
      { value: "omniai", label: "OmniAI" },
      { value: "openminds", label: "OpenMinds" },
      { value: "xingchi", label: "星池" },
      { value: "zenshi", label: "Zenshi" },
      { value: "12zx", label: "12ZX" },
      { value: "iosai", label: "iOSAI（需 Telegram）" },
      { value: "keyruo", label: "Keyruo（需 Telegram）" },
      { value: "generic", label: "通用 HTTP" },
    ],
  },
  { name: "token", label: "本 API key 的签到凭据" },
  { name: "telegram_account", label: "Telegram 账号", secret: false },
]);

registerTaskForm("balance", [
  {
    name: "preset",
    label: "余额 preset",
    type: "enum",
    required: true,
    secret: false,
    options: [
      { value: "openai", label: "OpenAI billing" },
      { value: "sub2api", label: "Sub2API" },
      { value: "newapi", label: "NewAPI" },
      { value: "anyrouter", label: "AnyRouter" },
      { value: "generic", label: "通用 HTTP" },
    ],
  },
  { name: "token", label: "本 API key 的余额凭据" },
  { name: "user_id", label: "NewAPI 用户 ID", secret: false },
]);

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

function credentialObject(task: Task): JsonObject {
  const value = text(task.credentials?.token);
  if (!value.startsWith("{")) return {};
  try { return object(JSON.parse(value)); } catch { return {}; }
}

function credentialToken(task: Task): string {
  const parsed = credentialObject(task);
  return text(parsed.access_token || parsed.token || task.credentials?.token);
}

function authHeader(task: Task): string {
  const token = credentialToken(task);
  if (token.includes("=") && !/^(Bearer|Basic)\s/i.test(token)) return "";
  if (token) return /^(Bearer|Basic)\s/i.test(token) ? token : `Bearer ${token}`;
  return text(task.auth_value);
}

function headersFor(task: Task, extra: Record<string, string> = {}): Record<string, string> {
  const headers: Record<string, string> = { accept: "application/json", ...extra };
  const authorization = authHeader(task);
  if (authorization) headers.authorization = authorization;
  const cookie = text(task.credentials?.cookie || credentialToken(task));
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

function resultFromPanel(label: string, status: { payload: JsonObject; response: Response }, claim?: { payload: JsonObject; response: Response }) {
  const wrapped = object(status.payload.data);
  const statusData = Object.keys(wrapped).length > 0 ? wrapped : status.payload;
  const state = object(statusData.checkin ?? statusData);
  const checked = state.checked_in === true || state.checked === true || state.claimed_today === true || state.claimed === true || state.done === true;
  if (state.enabled === false || state.can_checkin === false)
    return { ok: true, result: { checked_in: false, message: `${label} 未开放签到` } };
  if (checked) return { ok: true, result: { checked_in: true, message: `${label} 今日已签到` } };
  if (!claim) return failure(`${label} 签到状态响应无效`, status.response.status);
  if (!claim.response.ok) return failure(`${label} 签到请求失败`, claim.response.status, claim.response.status >= 500 || claim.response.status === 429);
  const claimData = object(claim.payload.data ?? claim.payload);
  const credit = number(claimData.amount ?? claimData.reward ?? claimData.quota_awarded ?? claimData.credit);
  return { ok: true, result: { checked_in: true, ...(credit !== null ? { credit } : {}), message: `${label} 签到成功` } };
}

async function panelCheckin(task: Task, base: string, label: string, statusPath: string, claimPath = statusPath) {
  if (!base) return failure(`${label} Base URL 无效`);
  const status = await request(task, join(base, statusPath));
  if (!status.response.ok) return failure(`${label} 签到状态查询失败`, status.response.status, status.response.status >= 500);
  const state = resultFromPanel(label, status);
  if (state.ok && state.result?.checked_in) return state;
  if (state.ok && state.result?.message?.includes("未开放")) return state;
  const claim = await request(task, join(base, claimPath), "POST");
  return resultFromPanel(label, status, claim);
}

async function accountLoginCheckin(task: Task, base: string, label: string) {
  const parsed = credentialObject(task);
  const username = text(task.credentials?.username || parsed.username);
  const password = text(task.credentials?.password || task.credentials?.secret || parsed.password || parsed.secret);
  if (!base || !username || !password) return failure(`${label} 需要 username 与 password`);
  const login = await request(task, join(base, "api/user/login"), "POST", { username, password });
  if (!login.response.ok) return failure(`${label} 登录失败`, login.response.status, login.response.status >= 500);
  const checked = login.payload.checked_in ?? object(login.payload.data).checked_in;
  if (checked === true) return { ok: true, result: { checked_in: true, message: `${label} 签到成功` } };
  if (checked === false) return { ok: true, result: { checked_in: true, message: `${label} 已登录，站点未新增签到额度` } };
  return failure(`${label} 登录响应缺少签到状态`);
}

async function telegramCheckin(task: Task, bot: string) {
  const account = text(task.credentials?.telegram_account || task.credentials?.telegramAccount);
  if (!account) return failure("请配置 Telegram 账号");
  if (!plugin || typeof plugin.call !== "function") return failure("Telegram 插件 API 不可用");
  const sent = await plugin.call("telegram", "sendMessage", {
    account,
    bot,
    message: "/checkin",
  }, { timeoutMs: 120000 });
  if (!sent || sent.ok !== true || !Number.isSafeInteger(Number(sent.messageId))) {
    return failure(text(sent?.message) || "Telegram 签到消息发送失败");
  }
  const result = await plugin.call("telegram", "waitForReply", {
    account,
    bot,
    afterId: Number(sent.messageId),
    timeoutMs: 120000,
  }, { timeoutMs: 120000 });
  if (!result || result.ok !== true) return failure(text(result?.message) || "Telegram 签到失败");
  return result;
}

async function telegramRedeemCheckin(task: Task, base: string, label: string, bot: string) {
  const telegram = await telegramCheckin(task, bot);
  if (!telegram.ok) return telegram;
  const reply = text(telegram.text || telegram.replyText);
  if (/已(?:经)?签(?:过)?到|already checked in/i.test(reply))
    return { ok: true, result: { checked_in: true, message: `${label} Telegram 提示今日已签到` } };
  const match = reply.match(/(?:兑换码|兌換碼|卡密|redemption\\s*code)\\s*(?:是|为|[:：])?\\s*[`*]*([A-Za-z0-9][A-Za-z0-9_-]{7,127})/i);
  const code = match?.[1] || "";
  if (!code) return failure(`${label} 未从 Telegram 回复中识别到兑换码`);
  const redeemed = await request(task, join(base, "api/v1/redeem"), "POST", { code });
  if (!redeemed.response.ok) return failure(`${label} 兑换失败`, redeemed.response.status, redeemed.response.status >= 500);
  const data = object(redeemed.payload.data ?? redeemed.payload);
  const credit = number(data.value ?? data.amount ?? data.credit);
  return { ok: true, result: { checked_in: true, ...(credit !== null ? { credit } : {}), message: `${label} 签到并兑换成功` } };
}

async function chatflowsTelegramCheckin(task: Task, base: string) {
  const telegram = await telegramCheckin(task, "@chatuserfl_bot");
  if (!telegram.ok) return telegram;
  const reply = text(telegram.text || telegram.replyText);
  if (!/签到成功|already checked in|已经签到/i.test(reply))
    return failure("ChatflowsAI Telegram 未确认签到成功");
  return panelCheckin(task, base, "ChatflowsAI", "api/checkin/status", "api/checkin");
}

async function checkin(task: Task) {
  const preset = text(task.credentials?.preset).toLowerCase();
  const base = rootOf(task.request?.template_base_url);
  if (preset === "newapi") return newApiCheckin(task, base);
  if (preset === "agentrouter-account") return accountLoginCheckin(task, base, "AgentRouter");
  if (preset === "anyrouter") return panelCheckin(task, base, "AnyRouter", "api/user/checkin");
  if (preset === "apifuli") return panelCheckin(task, base, "AI福利站", "api/v1/redeem/checkin");
  if (preset === "apikey-casa") return panelCheckin(task, base, "apikey.casa", "api/v1/redeem/checkin");
  if (preset === "chatflowsai") return chatflowsTelegramCheckin(task, base);
  if (preset === "jarvis") return panelCheckin(task, base, "Jarvis", "perks/api/status", "perks/api/checkin");
  if (preset === "omniai") return panelCheckin(task, base, "OmniAI", "api/checkin/status", "api/checkin");
  if (preset === "openminds") return panelCheckin(task, base, "OpenMinds", "claim/api/status", "claim/api/daily");
  if (preset === "xingchi") return panelCheckin(task, base, "星池", "api/v1/user/checkin", "api/v1/user/checkin");
  if (preset === "zenshi") return panelCheckin(task, base, "Zenshi", "api/forum/daily-checkin");
  if (preset === "12zx") return panelCheckin(task, base, "12ZX", "api/users/me/checkin");
  if (preset === "iosai") return telegramRedeemCheckin(task, base, "iOSAI", "@iosiosai_bot");
  if (preset === "keyruo") return telegramRedeemCheckin(task, base, "Keyruo", "@keyruobot");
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
    const result = await request(task, join(base, "v1/usage"));
    const value = number(result.payload.remaining);
    if (!result.response.ok || value === null || (object(result.payload).subscription && value < 0))
      return failure("Sub2API usage 接口查询失败", result.response.status, true);
    return { ok: true, result: { balance_micros: Math.round(value * 1000000) } };
  }
  if (preset === "newapi" || preset === "anyrouter") {
    const userId = text(task.credentials?.user_id);
    const headers = userId ? { "new-api-user": userId } : {};
    const result = await request(task, join(base, "api/user/self"), "GET", undefined, headers);
    const quota = number(object(result.payload.data).quota);
    const data = object(result.payload.data);
    if (!result.response.ok || result.payload.success === false || data.error || quota === null)
      return failure(`${preset} user/self 接口查询失败`, result.response.status, true);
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
