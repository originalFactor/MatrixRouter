// MatrixRouter QuickJS plugin example: provider check-in / balance helper.
//
// Migrated from the removed Node sidecar worker (sidecar.mjs). The host runs
// onPluginTask(task) on this plugin's dedicated JS worker thread and applies
// the returned balance/check-in result to the provider account.
import {
  fetch,
  kv,
  log,
  config,
  secret,
  timer,
  ctx,
  host,
  registerRoute,
  registerFrontend,
} from "matrixrouter";

const PLUGIN_ID = "checkin-demo";

// Extracts a value by dot/bracket path (e.g. "data.0.balance" or "data[0].balance").
function extractPath(value, expr) {
  if (expr === undefined || expr === null || expr === "") return value;
  const tokens = [];
  const re = /([^.[\]]+)|\[(\d+)\]/g;
  let m;
  while ((m = re.exec(String(expr))) !== null) {
    if (m[1] !== undefined) tokens.push(m[1]);
    else tokens.push(Number(m[2]));
  }
  let cur = value;
  for (const token of tokens) {
    if (cur === null || cur === undefined) return undefined;
    cur = cur[token];
  }
  return cur;
}

function hasHeader(headers, name) {
  return Object.keys(headers).some((k) => k.toLowerCase() === name);
}

function buildAuthHeader(task, req, headers) {
  const authStyle = req.auth_style || task.auth_style || "bearer";
  // Secret is a host reference; the host resolves it when copying headers.
  const sec = secret("provider_api_key");
  if (authStyle === "x-api-key") headers["x-api-key"] = sec;
  else headers["authorization"] = sec;
}

export async function onPluginTask(task) {
  log.info(`plugin task ${task.task_type} for account ${task.account_id}`);
  const req = task.request && typeof task.request === "object" ? task.request : {};
  if (task.credentials?.authorization) {
    const base = req.template_base_url.replace(/\/+$/, "");
    req.url = base + "/" + task.task_type;
    if (task.task_type === "balance") {
      req.response_path = "data.balance";
      req.scale = 1000000;
    }
  }
  const url = req.url;
  if (typeof url !== "string" || !/^https?:\/\//i.test(url)) {
    return { ok: false, retryable: false, httpStatus: 0, error: "task request url is invalid" };
  }
  const method = String(req.method || (task.task_type === "checkin" ? "POST" : "GET")).toUpperCase();
  const headers = {};
  if (req.headers && typeof req.headers === "object") {
    for (const [k, v] of Object.entries(req.headers)) {
      if (typeof v === "string") headers[k] = v;
    }
  }
  // Provider key: the host injects an opaque auth reference (`task.auth_value`)
  // that fetch() resolves into the header; the plaintext never enters JS.
  const authStyle = req.auth_style || task.auth_style || "bearer";
  if (!hasHeader(headers, "authorization") && !hasHeader(headers, "x-api-key")) {
    if (task.credentials?.authorization) {
      headers.authorization = task.credentials.authorization;
      if (task.credentials.cookie) headers.cookie = task.credentials.cookie;
    } else if (task.auth_value) {
      if (authStyle === "x-api-key") headers["x-api-key"] = task.auth_value;
      else headers["authorization"] = task.auth_value;
    } else {
      buildAuthHeader(task, req, headers);
    }
  }
  if (!hasHeader(headers, "idempotency-key")) {
    headers["Idempotency-Key"] = task.task_id || task.idempotency_key || "matrixrouter-task";
  }

  let body;
  if (req.body !== undefined && req.body !== null && method !== "GET" && method !== "HEAD") {
    if (typeof req.body === "string") {
      body = req.body;
    } else {
      body = JSON.stringify(req.body);
    }
    if (!hasHeader(headers, "content-type")) headers["content-type"] = "application/json";
  }

  let res;
  try {
    res = await fetch(url, { method, headers, body, timeoutMs: 15000 });
  } catch (err) {
    return {
      ok: false,
      retryable: true,
      httpStatus: 0,
      error: `upstream request failed: ${err?.message || err}`.slice(0, 400),
    };
  }

  let text = "";
  try {
    text = await res.text();
  } catch {
    text = "";
  }
  let parsed = null;
  if (text) {
    try {
      parsed = JSON.parse(text);
    } catch {
      parsed = null;
    }
  }
  if (!res.ok) {
    return {
      ok: false,
      retryable: res.status === 429 || res.status >= 500,
      httpStatus: res.status,
      error: `upstream http ${res.status}`.slice(0, 400),
    };
  }

  const result = { http_status: res.status };
  const raw = parsed !== null ? parsed : text;
  const value = extractPath(raw, req.response_path);
  if (req.response_path !== undefined && req.response_path !== null && req.response_path !== "") {
    result.value = value === undefined ? null : value;
  }
  if (task.task_type === "balance") {
    const numeric =
      typeof value === "number"
        ? value
        : typeof value === "string" && value.trim() !== "" && Number.isFinite(Number(value))
          ? Number(value)
          : null;
    const scale = typeof req.scale === "number" && Number.isFinite(req.scale) ? req.scale : 1;
    if (numeric !== null) result.balance_micros = Math.round(numeric * scale);
    let currency = "";
    if (parsed && typeof parsed === "object") {
      if (typeof parsed.currency === "string") currency = parsed.currency;
      else if (typeof parsed.balance_currency === "string") currency = parsed.balance_currency;
    }
    if (!currency && typeof req.currency === "string") currency = req.currency;
    if (currency) result.currency = currency;
  } else if (task.task_type === "checkin") {
    result.checked_in = true;
    if (value !== undefined) result.value = value;
  }
  // Persist the last outcome for the plugin frontend / route.
  try {
    kv.set("last_checkin", JSON.stringify({
      task_id: task.task_id || "",
      task_type: task.task_type,
      account_id: task.account_id || "",
      result,
      at: new Date().toISOString(),
    }));
  } catch (e) {
    log.warn(`kv write failed: ${e?.message || e}`);
  }
  return { ok: true, retryable: false, httpStatus: res.status, result };
}

// Optional middleware hooks (phase 3): pass-through.
export function onRequest(req) {
  log.debug(`onRequest model=${req.model || ""}`);
  return { continue: true };
}

// Plugin HTTP route: GET /p-checkin-demo/api/last-checkin
registerRoute("GET", "/p-checkin-demo/api/last-checkin", { auth: "public" }, async (request) => {
  try {
    const raw = kv.get("last_checkin");
    if (!raw) {
      return {
        status: 200,
        headers: { "content-type": "application/json" },
        body: JSON.stringify({ last_checkin: null }),
      };
    }
    return {
      status: 200,
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ last_checkin: JSON.parse(raw) }),
    };
  } catch (e) {
    return {
      status: 500,
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ error: String(e?.message || e) }),
    };
  }
});

// Register the frontend entry (served under /plugins/checkin-demo/index.html).
registerFrontend({
  navLabel: "签到",
  navKey: "checkin",
  icon: "CheckCircle",
  assetsDir: "web",
});

export const onLog = (event) => {
  log.debug(`plugin log ${event.level}: ${event.message}`);
};
