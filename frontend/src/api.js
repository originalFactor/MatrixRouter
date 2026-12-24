import { localeTag, t } from "./i18n.js";

export class ApiError extends Error {
  constructor(message, status, code) {
    super(message);
    this.name = "ApiError";
    this.status = status;
    this.code = code;
  }
}

export async function api(path, { method = "GET", body } = {}) {
  const headers = {};
  if (body !== undefined) headers["Content-Type"] = "application/json";
  let res;
  try {
    res = await fetch(path, {
      method,
      credentials: "same-origin",
      headers,
      body: body !== undefined ? JSON.stringify(body) : undefined,
    });
  } catch {
    throw new ApiError(t("api.networkError"), 0, "network_error");
  }
  const text = await res.text();
  let data = null;
  if (text) {
    try {
      data = JSON.parse(text);
    } catch {
      data = { raw: text };
    }
  }
  if (!res.ok) {
    const err = data?.error || {};
    throw new ApiError(err.message || t("api.requestFailed", { status: res.status }), res.status, err.code || "");
  }
  return data;
}

export function fmtNumber(n) {
  if (n === null || n === undefined || Number.isNaN(Number(n))) return "-";
  return Number(n).toLocaleString(localeTag());
}

// Micros are 1e-6 currency units. Show up to 4 decimals for readable billing.
export function fmtMicros(micros, currency = "USD") {
  if (micros === null || micros === undefined) return "-";
  const value = Number(micros) / 1_000_000;
  const sign = value < 0 ? "-" : "";
  const abs = Math.abs(value);
  const fixed = abs >= 1 ? abs.toFixed(4) : abs.toFixed(6);
  const trimmed = fixed.replace(/0+$/, "").replace(/\.$/, "");
  return `${sign}${trimmed} ${currency}`;
}

// Prices are stored as integer micros per 1M tokens (1 USD = 1,000,000 micros).
// Display them as a plain decimal USD amount per 1M tokens.
export function fmtUsdRateFromMicros(micros) {
  if (micros === null || micros === undefined) return "-";
  const n = Number(micros);
  if (!Number.isFinite(n)) return "-";
  const usd = n / 1_000_000;
  // Up to 6 decimals without trailing zeros; enough for per-token rates.
  const fixed = Math.abs(usd).toFixed(6);
  const trimmed = fixed.replace(/0+$/, "").replace(/\.$/, "");
  return `${usd < 0 ? "-" : ""}${trimmed === "" ? "0" : trimmed}`;
}

// Parse a plain decimal USD amount per 1M tokens into integer micros.
export function parseUsdRateToMicros(value) {
  const n = Number(value);
  if (!Number.isFinite(n) || n < 0) return 0;
  return Math.round(n * 1_000_000);
}

export function fmtTime(iso) {
  if (!iso) return "-";
  const d = new Date(iso);
  if (Number.isNaN(d.getTime())) return iso;
  return d.toLocaleString(localeTag());
}

export function fmtClock(ms) {
  const d = new Date(ms);
  return d.toLocaleTimeString(localeTag(), { hour: "2-digit", minute: "2-digit" });
}

export function parseJsonField(value, fallback = {}) {
  if (value === null || value === undefined) return fallback;
  if (typeof value === "object") return value;
  try {
    return JSON.parse(value);
  } catch {
    return value;
  }
}

export function parseJsonText(text, fallback = {}) {
  if (!text || !text.trim()) return fallback;
  try {
    return JSON.parse(text);
  } catch {
    throw new Error(t("api.invalidJson"));
  }
}

export function protocolLabel(protocol) {
  switch (protocol) {
    case "openai_chat":
    case "openai_responses":
    case "anthropic_messages":
      return t(`protocol.${protocol}`);
    default:
      return protocol || "-";
  }
}

export function statusTone(status) {
  if (["active", "succeeded", "completed", "ok", "loaded"].includes(status)) return "success";
  if (["invited", "pending", "partial", "leased", "in_progress"].includes(status)) return "warning";
  if (["failed", "disabled", "revoked", "cancelled", "error", "invalid", "frozen", "closed"].includes(status)) {
    return "destructive";
  }
  return "neutral";
}
