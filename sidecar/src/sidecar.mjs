// MatrixRouter sidecar: polls the gateway's loopback task API, executes
// provider check-in / balance queries, and reports results idempotently.
import fs from "node:fs";
import path from "node:path";
import os from "node:os";

export const SIDECAR_VERSION = "0.1.0";
const STATE_VERSION = 1;
const RESULT_ACK_STATUSES = new Set([200, 201, 202]);

export class SidecarError extends Error {
  constructor(message, code = "sidecar_error", fatal = false) {
    super(message);
    this.name = "SidecarError";
    this.code = code;
    this.fatal = fatal;
  }
}

function majorOf(version) {
  const m = /^(\d+)\./.exec(String(version || ""));
  return m ? Number(m[1]) : null;
}

export function extractPath(value, expr) {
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

function emptyState() {
  return { version: STATE_VERSION, pendingResults: {}, executed: {} };
}

function normalizeState(raw) {
  const state = emptyState();
  if (!raw || typeof raw !== "object") return state;
  if (raw.pendingResults && typeof raw.pendingResults === "object") {
    for (const [taskId, item] of Object.entries(raw.pendingResults)) {
      if (item && typeof item === "object" && item.payload && typeof item.payload === "object") {
        state.pendingResults[taskId] = item;
      }
    }
  }
  if (raw.executed && typeof raw.executed === "object") {
    for (const [key, value] of Object.entries(raw.executed)) {
      if (value && typeof value === "object") state.executed[key] = value;
    }
  }
  return state;
}

export class Sidecar {
  constructor(opts = {}) {
    this.gatewayUrl = String(opts.gatewayUrl || "http://127.0.0.1:8080").replace(/\/+$/, "");
    this.token = opts.token || "";
    this.statePath = opts.statePath || path.join("data", "sidecar-state.json");
    this.workerId = opts.workerId || `${os.hostname()}-${process.pid}`;
    this.pollMs = opts.pollMs ?? 1000;
    this.leaseSeconds = opts.leaseSeconds ?? 60;
    this.maxQueue = opts.maxQueue ?? 256;
    this.maxExecuted = opts.maxExecuted ?? 2000;
    this.taskTimeoutMs = opts.taskTimeoutMs ?? 20000;
    this.log = opts.log || ((...args) => console.log(new Date().toISOString(), ...args));
    this.fetchImpl = opts.fetchImpl || fetch;
    this.state = this.loadState();
    this.stopped = false;
    this.fatalError = null;
  }

  loadState() {
    try {
      const text = fs.readFileSync(this.statePath, "utf8");
      return normalizeState(JSON.parse(text));
    } catch {
      return emptyState();
    }
  }

  saveState() {
    const dir = path.dirname(this.statePath);
    fs.mkdirSync(dir, { recursive: true });
    const tmp = `${this.statePath}.tmp-${process.pid}-${Date.now()}`;
    fs.writeFileSync(tmp, JSON.stringify(this.state, null, 2), "utf8");
    fs.renameSync(tmp, this.statePath);
  }

  pendingCount() {
    return Object.keys(this.state.pendingResults).length;
  }

  pruneExecuted() {
    const keys = Object.keys(this.state.executed);
    for (let i = 0; i < keys.length - this.maxExecuted; i++) {
      delete this.state.executed[keys[i]];
    }
  }

  async gatewayRequest(method, pathname, body) {
    const headers = { "x-sidecar-token": this.token };
    if (body !== undefined) headers["content-type"] = "application/json";
    return this.fetchImpl(`${this.gatewayUrl}${pathname}`, {
      method,
      headers,
      body: body === undefined ? undefined : JSON.stringify(body),
      signal: AbortSignal.timeout(15000),
    });
  }

  async readJsonSafe(res) {
    try {
      const text = await res.text();
      return text ? JSON.parse(text) : {};
    } catch {
      return {};
    }
  }

  async classifyGatewayError(res, context) {
    const body = await this.readJsonSafe(res);
    const code = body?.error?.code || `http_${res.status}`;
    if (res.status === 401 || res.status === 403) {
      return new SidecarError(
        `${context}: gateway rejected sidecar credentials (${res.status} ${code})`,
        "unauthorized",
        true,
      );
    }
    if (res.status === 404 && code === "not_found") {
      return new SidecarError(`${context}: sidecar API disabled on gateway`, "disabled", true);
    }
    return new SidecarError(`${context}: gateway returned ${res.status} (${code})`, "gateway_error", false);
  }

  // Flush queued results. Returns true when the queue is empty, false when the
  // gateway is unavailable (caller must stop claiming new tasks).
  async flushPending() {
    const entries = Object.entries(this.state.pendingResults);
    for (const [taskId, item] of entries) {
      let res;
      try {
        res = await this.gatewayRequest(
          "POST",
          `/internal/sidecar/tasks/${encodeURIComponent(taskId)}/result`,
          item.payload,
        );
      } catch (err) {
        return false;
      }
      if (RESULT_ACK_STATUSES.has(res.status)) {
        delete this.state.pendingResults[taskId];
        this.saveState();
        continue;
      }
      if (res.status === 404) {
        const body = await this.readJsonSafe(res);
        const code = body?.error?.code;
        if (code === "task_not_found") {
          // Task expired/cancelled or idempotency mismatch: drop the result to
          // keep the local queue bounded.
          this.log(`dropping result for unknown task ${taskId}: ${code}`);
          delete this.state.pendingResults[taskId];
          this.saveState();
          continue;
        }
        throw await this.classifyGatewayError(res, "result flush");
      }
      if (res.status === 401 || res.status === 403) {
        throw await this.classifyGatewayError(res, "result flush");
      }
      return false;
    }
    return true;
  }

  async executeUpstream(task) {
    const req = task.request && typeof task.request === "object" ? task.request : {};
    const url = req.url;
    if (typeof url !== "string" || !/^https?:\/\//i.test(url)) {
      return { ok: false, retryable: false, http_status: 0, error: "task request url is invalid" };
    }
    const method = String(req.method || (task.task_type === "checkin" ? "POST" : "GET")).toUpperCase();
    const headers = {};
    if (req.headers && typeof req.headers === "object") {
      for (const [k, v] of Object.entries(req.headers)) {
        if (typeof v === "string") headers[k] = v;
      }
    }
    const hasHeader = (name) => Object.keys(headers).some((k) => k.toLowerCase() === name);
    const authStyle = task.auth_style || req.auth_style || "bearer";
    if (authStyle === "x-api-key") headers["x-api-key"] = task.secret;
    else headers["authorization"] = `Bearer ${task.secret}`;
    if (!hasHeader("idempotency-key")) headers["Idempotency-Key"] = task.idempotency_key;

    let body;
    if (req.body !== undefined && req.body !== null && method !== "GET" && method !== "HEAD") {
      if (typeof req.body === "string") {
        body = req.body;
        if (!hasHeader("content-type")) headers["content-type"] = "application/json";
      } else {
        body = JSON.stringify(req.body);
        if (!hasHeader("content-type")) headers["content-type"] = "application/json";
      }
    }

    let res;
    try {
      res = await this.fetchImpl(url, {
        method,
        headers,
        body,
        signal: AbortSignal.timeout(this.taskTimeoutMs),
      });
    } catch (err) {
      return {
        ok: false,
        retryable: true,
        http_status: 0,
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
        http_status: res.status,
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
    return { ok: true, retryable: false, http_status: res.status, result };
  }

  async executeTask(task) {
    const idem = task.idempotency_key;
    let outcome = this.state.executed[idem];
    if (!outcome) {
      outcome = await this.executeUpstream(task);
      // Cache successes and non-retryable failures so a lease-expiry replay
      // after restart does not repeat provider side effects. Retryable failures
      // are intentionally left uncached.
      if (outcome.ok || !outcome.retryable) {
        this.state.executed[idem] = outcome;
        this.pruneExecuted();
      }
      this.saveState();
    }
    const payload = {
      idempotency_key: idem,
      ok: Boolean(outcome.ok),
      retryable: Boolean(outcome.retryable),
      http_status: Number(outcome.http_status || 0),
      result: outcome.result && typeof outcome.result === "object" ? outcome.result : {},
      error: outcome.error ? String(outcome.error) : "",
    };
    this.state.pendingResults[task.task_id] = {
      taskId: task.task_id,
      payload,
      createdAt: new Date().toISOString(),
    };
    if (this.pendingCount() > this.maxQueue) {
      // Defensive cap: should be unreachable because claiming stops when the
      // queue is full. Drop the oldest pending item instead of growing forever.
      const oldest = Object.keys(this.state.pendingResults)[0];
      this.log(`local result queue exceeded ${this.maxQueue}; dropping oldest ${oldest}`);
      delete this.state.pendingResults[oldest];
    }
    this.saveState();
    return payload;
  }

  async runOnce() {
    let flushed = await this.flushPending();
    if (!flushed) {
      return { claimed: false, pending: this.pendingCount(), degraded: true };
    }
    if (this.pendingCount() >= this.maxQueue) {
      return { claimed: false, pending: this.pendingCount(), queueFull: true };
    }

    let hb;
    try {
      hb = await this.gatewayRequest("POST", "/internal/sidecar/heartbeat", {
        version: SIDECAR_VERSION,
        queued_tasks: this.pendingCount(),
      });
    } catch (err) {
      return { claimed: false, pending: this.pendingCount(), degraded: true };
    }
    if (hb.status !== 200) {
      throw await this.classifyGatewayError(hb, "heartbeat");
    }
    const hbBody = await this.readJsonSafe(hb);
    const serverMajor = majorOf(hbBody.server_version);
    const ownMajor = majorOf(SIDECAR_VERSION);
    if (serverMajor !== null && ownMajor !== null && serverMajor !== ownMajor) {
      throw new SidecarError(
        `gateway version ${hbBody.server_version} is incompatible with sidecar ${SIDECAR_VERSION}`,
        "version_mismatch",
        true,
      );
    }

    let claim;
    try {
      claim = await this.gatewayRequest("POST", "/internal/sidecar/tasks/claim", {
        worker_id: this.workerId,
        lease_seconds: this.leaseSeconds,
      });
    } catch (err) {
      return { claimed: false, pending: this.pendingCount(), degraded: true };
    }
    if (claim.status === 204) {
      return { claimed: false, pending: this.pendingCount() };
    }
    if (claim.status !== 200) {
      throw await this.classifyGatewayError(claim, "claim");
    }
    const task = await this.readJsonSafe(claim);
    if (!task.task_id || !task.idempotency_key) {
      throw new SidecarError("claim response missing task_id/idempotency_key", "bad_claim", false);
    }
    let payload;
    try {
      payload = await this.executeTask(task);
    } catch (err) {
      this.log(`task ${task.task_id} execution error: ${err?.message || err}`);
      return { claimed: true, taskId: task.task_id, pending: this.pendingCount(), degraded: true };
    }
    flushed = await this.flushPending();
    return {
      claimed: true,
      taskId: task.task_id,
      ok: payload.ok,
      pending: this.pendingCount(),
      flushed,
    };
  }

  stop() {
    this.stopped = true;
  }

  async run({ once = false } = {}) {
    do {
      try {
        const result = await this.runOnce();
        if (once) return result;
      } catch (err) {
        if (err instanceof SidecarError && err.fatal) {
          this.fatalError = err;
          this.stopped = true;
          this.log(`fatal: ${err.message}`);
          return null;
        }
        this.log(`cycle error: ${err?.message || err}`);
        if (once) throw err;
      }
      if (once) return null;
      if (!this.stopped) await new Promise((r) => setTimeout(r, this.pollMs));
    } while (!this.stopped);
    return null;
  }
}
