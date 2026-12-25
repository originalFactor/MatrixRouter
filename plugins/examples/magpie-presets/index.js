// Example copy of the built-in Magpie preset adapter.
// Keep this file intentionally small and replace the preset branches with a
// trusted site's API flow when authoring a custom provider task plugin.
import { fetch, log } from "matrixrouter";

function value(v) { return typeof v === "string" ? v.trim() : ""; }
function numeric(v) { const n = Number(v); return Number.isFinite(n) ? n : null; }
function root(v) { return value(v).replace(/[?#].*$/, "").replace(/\/v1\/?$/i, "").replace(/\/+$/, ""); }

export async function onPluginTask(task) {
  const preset = value(task.credentials?.preset).toLowerCase();
  const base = root(task.request?.template_base_url);
  if (!base || !["generic", "http"].includes(preset))
    return { ok: false, retryable: false, error: "example plugin supports only the generic preset" };
  const url = value(task.request?.url) || base;
  const response = await fetch(url, {
    method: value(task.request?.method) || (task.task_type === "checkin" ? "POST" : "GET"),
    headers: { accept: "application/json" },
    timeoutMs: 15000,
  });
  let body = null;
  try { body = await response.json(); } catch {}
  if (!response.ok) return { ok: false, retryable: response.status >= 500 || response.status === 429, httpStatus: response.status, error: `HTTP ${response.status}` };
  if (task.task_type === "balance") {
    const amount = numeric(body?.balance ?? body?.data?.balance ?? body?.value);
    if (amount === null) return { ok: false, retryable: false, error: "balance field is missing" };
    return { ok: true, result: { balance_micros: Math.round(amount * 1000000) } };
  }
  log.info(`example check-in completed for ${task.account_id}`);
  return { ok: true, result: { checked_in: true, http_status: response.status } };
}
