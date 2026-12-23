// MatrixRouter QuickJS custom provider example (phase 4).
//
// Mode A (reuse built-in protocol): protocol id "demo-chat" wraps openai_chat
// with an endpoint template and a request transform.
// Mode B (custom protocol): protocol id "demo-custom" provides buildRequest
// and parseResponse; the host handles transport, retries and billing.
import { defineProvider, log } from "matrixrouter";

defineProvider({
  id: "demo-chat",
  displayName: "Demo Chat (mode A)",
  protocol: "openai_chat",
  endpointTemplate: "{{base_url}}/custom/chat",
  models: ["demo-model"],
  async transform(irRequest, ctx) {
    return {
      headers: { "x-demo-provider": "mode-a" },
      // body omitted: default IR-encoded request body is used
    };
  },
});

defineProvider({
  id: "demo-custom",
  displayName: "Demo Custom (mode B)",
  customProtocol: true,
  protocol: "demo-custom",
  models: ["demo-custom-model"],
  async buildRequest(irRequest, ctx) {
    const headers = { "content-type": "application/json" };
    if (ctx.provider && ctx.provider.endpoint) {
      headers["x-demo-endpoint"] = "1";
    }
    const body = JSON.stringify({ model: irRequest.model || "demo-custom-model", input: "hi" });
    return {
      url: `${ctx.baseUrl || ""}/custom/proto`,
      method: "POST",
      headers,
      body_base64: base64Encode(body),
    };
  },
  async parseResponse(response, ctx) {
    log.info("parseResponse status " + response.status);
    let parsed = {};
    try {
      parsed = JSON.parse(decodeBase64(response.body_base64));
    } catch (e) {
      parsed = {};
    }
    const text = parsed.text || "";
    const usage = parsed.usage || {};
    const events = [];
    let seq = 1;
    events.push({ type: "ResponseStarted", sequence: seq++, response_id: ctx.requestId || "resp", model: ctx.model || "" });
    events.push({ type: "TextDelta", sequence: seq++, delta: text });
    events.push({
      type: "ResponseCompleted",
      sequence: seq++,
      stop_reason: "end_turn",
      usage: {
        prompt_tokens: usage.prompt_tokens || 0,
        completion_tokens: usage.completion_tokens || 0,
      },
    });
    return events;
  },
});

export function onRequest(req) {
  return {};
}

// Minimal base64 helpers for the custom protocol example (no std lib in QuickJS).
function base64Encode(str) {
  const chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  let out = "";
  let i = 0;
  while (i < str.length) {
    const c1 = str.charCodeAt(i++);
    const c2 = i < str.length ? str.charCodeAt(i++) : NaN;
    const c3 = i < str.length ? str.charCodeAt(i++) : NaN;
    const e1 = c1 >> 2;
    const e2 = ((c1 & 3) << 4) | (isNaN(c2) ? 0 : c2 >> 4);
    const e3 = isNaN(c2) ? 64 : ((c2 & 15) << 2) | (isNaN(c3) ? 0 : c3 >> 6);
    const e4 = isNaN(c3) ? 64 : c3 & 63;
    out += chars.charAt(e1) + chars.charAt(e2) + (e3 === 64 ? "=" : chars.charAt(e3)) + (e4 === 64 ? "=" : chars.charAt(e4));
  }
  return out;
}

function decodeBase64(b64) {
  const chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const clean = String(b64 || "").replace(/[^A-Za-z0-9+/=]/g, "");
  let out = "";
  for (let i = 0; i < clean.length; i += 4) {
    const c1 = chars.indexOf(clean.charAt(i));
    const c2 = chars.indexOf(clean.charAt(i + 1));
    const c3 = clean.charAt(i + 2) === "=" ? -1 : chars.indexOf(clean.charAt(i + 2));
    const c4 = clean.charAt(i + 3) === "=" ? -1 : chars.indexOf(clean.charAt(i + 3));
    if (c1 < 0 || c2 < 0) break;
    out += String.fromCharCode((c1 << 2) | (c2 >> 4));
    if (c3 >= 0) out += String.fromCharCode(((c2 & 15) << 4) | (c3 >> 2));
    if (c4 >= 0) out += String.fromCharCode(((c3 & 3) << 6) | c4);
  }
  return out;
}
