import { localeTag, t } from "./i18n";

export type StatusTone = "success" | "warning" | "destructive" | "neutral";

export class ApiError extends Error {
  status: number;
  code: string;

  constructor(message: string, status: number, code: string) {
    super(message);
    this.name = "ApiError";
    this.status = status;
    this.code = code;
  }
}

export interface ApiOptions {
  method?: string;
  body?: unknown;
  signal?: AbortSignal;
  timeoutMs?: number;
}

export async function api<T = unknown>(
  path: string,
  { method = "GET", body, signal, timeoutMs = 15000 }: ApiOptions = {},
): Promise<T> {
  const headers: Record<string, string> = {};
  if (body !== undefined) headers["Content-Type"] = "application/json";
  let res: Response;
  const controller = new AbortController();
  const abortFromCaller = () => controller.abort();
  let timedOut = false;
  if (signal) {
    if (signal.aborted) controller.abort();
    else signal.addEventListener("abort", abortFromCaller, { once: true });
  }
  const timer = timeoutMs > 0
    ? window.setTimeout(() => {
        timedOut = true;
        controller.abort();
      }, timeoutMs)
    : undefined;
  try {
    res = await fetch(path, {
      method,
      credentials: "same-origin",
      headers,
      signal: controller.signal,
      body: body !== undefined ? JSON.stringify(body) : undefined,
    });
  } catch (error) {
    if (signal) signal.removeEventListener("abort", abortFromCaller);
    if (timer !== undefined) window.clearTimeout(timer);
    if (error instanceof DOMException && error.name === "AbortError" && timedOut) {
      throw new ApiError(t("api.timeout"), 0, "timeout");
    }
    throw new ApiError(t("api.networkError"), 0, "network_error");
  }
  if (signal) signal.removeEventListener("abort", abortFromCaller);
  if (timer !== undefined) window.clearTimeout(timer);
  const text = await res.text();
  let data: unknown = null;
  if (text) {
    try {
      data = JSON.parse(text);
    } catch {
      data = { raw: text };
    }
  }
  if (!res.ok) {
    const err = ((data as { error?: { message?: string; code?: string } } | null)?.error) || {};
    throw new ApiError(err.message || t("api.requestFailed", { status: res.status }), res.status, err.code || "");
  }
  return data as T;
}

export async function uploadPlugin<T = unknown>(file: File): Promise<T> {
  let res: Response;
  try {
    res = await fetch("/api/plugins/install", {
      method: "POST",
      credentials: "same-origin",
      headers: { "X-Plugin-Filename": file.name },
      body: file,
    });
  } catch {
    throw new ApiError(t("api.networkError"), 0, "network_error");
  }
  const text = await res.text();
  let data: unknown = null;
  if (text) {
    try { data = JSON.parse(text); } catch { data = { raw: text }; }
  }
  if (!res.ok) {
    const err = ((data as { error?: { message?: string; code?: string } } | null)?.error) || {};
    throw new ApiError(err.message || t("api.requestFailed", { status: res.status }), res.status, err.code || "");
  }
  return data as T;
}

export function fmtNumber(n: unknown): string {
  if (n === null || n === undefined || Number.isNaN(Number(n))) return "-";
  return Number(n).toLocaleString(localeTag());
}

// Micros are 1e-6 currency units. Show up to 4 decimals for readable billing.
export function fmtMicros(micros: unknown, currency = "USD"): string {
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
export function fmtUsdRateFromMicros(micros: unknown): string {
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
export function parseUsdRateToMicros(value: unknown): number {
  const n = Number(value);
  if (!Number.isFinite(n) || n < 0) return 0;
  return Math.round(n * 1_000_000);
}

export function fmtTime(iso: string | null | undefined): string {
  if (!iso) return "-";
  const d = new Date(iso);
  if (Number.isNaN(d.getTime())) return iso;
  return d.toLocaleString(localeTag());
}

export function fmtClock(ms: number): string {
  const d = new Date(ms);
  return d.toLocaleTimeString(localeTag(), { hour: "2-digit", minute: "2-digit" });
}

export function parseJsonField(value: unknown, fallback: unknown = {}): unknown {
  if (value === null || value === undefined) return fallback;
  if (typeof value === "object") return value;
  try {
    return JSON.parse(String(value));
  } catch {
    return value;
  }
}

export function parseJsonText(text: string, fallback: unknown = {}): unknown {
  if (!text || !text.trim()) return fallback;
  try {
    return JSON.parse(text);
  } catch {
    throw new Error(t("api.invalidJson"));
  }
}

export function protocolLabel(protocol: string | null | undefined): string {
  switch (protocol) {
    case "chat":
    case "openai_chat":
      return t("protocol.openai_chat");
    case "responses":
    case "openai_responses":
      return t("protocol.openai_responses");
    case "messages":
    case "anthropic_messages":
      return t("protocol.anthropic_messages");
    default:
      return protocol || "-";
  }
}

export function statusTone(status: string | null | undefined): StatusTone {
  if (["active", "succeeded", "completed", "ok", "loaded"].includes(status || "")) return "success";
  if (["invited", "pending", "partial", "leased", "in_progress"].includes(status || "")) return "warning";
  if (
    ["failed", "disabled", "revoked", "cancelled", "error", "invalid", "frozen", "closed"].includes(status || "")
  ) {
    return "destructive";
  }
  return "neutral";
}
