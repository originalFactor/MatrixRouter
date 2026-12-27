var __defProp = Object.defineProperty;
var __defNormalProp = (obj, key, value) => key in obj ? __defProp(obj, key, { enumerable: true, configurable: true, writable: true, value }) : obj[key] = value;
var __publicField = (obj, key, value) => __defNormalProp(obj, typeof key !== "symbol" ? key + "" : key, value);

// node_modules/wafer-ts/dist/index.js
function parseCharset(contentType) {
  if (!contentType) return null;
  const value = /charset\s*=\s*"?([^";\s]+)"?/i.exec(contentType)?.[1]?.trim();
  return value ? value : null;
}
function decodeBytes(bytes, contentType) {
  const charset = parseCharset(contentType);
  if (charset) try {
    return new TextDecoder(charset, { fatal: false }).decode(bytes);
  } catch {
  }
  return new TextDecoder("utf-8", { fatal: false }).decode(bytes);
}
function joinChunks(chunks, total) {
  const joined = new Uint8Array(total);
  let offset = 0;
  for (const chunk of chunks) {
    joined.set(chunk, offset);
    offset += chunk.byteLength;
  }
  return joined;
}
async function readBodyPrefix(response, maxBytes) {
  const clone = response.clone();
  const contentType = clone.headers.get("content-type");
  const stream = clone.body;
  if (!stream) {
    let full;
    try {
      full = await clone.text();
    } catch {
      full = "";
    }
    if (full.length > maxBytes) return {
      text: full.slice(0, maxBytes),
      truncated: true
    };
    return {
      text: full,
      truncated: false
    };
  }
  const reader = stream.getReader();
  const chunks = [];
  let total = 0;
  let truncated = false;
  let done = false;
  try {
    while (total < maxBytes) {
      const step = await reader.read();
      if (step.done) {
        done = true;
        break;
      }
      const value = step.value;
      if (!value || value.byteLength === 0) continue;
      const remaining = maxBytes - total;
      if (value.byteLength > remaining) {
        chunks.push(value.subarray(0, remaining));
        total += remaining;
        truncated = true;
        break;
      }
      chunks.push(value);
      total += value.byteLength;
    }
    if (!truncated && !done && total >= maxBytes) try {
      const probe = await reader.read();
      if (!probe.done && probe.value && probe.value.byteLength > 0) truncated = true;
    } catch {
      truncated = true;
    }
  } finally {
    try {
      reader.cancel().catch(() => {
      });
    } catch {
    }
    try {
      reader.releaseLock();
    } catch {
    }
  }
  return {
    text: decodeBytes(joinChunks(chunks, total), contentType),
    truncated
  };
}
function emptyPrefix() {
  return {
    text: "",
    truncated: false
  };
}
var RAW_TEXT_TAGS = /* @__PURE__ */ new Set([
  "script",
  "style",
  "textarea",
  "title",
  "xmp",
  "noembed",
  "noframes"
]);
var JS_TYPES = {
  "application/ecmascript": true,
  "application/javascript": true,
  "application/x-ecmascript": true,
  "application/x-javascript": true,
  "text/ecmascript": true,
  "text/javascript": true,
  "text/jscript": true,
  "text/livescript": true,
  "text/x-ecmascript": true,
  "text/x-javascript": true,
  module: true
};
function isJavaScriptType(type) {
  if (type === void 0) return true;
  const normalized = type.split(";")[0]?.trim().toLowerCase() ?? "";
  if (!normalized) return true;
  if (JS_TYPES[normalized] === true) return true;
  return /^text\/javascript1\.[0-5]$/.test(normalized);
}
function parseTagAttributes(source) {
  const attrs = /* @__PURE__ */ new Map();
  const length = source.length;
  let i = 0;
  while (i < length) {
    while (i < length && /[\s/]/.test(source.charAt(i))) i += 1;
    if (i >= length) break;
    const nameStart = i;
    while (i < length && !/[\s=/>]/.test(source.charAt(i))) i += 1;
    const name = source.slice(nameStart, i).toLowerCase();
    if (!name) {
      i += 1;
      continue;
    }
    while (i < length && /\s/.test(source.charAt(i))) i += 1;
    let value = "";
    if (source.charAt(i) === "=") {
      i += 1;
      while (i < length && /\s/.test(source.charAt(i))) i += 1;
      const quote = source.charAt(i);
      if (quote === '"' || quote === "'") {
        i += 1;
        const valueStart = i;
        while (i < length && source.charAt(i) !== quote) i += 1;
        value = source.slice(valueStart, i);
        if (i < length) i += 1;
      } else {
        const valueStart = i;
        while (i < length && !/[\s>]/.test(source.charAt(i))) i += 1;
        value = source.slice(valueStart, i);
      }
    }
    if (!attrs.has(name)) attrs.set(name, value);
  }
  return attrs;
}
function findClosingTag(body, name, from) {
  const pattern = new RegExp(`</${name}\\s*>`, "ig");
  pattern.lastIndex = from;
  const match = pattern.exec(body);
  if (!match) return null;
  return {
    start: match.index,
    end: match.index + match[0].length
  };
}
function scanHtml(body) {
  const tags = [];
  const scripts = [];
  const titles = [];
  const length = body.length;
  let i = 0;
  while (i < length) {
    const lt = body.indexOf("<", i);
    if (lt < 0) break;
    if (body.startsWith("<!--", lt)) {
      const commentEnd = body.indexOf("-->", lt + 4);
      i = commentEnd < 0 ? length : commentEnd + 3;
      continue;
    }
    const next = body.charAt(lt + 1);
    if (next === "!" || next === "?") {
      const declEnd = body.indexOf(">", lt + 2);
      i = declEnd < 0 ? length : declEnd + 1;
      continue;
    }
    if (next === "/") {
      const endTagEnd = body.indexOf(">", lt + 2);
      i = endTagEnd < 0 ? length : endTagEnd + 1;
      continue;
    }
    if (!/[A-Za-z]/.test(next)) {
      i = lt + 1;
      continue;
    }
    let j = lt + 1;
    while (j < length && !/[\s/>]/.test(body.charAt(j))) j += 1;
    const name = body.slice(lt + 1, j).toLowerCase();
    let quote = "";
    let end = j;
    for (; end < length; end += 1) {
      const ch = body.charAt(end);
      if (quote) {
        if (ch === quote) quote = "";
      } else if (ch === '"' || ch === "'") quote = ch;
      else if (ch === ">") break;
    }
    const attrs = parseTagAttributes(body.slice(j, end));
    const tag = {
      name,
      attrs
    };
    tags.push(tag);
    const tagEnd = end < length ? end + 1 : length;
    if (RAW_TEXT_TAGS.has(name)) {
      const closing = findClosingTag(body, name, tagEnd);
      const contentEnd = closing ? closing.start : length;
      const content = body.slice(tagEnd, contentEnd);
      if (name === "script") scripts.push({
        name,
        attrs,
        code: content
      });
      else if (name === "title") titles.push({
        attrs,
        text: content
      });
      i = closing ? closing.end : length;
    } else i = tagEnd;
  }
  return {
    tags,
    scripts,
    titles
  };
}
function inlineJavaScript(scanned) {
  const parts = [];
  for (const script of scanned.scripts) {
    if (script.attrs.has("src")) continue;
    if (!isJavaScriptType(script.attrs.get("type"))) continue;
    parts.push(script.code);
  }
  return parts.join("\n");
}
var ACW_SHUFFLE = [
  15,
  35,
  29,
  24,
  33,
  16,
  1,
  38,
  10,
  9,
  19,
  31,
  40,
  27,
  22,
  23,
  25,
  13,
  6,
  11,
  39,
  18,
  20,
  8,
  14,
  21,
  32,
  26,
  2,
  30,
  7,
  4,
  17,
  5,
  3,
  28,
  34,
  37,
  12,
  36
];
var ACW_KEY = "3000176000856006061501533003690027800375";
var ACW_ARG1_RE = /var\s+arg1\s*=\s*(?:'([0-9A-Fa-f]{40,})'|"([0-9A-Fa-f]{40,})"|([0-9A-Fa-f]{40,})(?![0-9A-Fa-f]))/;
function extractArg1(body) {
  const match = ACW_ARG1_RE.exec(body);
  if (!match) return null;
  return match[1] ?? match[2] ?? match[3] ?? null;
}
function solveAcwScV2(input) {
  const arg1 = /^[0-9A-Fa-f]+$/.test(input) ? input : extractArg1(input);
  if (!arg1 || !/^[0-9A-Fa-f]+$/.test(arg1)) return null;
  if (arg1.length < ACW_SHUFFLE.length) return null;
  let shuffled = "";
  for (const index of ACW_SHUFFLE) shuffled += arg1.charAt(index - 1);
  let result = "";
  const limit = Math.min(shuffled.length, 40);
  for (let i = 0; i < limit; i += 2) {
    const left = Number.parseInt(shuffled.slice(i, i + 2), 16);
    const right = Number.parseInt(ACW_KEY.slice(i, i + 2), 16);
    result += (left ^ right).toString(16).padStart(2, "0");
  }
  return result;
}
function isAcwChallenge(body) {
  const scripts = inlineJavaScript(scanHtml(body));
  if (!scripts.includes("acw_sc__v2")) return false;
  return extractArg1(scripts) !== null;
}
function solveAcwChallenge(body) {
  const arg1 = extractArg1(inlineJavaScript(scanHtml(body)));
  if (!arg1) return null;
  return solveAcwScV2(arg1);
}
function createAcwSolver() {
  return {
    id: "acw-sc-v2",
    challenges: ["acw"],
    async solve(context) {
      const value = solveAcwChallenge(context.response.body);
      if (!value) return {
        status: "unsolved",
        reason: "Could not extract arg1 from the ACW challenge"
      };
      return {
        status: "solved",
        cookies: [{
          setCookie: `acw_sc__v2=${value}; Path=/`,
          url: context.url
        }]
      };
    }
  };
}
var acwDetector = {
  name: "acw",
  detect(input) {
    return isAcwChallenge(input.body) ? "acw" : null;
  }
};
var PUNISH_PATH = "/_____tmd_____/punish";
var TMD_MARK = "_____tmd_____";
var TMD_HOSTS = [
  "alibaba.com",
  "aliexpress.com",
  "aliexpress.us",
  "taobao.com",
  "tmall.com",
  "1688.com"
];
var NAVIGATION_PUNISH_RE = /(?:window\s*\.\s*)?location(?:\s*\.\s*(?:href|replace|assign))?\s*(?:=|\()\s*['"`][^'"`]*\/_____tmd_____\/punish/;
var WINDOW_OPEN_PUNISH_RE = /(?:window\s*\.\s*)?open\s*\(\s*['"`][^'"`]*\/_____tmd_____\/punish/;
function isTmdHost(url) {
  let hostname;
  try {
    hostname = new URL(url).hostname.toLowerCase();
  } catch {
    return false;
  }
  if (hostname.endsWith(".")) hostname = hostname.slice(0, -1);
  return TMD_HOSTS.some((base) => hostname === base || hostname.endsWith(`.${base}`));
}
function containsPunish(value) {
  return typeof value === "string" && value.includes(PUNISH_PATH);
}
function hasStructuralPunishTarget(input) {
  const scanned = scanHtml(input.body);
  for (const title of scanned.titles) if (title.text.trim() === "Captcha Interception") return true;
  for (const tag of scanned.tags) if (tag.name === "meta") {
    if ((tag.attrs.get("http-equiv") ?? "").trim().toLowerCase() === "refresh" && containsPunish(tag.attrs.get("content"))) return true;
  } else if (tag.name === "iframe" || tag.name === "frame" || tag.name === "embed") {
    if (containsPunish(tag.attrs.get("src"))) return true;
  } else if (tag.name === "object") {
    if (containsPunish(tag.attrs.get("data"))) return true;
  } else if (tag.name === "script") {
    if (!isJavaScriptType(tag.attrs.get("type"))) continue;
    if (containsPunish(tag.attrs.get("src")) || containsPunish(tag.attrs.get("data"))) return true;
  }
  for (const script of scanned.scripts) {
    if (script.attrs.has("src")) continue;
    if (!isJavaScriptType(script.attrs.get("type"))) continue;
    if (NAVIGATION_PUNISH_RE.test(script.code)) return true;
    if (WINDOW_OPEN_PUNISH_RE.test(script.code)) return true;
  }
  return false;
}
var baxiaDetector = {
  name: "baxia",
  detect(input) {
    if ((input.status === 200 || input.status === 403 || input.status === 429 || input.status === 503) && input.body.includes("RGV587")) return "baxia";
    if (input.status !== 200) return null;
    if (!(input.body.includes(PUNISH_PATH) || input.body.includes(TMD_MARK) || input.body.includes("x5sec"))) return null;
    const bxpunish = input.headers.get("bxpunish")?.trim() === "1";
    if (isTmdHost(input.url) || bxpunish) return "baxia";
    return hasStructuralPunishTarget(input) ? "baxia" : null;
  }
};
var CF_PLATFORM_RE = /challenge-platform(?!\/scripts\/jsd\/)/i;
function hasChallengeFormElement(body) {
  const scanned = scanHtml(body);
  for (const tag of scanned.tags) {
    const id = tag.attrs.get("id");
    if (id !== void 0 && id.trim().toLowerCase() === "challenge-form") return true;
  }
  return false;
}
function hasCloudflareChallengeBody(body) {
  const lower = body.toLowerCase();
  if (lower.includes("just a moment")) return true;
  if (body.includes("cf-chl")) return true;
  if (body.includes("window._cf_chl_opt")) return true;
  if (body.includes("_cf_chl_ctx")) return true;
  if (hasChallengeFormElement(body)) return true;
  if (lower.includes("challenges.cloudflare.com/turnstile") || lower.includes("cf-turnstile")) return true;
  if (CF_PLATFORM_RE.test(body)) return true;
  return false;
}
var cloudflareDetector = {
  name: "cloudflare",
  detect(input) {
    const mitigated = input.headers.get("cf-mitigated");
    if (mitigated && mitigated.toLowerCase().includes("challenge")) return "cloudflare";
    if (input.status !== 403 && input.status !== 429 && input.status !== 503) return null;
    return hasCloudflareChallengeBody(input.body) ? "cloudflare" : null;
  }
};
var builtinDetectors = [
  acwDetector,
  baxiaDetector,
  cloudflareDetector
];
function detectChallenge(input, detectors = builtinDetectors) {
  for (const detector of detectors) {
    const challenge = detector.detect(input);
    if (typeof challenge === "string" && challenge.trim().length > 0) return challenge;
  }
  return null;
}
async function inspectResponse(response, requestUrl, options = {}) {
  const effectiveUrl = response.url || requestUrl;
  const detectBytes = options.detectBytes ?? 131072;
  const detectors = options.detectors ?? builtinDetectors;
  const prefix = (options.method ?? "GET").toUpperCase() === "HEAD" || response.status === 204 || response.status === 304 ? emptyPrefix() : await readBodyPrefix(response, detectBytes);
  const input = {
    url: effectiveUrl,
    status: response.status,
    headers: response.headers,
    body: prefix.text,
    truncated: prefix.truncated
  };
  return {
    input,
    challenge: detectChallenge(input, detectors)
  };
}
var WaferError = class extends Error {
  constructor(message, options) {
    super(message, options && options.cause !== void 0 ? { cause: options.cause } : void 0);
    /** Machine-readable error code. */
    __publicField(this, "code");
    this.name = "WaferError";
    this.code = options?.code ?? "ERR_WAFER";
  }
};
var BackendUnavailableError = class extends WaferError {
  constructor(message, options) {
    super(message, {
      code: "ERR_BACKEND_UNAVAILABLE",
      ...options && options.cause !== void 0 ? { cause: options.cause } : {}
    });
    this.name = "BackendUnavailableError";
  }
};
var BrowserSolverUnavailableError = class extends WaferError {
  constructor(message, options) {
    super(message, {
      code: "ERR_BROWSER_SOLVER_UNAVAILABLE",
      ...options && options.cause !== void 0 ? { cause: options.cause } : {}
    });
    this.name = "BrowserSolverUnavailableError";
  }
};
var WaferTimeoutError = class extends WaferError {
  constructor(message = "Transport request timed out", options) {
    super(message, {
      code: "ERR_TIMEOUT",
      ...options && options.cause !== void 0 ? { cause: options.cause } : {}
    });
    this.name = "WaferTimeoutError";
  }
};
var ChallengeSolveError = class extends WaferError {
  constructor(message, options) {
    super(message, {
      code: options.code,
      ...options.cause !== void 0 ? { cause: options.cause } : {}
    });
    /** Challenge type that could not be solved. */
    __publicField(this, "challenge");
    /** URL of the challenged request. */
    __publicField(this, "url");
    /** Solver id that ran, or null when no solver was registered. */
    __publicField(this, "solverId");
    /** Whether clearing the challenge requires a browser solver. */
    __publicField(this, "requiresBrowser");
    /** Response that triggered or remained after solving, when available. */
    __publicField(this, "response");
    this.name = "ChallengeSolveError";
    this.challenge = options.challenge;
    this.url = options.url;
    this.solverId = options.solverId ?? null;
    this.requiresBrowser = options.requiresBrowser ?? false;
    this.response = options.response ?? null;
  }
};
function isRecord(value) {
  return typeof value === "object" && value !== null;
}
function isHeadersLike(value) {
  return typeof value === "object" && value !== null && "forEach" in value && typeof value.forEach === "function";
}
function normalizeHeadersInit(init) {
  if (!init) return [];
  if (Array.isArray(init)) {
    const out2 = [];
    for (const entry of init) {
      if (!Array.isArray(entry) || entry.length < 2) continue;
      const name = entry[0];
      const value = entry[1];
      if (typeof name === "string" && typeof value === "string") out2.push([name, value]);
    }
    return out2;
  }
  if (isHeadersLike(init)) {
    const out2 = [];
    init.forEach((value, key) => {
      out2.push([key, value]);
    });
    return out2;
  }
  const out = [];
  if (typeof init === "object" && init !== null) {
    for (const [key, value] of Object.entries(init)) if (typeof value === "string") out.push([key, value]);
  }
  return out;
}
function mergeHeaders(defaults, overrides) {
  const out = defaults.map(([name, value]) => [name, value]);
  for (const [name, value] of overrides) {
    const lowered = name.toLowerCase();
    const index = out.findIndex(([existing]) => existing.toLowerCase() === lowered);
    if (index >= 0) out[index] = [name, value];
    else out.push([name, value]);
  }
  return out;
}
function getHeaderFromList(headers, name) {
  const lowered = name.toLowerCase();
  for (const [key, value] of headers) if (key.toLowerCase() === lowered) return value;
  return null;
}
function setHeaderInList(headers, name, value) {
  const lowered = name.toLowerCase();
  let found = false;
  for (let i = 0; i < headers.length; i += 1) {
    const entry = headers[i];
    if (!entry) continue;
    if (entry[0].toLowerCase() === lowered) if (!found) {
      entry[1] = value;
      found = true;
    } else {
      headers.splice(i, 1);
      i -= 1;
    }
  }
  if (!found) headers.push([name, value]);
}
function parseCookiePairs(header) {
  const pairs = [];
  for (const segment of header.split(";")) {
    const trimmed = segment.trim();
    if (!trimmed) continue;
    const equals = trimmed.indexOf("=");
    if (equals <= 0) continue;
    const name = trimmed.slice(0, equals).trim();
    const value = trimmed.slice(equals + 1).trim();
    if (!name) continue;
    pairs.push([name, value]);
  }
  return pairs;
}
function buildRequestHeaders(defaults, requestHeaders, jar, url) {
  const headers = mergeHeaders(defaults, requestHeaders);
  if (!jar) return headers;
  let urlObj;
  try {
    urlObj = new URL(url);
  } catch {
    return headers;
  }
  const jarCookies = jar.getCookies(urlObj);
  if (jarCookies.length === 0) return headers;
  const jarNames = new Set(jarCookies.map((cookie) => cookie.name));
  const callerCookie = getHeaderFromList(headers, "cookie");
  const mergedPairs = jarCookies.map((cookie) => [cookie.name, cookie.value]);
  if (callerCookie) {
    for (const pair of parseCookiePairs(callerCookie)) if (!jarNames.has(pair[0])) mergedPairs.push(pair);
  }
  setHeaderInList(headers, "Cookie", mergedPairs.map(([name, value]) => `${name}=${value}`).join("; "));
  return headers;
}
function splitCombinedSetCookie(value) {
  const out = [];
  let start = 0;
  for (let i = 0; i < value.length; i += 1) {
    if (value[i] !== ",") continue;
    const rest = value.slice(i + 1);
    if (/^\s*[^;,\s=]+\s*=/.test(rest)) {
      const piece = value.slice(start, i).trim();
      if (piece) out.push(piece);
      start = i + 1;
    }
  }
  const last = value.slice(start).trim();
  if (last) out.push(last);
  return out;
}
function collectSetCookies(headers) {
  if (typeof headers.getSetCookie === "function") {
    const values = headers.getSetCookie();
    if (Array.isArray(values) && values.length > 0) return values.filter((value) => typeof value === "string" && value.length > 0);
    if (Array.isArray(values) && values.length === 0) return [];
  }
  const combined = headers.get("set-cookie");
  if (!combined) return [];
  return splitCombinedSetCookie(combined);
}
function domainMatches(hostname, domain) {
  return hostname === domain || hostname.endsWith(`.${domain}`);
}
function defaultPath(pathname) {
  if (!pathname || !pathname.startsWith("/")) return "/";
  const last = pathname.lastIndexOf("/");
  if (last <= 0) return "/";
  return pathname.slice(0, last);
}
function pathMatches(cookiePath, requestPath) {
  if (requestPath === cookiePath) return true;
  if (!requestPath.startsWith(cookiePath)) return false;
  if (cookiePath.endsWith("/")) return true;
  return requestPath.charAt(cookiePath.length) === "/";
}
function cookieMatches(cookie, url) {
  if (cookie.secure && url.protocol !== "https:") return false;
  const hostname = url.hostname.toLowerCase();
  if (cookie.hostOnly) {
    if (hostname !== cookie.domain) return false;
  } else if (!domainMatches(hostname, cookie.domain)) return false;
  return pathMatches(cookie.path, url.pathname || "/");
}
function parseUrl(input) {
  try {
    return input instanceof URL ? input : new URL(input);
  } catch {
    return null;
  }
}
function parseMaxAge(raw) {
  const trimmed = raw.trim();
  if (!/^-?\d+$/.test(trimmed)) return null;
  const value = Number(trimmed);
  return Number.isFinite(value) ? value : null;
}
var CookieJar = class {
  constructor() {
    __publicField(this, "store", /* @__PURE__ */ new Map());
    __publicField(this, "nextCreated", 0);
  }
  /** Store a Set-Cookie header scoped to the given request URL. */
  setCookie(setCookieHeader, url) {
    const parsedUrl = parseUrl(url);
    if (!parsedUrl) return;
    const header = setCookieHeader.trim();
    if (!header) return;
    const semicolon = header.indexOf(";");
    const pairPart = semicolon >= 0 ? header.slice(0, semicolon) : header;
    const attrsPart = semicolon >= 0 ? header.slice(semicolon + 1) : "";
    const equals = pairPart.indexOf("=");
    if (equals <= 0) return;
    const name = pairPart.slice(0, equals).trim();
    const value = pairPart.slice(equals + 1).trim();
    if (!name || /[\x00-\x20\x7f]/.test(name)) return;
    let domainAttr = null;
    let pathAttr = null;
    let maxAgeRaw = null;
    let expiresRaw = null;
    let secure = false;
    let httpOnly = false;
    for (const rawAttr of attrsPart.split(";")) {
      const attr = rawAttr.trim();
      if (!attr) continue;
      const eq = attr.indexOf("=");
      const key2 = (eq >= 0 ? attr.slice(0, eq) : attr).trim().toLowerCase();
      const attrValue = eq >= 0 ? attr.slice(eq + 1).trim() : "";
      switch (key2) {
        case "domain":
          if (attrValue) domainAttr = attrValue;
          break;
        case "path":
          if (attrValue) pathAttr = attrValue;
          break;
        case "max-age":
          maxAgeRaw = attrValue;
          break;
        case "expires":
          expiresRaw = attrValue;
          break;
        case "secure":
          secure = true;
          break;
        case "httponly":
          httpOnly = true;
          break;
        default:
          break;
      }
    }
    const hostname = parsedUrl.hostname.toLowerCase();
    let hostOnly = true;
    let domain = hostname;
    if (domainAttr !== null) {
      const candidate = domainAttr.replace(/^\.+/, "").toLowerCase();
      if (!candidate || !domainMatches(hostname, candidate)) return;
      hostOnly = false;
      domain = candidate;
    }
    let path = defaultPath(parsedUrl.pathname);
    if (pathAttr !== null && pathAttr.startsWith("/")) path = pathAttr;
    const now = Date.now();
    let expiresAt = null;
    let remove = false;
    let hasMaxAge = false;
    if (maxAgeRaw !== null) {
      const seconds = parseMaxAge(maxAgeRaw);
      if (seconds !== null) {
        hasMaxAge = true;
        if (seconds <= 0) remove = true;
        else expiresAt = now + seconds * 1e3;
      }
    }
    if (!remove && !hasMaxAge && expiresRaw !== null) {
      const parsedExpiry = Date.parse(expiresRaw);
      if (!Number.isNaN(parsedExpiry)) if (parsedExpiry <= now) remove = true;
      else expiresAt = parsedExpiry;
    }
    const key = `${name}\0${domain}\0${path}`;
    if (remove) {
      this.store.delete(key);
      return;
    }
    const existing = this.store.get(key);
    const created = existing ? existing.created : this.nextCreated++;
    const cookie = {
      name,
      value,
      domain,
      path,
      expiresAt,
      secure,
      httpOnly,
      hostOnly
    };
    this.store.set(key, {
      cookie,
      created
    });
  }
  /** Build a Cookie header value for matching non-expired cookies. */
  getCookieHeader(url) {
    return this.matching(url).map((record) => `${record.cookie.name}=${record.cookie.value}`).join("; ");
  }
  /** Find the longest-path matching cookie with the given name. */
  getCookie(name, url) {
    const found = this.matching(url).find((record) => record.cookie.name === name);
    return found ? { ...found.cookie } : void 0;
  }
  /** Return copies of all matching cookies, longest path first. */
  getCookies(url) {
    return this.matching(url).map((record) => ({ ...record.cookie }));
  }
  /** Remove every cookie from the jar. */
  clear() {
    this.store.clear();
  }
  matching(url) {
    const parsedUrl = parseUrl(url);
    if (!parsedUrl) return [];
    const now = Date.now();
    const matches = [];
    for (const [key, record] of this.store) {
      const cookie = record.cookie;
      if (cookie.expiresAt !== null && cookie.expiresAt <= now) {
        this.store.delete(key);
        continue;
      }
      if (!cookieMatches(cookie, parsedUrl)) continue;
      matches.push(record);
    }
    matches.sort((a, b) => b.cookie.path.length - a.cookie.path.length || a.created - b.created);
    return matches;
  }
};
var WaferResponseImpl = class WaferResponseImpl2 {
  constructor(inner, meta, effectiveUrl) {
    __publicField(this, "wafer");
    __publicField(this, "inner");
    __publicField(this, "effectiveUrl");
    this.inner = inner;
    this.effectiveUrl = effectiveUrl;
    this.wafer = meta;
  }
  get status() {
    return this.inner.status;
  }
  get statusText() {
    return this.inner.statusText;
  }
  get ok() {
    return this.inner.ok;
  }
  get url() {
    return this.inner.url || this.effectiveUrl;
  }
  get headers() {
    return this.inner.headers;
  }
  get body() {
    return this.inner.body;
  }
  text() {
    return this.inner.text();
  }
  async json() {
    return await this.inner.json();
  }
  arrayBuffer() {
    return this.inner.arrayBuffer();
  }
  async bytes() {
    if (typeof this.inner.bytes === "function") return this.inner.bytes();
    return new Uint8Array(await this.inner.arrayBuffer());
  }
  clone() {
    return new WaferResponseImpl2(this.inner.clone(), this.wafer, this.effectiveUrl);
  }
};
function wrapResponse(inner, meta, effectiveUrl) {
  return new WaferResponseImpl(inner, meta, effectiveUrl);
}
function createBaxiaWarmSolver() {
  return {
    id: "baxia-warm",
    challenges: ["baxia"],
    async solve(context) {
      let homepage;
      try {
        homepage = new URL("/", context.url).toString();
      } catch {
        return {
          status: "unsolved",
          requiresBrowser: true,
          reason: "Could not derive a homepage URL for Baxia warm-up"
        };
      }
      if (homepage === context.url) return {
        status: "unsolved",
        requiresBrowser: true,
        reason: "Already on the homepage; a browser is required for Baxia slider or signature steps"
      };
      const response = await context.request(homepage, { method: "GET" });
      const inspection = await inspectResponse(response, homepage, { method: "GET" });
      const status = response.status;
      if (status >= 200 && status < 300 && inspection.challenge === null) return { status: "solved" };
      if (inspection.challenge !== null) return {
        status: "unsolved",
        requiresBrowser: true,
        reason: `Homepage returned HTTP ${status} with a ${inspection.challenge} challenge`
      };
      return {
        status: "unsolved",
        requiresBrowser: true,
        reason: `Homepage returned HTTP ${status}`
      };
    }
  };
}
var PATCHRIGHT_UNAVAILABLE_MESSAGE = "patchright is not available. Run `npm install patchright` and `npx patchright install chromium`, or provide a custom `browserSolver` in ClientOptions.";
function isChromiumLauncher(value) {
  return isRecord(value) && typeof value["launch"] === "function";
}
function extractChromium(loaded) {
  if (!isRecord(loaded)) return null;
  const direct = loaded["chromium"];
  if (isChromiumLauncher(direct)) return direct;
  const defaultExport = loaded["default"];
  if (isRecord(defaultExport)) {
    const nested = defaultExport["chromium"];
    if (isChromiumLauncher(nested)) return nested;
  }
  return null;
}
async function loadChromium() {
  const moduleName = "patchright";
  let loaded;
  try {
    loaded = await import(moduleName);
  } catch (error) {
    throw new BrowserSolverUnavailableError(PATCHRIGHT_UNAVAILABLE_MESSAGE, error !== void 0 ? { cause: error } : void 0);
  }
  const chromium = extractChromium(loaded);
  if (!chromium) throw new BrowserSolverUnavailableError(PATCHRIGHT_UNAVAILABLE_MESSAGE);
  return chromium;
}
function requireObject(value, methods, label) {
  if (!isRecord(value)) throw new WaferError(`patchright returned no ${label} object`, { code: "ERR_BROWSER_SOLVE_FAILED" });
  for (const method of methods) if (typeof value[method] !== "function") throw new WaferError(`patchright ${label} is missing ${method}()`, { code: "ERR_BROWSER_SOLVE_FAILED" });
  return value;
}
function safeDecode(value) {
  try {
    return decodeURIComponent(value);
  } catch {
    return value;
  }
}
function parseProxy(proxy) {
  let parsed;
  try {
    parsed = new URL(proxy);
  } catch {
    return { server: proxy };
  }
  const server = `${parsed.protocol}//${parsed.host}`;
  if (parsed.username || parsed.password) return {
    server,
    ...parsed.username ? { username: safeDecode(parsed.username) } : {},
    ...parsed.password ? { password: safeDecode(parsed.password) } : {}
  };
  return { server };
}
function storedCookieToParam(cookie, inputUrl) {
  const expires = cookie.expiresAt !== null ? cookie.expiresAt / 1e3 : -1;
  const base = {
    name: cookie.name,
    value: cookie.value,
    expires,
    httpOnly: cookie.httpOnly,
    secure: cookie.secure
  };
  if (cookie.hostOnly) {
    const path = cookie.path.startsWith("/") ? cookie.path : `/${cookie.path}`;
    return {
      ...base,
      url: `${inputUrl.protocol}//${cookie.domain}${path}`
    };
  }
  const domain = cookie.domain.startsWith(".") ? cookie.domain : `.${cookie.domain}`;
  return {
    ...base,
    domain,
    path: cookie.path
  };
}
function playwrightCookieToSetCookie(cookie) {
  const parts = [`${cookie.name}=${cookie.value}`];
  const path = cookie.path || "/";
  parts.push(`Path=${path}`);
  if (cookie.domain.startsWith(".")) parts.push(`Domain=${cookie.domain}`);
  if (typeof cookie.expires === "number" && cookie.expires > 0) parts.push(`Expires=${(/* @__PURE__ */ new Date(cookie.expires * 1e3)).toUTCString()}`);
  if (cookie.httpOnly) parts.push("HttpOnly");
  if (cookie.secure) parts.push("Secure");
  if (cookie.sameSite) parts.push(`SameSite=${cookie.sameSite}`);
  return parts.join("; ");
}
function abortError(signal) {
  const reason = signal.reason;
  if (reason instanceof WaferError) return reason;
  if (reason instanceof Error) return new WaferError(`Browser solve aborted: ${reason.message}`, {
    code: "ERR_BROWSER_SOLVE_ABORTED",
    cause: reason
  });
  return new WaferError("Browser solve aborted", {
    code: "ERR_BROWSER_SOLVE_ABORTED",
    ...reason !== void 0 ? { cause: reason } : {}
  });
}
function timeoutError(timeoutMs) {
  return new WaferError(`Cloudflare browser solve timed out after ${timeoutMs}ms`, { code: "ERR_BROWSER_SOLVE_TIMEOUT" });
}
function waitPoll(ms, signal) {
  return new Promise((resolve, reject) => {
    if (signal?.aborted) {
      reject(abortError(signal));
      return;
    }
    const timer = setTimeout(() => {
      cleanup();
      resolve();
    }, ms);
    const onAbort = () => {
      cleanup();
      reject(signal ? abortError(signal) : new WaferError("Browser solve aborted", { code: "ERR_BROWSER_SOLVE_ABORTED" }));
    };
    function cleanup() {
      clearTimeout(timer);
      signal?.removeEventListener("abort", onAbort);
    }
    signal?.addEventListener("abort", onAbort, { once: true });
  });
}
function createPatchrightBrowserSolver(options) {
  return { async solve(input) {
    const signal = input.signal;
    if (signal?.aborted) throw abortError(signal);
    const timeoutMs = options?.timeoutMs ?? 6e4;
    const deadline = Date.now() + timeoutMs;
    const chromium = await loadChromium();
    if (signal?.aborted) throw abortError(signal);
    const launchOptions = { headless: options?.headless ?? true };
    if (options?.channel !== void 0) launchOptions["channel"] = options.channel;
    if (options?.proxy !== void 0) launchOptions["proxy"] = parseProxy(options.proxy);
    const browser = requireObject(await chromium.launch(launchOptions), ["newContext", "close"], "browser");
    const onAbort = () => {
      browser.close().catch(() => {
      });
    };
    let abortListenerAttached = false;
    let context = null;
    if (signal) {
      if (signal.aborted) {
        await browser.close().catch(() => {
        });
        throw abortError(signal);
      }
      signal.addEventListener("abort", onAbort, { once: true });
      abortListenerAttached = true;
    }
    try {
      context = requireObject(await browser.newContext(), [
        "addCookies",
        "cookies",
        "newPage",
        "close"
      ], "context");
      if (input.cookies.length > 0) {
        const inputUrl = new URL(input.url);
        const params = input.cookies.map((cookie) => storedCookieToParam(cookie, inputUrl));
        await context.addCookies(params);
      }
      const page = requireObject(await context.newPage(), ["goto", "content"], "page");
      if (signal?.aborted) throw abortError(signal);
      const remainingForGoto = deadline - Date.now();
      if (remainingForGoto <= 0) throw timeoutError(timeoutMs);
      try {
        await page.goto(input.url, {
          waitUntil: "domcontentloaded",
          timeout: remainingForGoto
        });
      } catch (error) {
        if (signal?.aborted) throw abortError(signal);
        if (error instanceof Error && error.name === "TimeoutError") throw timeoutError(timeoutMs);
        throw error;
      }
      for (; ; ) {
        if (signal?.aborted) throw abortError(signal);
        if (Date.now() >= deadline) throw timeoutError(timeoutMs);
        let current;
        try {
          current = await context.cookies(input.url);
        } catch (error) {
          if (signal?.aborted) throw abortError(signal);
          throw error;
        }
        if (current.some((cookie) => cookie.name === "cf_clearance" && typeof cookie.value === "string" && cookie.value.length > 0)) {
          let html;
          try {
            html = await page.content();
          } catch (error) {
            if (signal?.aborted) throw abortError(signal);
            throw error;
          }
          if (!hasCloudflareChallengeBody(html)) return { cookies: (await context.cookies(input.url)).map((cookie) => ({
            setCookie: playwrightCookieToSetCookie(cookie),
            url: input.url
          })) };
        }
        const remaining = deadline - Date.now();
        if (remaining <= 0) throw timeoutError(timeoutMs);
        await waitPoll(Math.min(250, remaining), signal);
      }
    } catch (error) {
      if (signal?.aborted) throw abortError(signal);
      throw error;
    } finally {
      if (abortListenerAttached) signal?.removeEventListener("abort", onAbort);
      if (context) try {
        await context.close();
      } catch {
      }
      try {
        await browser.close();
      } catch {
      }
    }
  } };
}
function createCloudflareSolver(browserSolver = createPatchrightBrowserSolver()) {
  return {
    id: "cloudflare-browser",
    challenges: ["cloudflare"],
    async solve(context) {
      if (browserSolver === null) return {
        status: "unsolved",
        requiresBrowser: true,
        reason: "Cloudflare requires a browser solver but browser solving is disabled"
      };
      const result = await browserSolver.solve({
        url: context.url,
        challenge: "cloudflare",
        cookies: context.cookies.getCookies(context.url),
        ...context.signal ? { signal: context.signal } : {}
      });
      if (result.cookies.length === 0) return {
        status: "unsolved",
        requiresBrowser: true,
        reason: "Cloudflare browser solver returned no cookies"
      };
      return {
        status: "solved",
        cookies: result.cookies
      };
    }
  };
}
var SolverRegistry = class {
  constructor(solvers) {
    __publicField(this, "solvers", []);
    __publicField(this, "byChallenge", /* @__PURE__ */ new Map());
    if (solvers) for (const solver of solvers) this.register(solver);
  }
  /** Register a solver; later registrations win for each listed challenge. */
  register(solver) {
    if (typeof solver.id !== "string" || solver.id.length === 0) throw new TypeError("Solver id must be a non-empty string");
    if (!Array.isArray(solver.challenges) || solver.challenges.length === 0) throw new TypeError("Solver must list at least one challenge");
    for (const challenge of solver.challenges) this.byChallenge.set(challenge, solver);
    if (!this.solvers.includes(solver)) this.solvers.push(solver);
    return this;
  }
  /** Return the current solver for a challenge when registered. */
  get(challenge) {
    return this.byChallenge.get(challenge);
  }
  /** Return unique registered solvers in registration order. */
  list() {
    return [...this.solvers];
  }
};
function toBodyInit(body) {
  if (ArrayBuffer.isView(body)) {
    if (body.buffer instanceof ArrayBuffer) return new Uint8Array(body.buffer, body.byteOffset, body.byteLength);
    const copy = new Uint8Array(body.byteLength);
    copy.set(new Uint8Array(body.buffer, body.byteOffset, body.byteLength));
    return copy;
  }
  return body;
}
function createFetchTransport(fetchImpl) {
  let resolved;
  if (fetchImpl !== void 0) resolved = fetchImpl;
  else {
    if (typeof globalThis.fetch !== "function") throw new BackendUnavailableError("Global fetch is unavailable in this runtime. Pass a fetch implementation to createFetchTransport or provide a custom transport.");
    const boundFetch = globalThis.fetch.bind(globalThis);
    resolved = (input, init) => {
      return boundFetch(input, init);
    };
  }
  return {
    name: "fetch",
    async fetch(request2) {
      const headers = new Headers([...request2.headers]);
      const init = {
        method: request2.method,
        headers
      };
      if (request2.body !== void 0) init.body = toBodyInit(request2.body);
      if (request2.signal !== void 0) init.signal = request2.signal;
      if (request2.redirect !== void 0) init.redirect = request2.redirect;
      return resolved(request2.url, init);
    }
  };
}
function invalidResponse(backend, detail) {
  return new WaferError(`${backend} returned an invalid response: ${detail}`, { code: "ERR_BACKEND_RESPONSE" });
}
function normalizeHeaders(raw, backend) {
  if (!isRecord(raw)) throw invalidResponse(backend, "headers is not an object");
  const getRaw = raw["get"];
  const hasRaw = raw["has"];
  const forEachRaw = raw["forEach"];
  const entriesRaw = raw["entries"];
  if (typeof getRaw !== "function" || typeof hasRaw !== "function" || typeof forEachRaw !== "function" || typeof entriesRaw !== "function") throw invalidResponse(backend, "headers does not implement ResponseHeaders");
  const getSetCookieRaw = raw["getSetCookie"];
  const headers = {
    get(name) {
      const value = getRaw.call(raw, name);
      return typeof value === "string" ? value : null;
    },
    has(name) {
      return hasRaw.call(raw, name) === true;
    },
    forEach(cb) {
      forEachRaw.call(raw, cb);
    },
    entries() {
      return entriesRaw.call(raw);
    }
  };
  if (typeof getSetCookieRaw === "function") headers.getSetCookie = () => {
    const values = getSetCookieRaw.call(raw);
    if (!Array.isArray(values)) return [];
    return values.filter((value) => typeof value === "string");
  };
  return headers;
}
function asBodyStream(value) {
  if (value === null || value === void 0) return null;
  if (isRecord(value) && typeof value["getReader"] === "function") return value;
  return null;
}
function toArrayBuffer(value, backend) {
  if (value instanceof ArrayBuffer) return value;
  if (ArrayBuffer.isView(value)) {
    const copy = new Uint8Array(value.byteLength);
    copy.set(new Uint8Array(value.buffer, value.byteOffset, value.byteLength));
    return copy.buffer;
  }
  throw invalidResponse(backend, "arrayBuffer() did not return binary data");
}
function toUint8Array(value, backend) {
  if (value instanceof Uint8Array) return value;
  if (ArrayBuffer.isView(value)) return new Uint8Array(value.buffer, value.byteOffset, value.byteLength).slice();
  if (value instanceof ArrayBuffer) return new Uint8Array(value.slice(0));
  throw invalidResponse(backend, "bytes() did not return binary data");
}
function normalizeBackendResponse(raw, backend) {
  if (!isRecord(raw)) throw invalidResponse(backend, "response is not an object");
  const statusRaw = raw["status"];
  if (typeof statusRaw !== "number") throw invalidResponse(backend, "status is not a number");
  const status = statusRaw;
  const statusTextRaw = raw["statusText"];
  const statusText = typeof statusTextRaw === "string" ? statusTextRaw : "";
  const okRaw = raw["ok"];
  const ok = typeof okRaw === "boolean" ? okRaw : status >= 200 && status < 300;
  const urlRaw = raw["url"];
  const url = typeof urlRaw === "string" ? urlRaw : "";
  const headers = normalizeHeaders(raw["headers"], backend);
  const body = asBodyStream(raw["body"]);
  const textRaw = raw["text"];
  const jsonRaw = raw["json"];
  const arrayBufferRaw = raw["arrayBuffer"];
  const cloneRaw = raw["clone"];
  if (typeof textRaw !== "function" || typeof jsonRaw !== "function" || typeof arrayBufferRaw !== "function" || typeof cloneRaw !== "function") throw invalidResponse(backend, "response must implement text(), json(), arrayBuffer() and clone()");
  const response = {
    status,
    statusText,
    ok,
    url,
    headers,
    body,
    async text() {
      const value = await textRaw.call(raw);
      return typeof value === "string" ? value : String(value);
    },
    async json() {
      return await jsonRaw.call(raw);
    },
    async arrayBuffer() {
      return toArrayBuffer(await arrayBufferRaw.call(raw), backend);
    },
    clone() {
      return normalizeBackendResponse(cloneRaw.call(raw), backend);
    }
  };
  const bytesRaw = raw["bytes"];
  if (typeof bytesRaw === "function") response.bytes = async () => {
    return toUint8Array(await bytesRaw.call(raw), backend);
  };
  return response;
}
var IMPIT_UNAVAILABLE_MESSAGE = "impit is not available. Run `npm install impit`, or provide a custom `transport` or `createFetchTransport(fetch)` as a fallback.";
function asImpitConstructor(value) {
  if (typeof value !== "function") return null;
  return value;
}
function extractImpitConstructor(loaded) {
  if (!isRecord(loaded)) return null;
  const named = asImpitConstructor(loaded["Impit"]);
  if (named) return named;
  const defaultExport = loaded["default"];
  const directDefault = asImpitConstructor(defaultExport);
  if (directDefault) return directDefault;
  if (isRecord(defaultExport)) {
    const nested = asImpitConstructor(defaultExport["Impit"]);
    if (nested) return nested;
  }
  return null;
}
async function createImpitInstance(options) {
  const moduleName = "impit";
  let loaded;
  try {
    loaded = await import(moduleName);
  } catch (error) {
    throw new BackendUnavailableError(IMPIT_UNAVAILABLE_MESSAGE, error !== void 0 ? { cause: error } : void 0);
  }
  const Impit = extractImpitConstructor(loaded);
  if (!Impit) throw new BackendUnavailableError(IMPIT_UNAVAILABLE_MESSAGE);
  const constructorOptions = { browser: options.browser ?? "chrome" };
  if (options.proxy !== void 0) constructorOptions["proxyUrl"] = options.proxy;
  if (options.followRedirects !== void 0) constructorOptions["followRedirects"] = options.followRedirects;
  if (options.maxRedirects !== void 0) constructorOptions["maxRedirects"] = options.maxRedirects;
  if (options.ignoreTlsErrors !== void 0) constructorOptions["ignoreTlsErrors"] = options.ignoreTlsErrors;
  let created;
  try {
    created = new Impit(constructorOptions);
  } catch (error) {
    throw new BackendUnavailableError(IMPIT_UNAVAILABLE_MESSAGE, error !== void 0 ? { cause: error } : void 0);
  }
  if (!isRecord(created) || typeof created["fetch"] !== "function") throw new BackendUnavailableError(IMPIT_UNAVAILABLE_MESSAGE);
  return created;
}
function createImpitTransport(options = {}) {
  let instancePromise = null;
  function getInstance() {
    if (!instancePromise) instancePromise = createImpitInstance(options).catch((error) => {
      instancePromise = null;
      throw error;
    });
    return instancePromise;
  }
  return {
    name: "impit",
    async fetch(request2) {
      const instance = await getInstance();
      const init = {
        method: request2.method,
        headers: [...request2.headers]
      };
      if (request2.body !== void 0) init["body"] = request2.body;
      if (request2.signal !== void 0) init["signal"] = request2.signal;
      if (request2.redirect !== void 0) init["redirect"] = request2.redirect;
      return normalizeBackendResponse(await instance.fetch(request2.url, init), "impit");
    }
  };
}
var RETRYABLE_STATUSES = {
  408: true,
  429: true,
  500: true,
  502: true,
  503: true,
  504: true
};
var MAX_RETRY_DELAY_MS = 2e3;
function abortErrorFromSignal(signal) {
  const reason = signal.reason;
  if (reason instanceof Error) return reason;
  return new WaferError("Request aborted", {
    code: "ERR_ABORTED",
    ...reason !== void 0 ? { cause: reason } : {}
  });
}
function runWithTimeout(timeoutMs, callerSignal, task) {
  const controller = new AbortController();
  let timer = null;
  let timerFired = false;
  let settled = false;
  let onCallerAbort = () => {
  };
  let onOperationAbort = () => {
  };
  const cleanup = () => {
    if (timer !== null) {
      clearTimeout(timer);
      timer = null;
    }
    callerSignal?.removeEventListener("abort", onCallerAbort);
    controller.signal.removeEventListener("abort", onOperationAbort);
  };
  return new Promise((resolve, reject) => {
    const finish = (callback) => {
      if (settled) return;
      settled = true;
      cleanup();
      callback();
    };
    onOperationAbort = () => {
      if (timerFired && !callerSignal?.aborted) {
        const reason = controller.signal.reason;
        finish(() => {
          reject(reason instanceof WaferTimeoutError ? reason : new WaferTimeoutError("Transport request timed out"));
        });
      } else finish(() => reject(abortErrorFromSignal(callerSignal ?? controller.signal)));
    };
    controller.signal.addEventListener("abort", onOperationAbort, { once: true });
    if (callerSignal) if (callerSignal.aborted) controller.abort(callerSignal.reason);
    else {
      onCallerAbort = () => {
        controller.abort(callerSignal.reason);
      };
      callerSignal.addEventListener("abort", onCallerAbort, { once: true });
    }
    if (controller.signal.aborted) return;
    timer = setTimeout(() => {
      timerFired = true;
      controller.abort(new WaferTimeoutError("Transport request timed out"));
    }, timeoutMs);
    Promise.resolve().then(() => task(controller.signal)).then((value) => finish(() => resolve(value)), (error) => {
      if (timerFired && !callerSignal?.aborted) finish(() => reject(new WaferTimeoutError("Transport request timed out", error !== void 0 ? { cause: error } : void 0)));
      else finish(() => reject(error));
    });
  });
}
function waitForRetry(delayMs, signal) {
  if (!signal) {
    if (delayMs <= 0) return Promise.resolve();
    return new Promise((resolve) => {
      setTimeout(resolve, delayMs);
    });
  }
  if (signal.aborted) return Promise.reject(abortErrorFromSignal(signal));
  if (delayMs <= 0) return Promise.resolve();
  return new Promise((resolve, reject) => {
    let timer;
    let cleaned = false;
    const cleanup = () => {
      if (cleaned) return;
      cleaned = true;
      clearTimeout(timer);
      signal.removeEventListener("abort", onAbort);
    };
    const onAbort = () => {
      cleanup();
      reject(abortErrorFromSignal(signal));
    };
    timer = setTimeout(() => {
      cleanup();
      resolve();
    }, delayMs);
    signal.addEventListener("abort", onAbort, { once: true });
  });
}
function backoffDelay(baseMs, retryIndex) {
  return Math.min(baseMs * 2 ** retryIndex, MAX_RETRY_DELAY_MS);
}
async function discardResponseBody(response) {
  const body = response.body;
  if (!body || typeof body.cancel !== "function") return;
  try {
    await body.cancel();
  } catch {
  }
}
function createTransportRequest(params) {
  return {
    url: params.url,
    method: params.method,
    headers: params.headers,
    signal: params.signal,
    ...params.body !== void 0 ? { body: params.body } : {},
    ...params.redirect !== void 0 ? { redirect: params.redirect } : {}
  };
}
function recordResponseCookies(response, fallbackUrl, jar) {
  const cookieUrl = response.url || fallbackUrl;
  for (const setCookie of collectSetCookies(response.headers)) jar.setCookie(setCookie, cookieUrl);
}
function wrapChallengedResponse(response, effectiveUrl, challenge, solverId, retries) {
  return wrapResponse(response, {
    initialChallenge: challenge,
    challenge,
    solver: solverId,
    replayed: false,
    retries
  }, effectiveUrl);
}
function resolveTransport(options) {
  const provided = options.transport;
  if (provided === void 0) {
    const impitOptions = { browser: options.browser ?? "chrome" };
    if (options.proxy !== void 0) impitOptions.proxy = options.proxy;
    return createImpitTransport(impitOptions);
  }
  if (typeof provided === "function") return createFetchTransport(provided);
  if (isRecord(provided) && typeof provided["fetch"] === "function") return provided;
  throw new TypeError("transport must be a Transport object or fetch function");
}
function createClient(options = {}) {
  const timeout = options.timeout ?? 3e4;
  if (typeof timeout !== "number" || !Number.isFinite(timeout) || timeout <= 0) throw new RangeError("timeout must be a positive finite number");
  const retries = options.retries ?? 0;
  if (typeof retries !== "number" || !Number.isInteger(retries) || retries < 0) throw new RangeError("retries must be an integer >= 0");
  const retryDelayMs = options.retryDelayMs ?? 200;
  if (typeof retryDelayMs !== "number" || !Number.isFinite(retryDelayMs) || retryDelayMs < 0) throw new RangeError("retryDelayMs must be a finite number >= 0");
  const detectBytes = options.detectBytes ?? 131072;
  if (typeof detectBytes !== "number" || !Number.isInteger(detectBytes) || detectBytes <= 0) throw new RangeError("detectBytes must be a positive integer");
  const solveChallenges = options.solveChallenges ?? true;
  const defaultHeaders = normalizeHeadersInit(options.headers);
  const transport2 = resolveTransport(options);
  const detectors = [...options.detectors ?? [], ...builtinDetectors];
  let persistentJar;
  if (options.cookieJar === false) persistentJar = null;
  else if (options.cookieJar instanceof CookieJar) persistentJar = options.cookieJar;
  else persistentJar = new CookieJar();
  const registry = new SolverRegistry();
  registry.register(createAcwSolver());
  registry.register(createBaxiaWarmSolver());
  const browserSolver = options.browserSolver === false ? null : options.browserSolver ?? createPatchrightBrowserSolver();
  registry.register(createCloudflareSolver(browserSolver));
  if (options.solvers) for (const solver of options.solvers) registry.register(solver);
  let closed = false;
  let closing = null;
  async function performFetch(input, init = {}) {
    if (closed) throw new WaferError("Client is closed", { code: "ERR_CLIENT_CLOSED" });
    let normalized;
    try {
      normalized = input instanceof URL ? new URL(input.href) : new URL(input);
    } catch {
      throw new TypeError(`Invalid URL: ${String(input)}`);
    }
    const requestUrl = normalized.toString();
    const method = (init.method ?? "GET").toUpperCase();
    const requestHeaders = normalizeHeadersInit(init.headers);
    const callerSignal = init.signal ?? void 0;
    const redirect = init.redirect ?? void 0;
    const requestBody = init.body !== void 0 && init.body !== null ? init.body : void 0;
    const jar = persistentJar ?? new CookieJar();
    const baseHeaders = mergeHeaders(defaultHeaders, requestHeaders);
    async function rawSolverRequest(target, rawInit = {}) {
      let targetNormalized;
      try {
        targetNormalized = target instanceof URL ? new URL(target.href) : new URL(target);
      } catch {
        throw new TypeError(`Invalid URL: ${String(target)}`);
      }
      const targetUrl = targetNormalized.toString();
      const rawMethod = (rawInit.method ?? "GET").toUpperCase();
      const headers = buildRequestHeaders(baseHeaders, normalizeHeadersInit(rawInit.headers), jar, targetUrl);
      const rawBody = rawInit.body !== void 0 && rawInit.body !== null ? rawInit.body : void 0;
      const rawRedirect = rawInit.redirect ?? void 0;
      const response = await runWithTimeout(timeout, rawInit.signal ?? callerSignal, (operationSignal) => transport2.fetch(createTransportRequest({
        url: targetUrl,
        method: rawMethod,
        headers,
        signal: operationSignal,
        ...rawBody !== void 0 ? { body: rawBody } : {},
        ...rawRedirect !== void 0 ? { redirect: rawRedirect } : {}
      })));
      recordResponseCookies(response, targetUrl, jar);
      return wrapResponse(response, {
        initialChallenge: null,
        challenge: null,
        solver: null,
        replayed: false,
        retries: 0
      }, response.url || targetUrl);
    }
    let retriesUsed = 0;
    async function handleChallenge(hit) {
      const { challenge, input: detectionInput, response: challengedResponse, effectiveUrl } = hit;
      const solver = registry.get(challenge);
      if (!solver) {
        const wrapped = wrapChallengedResponse(challengedResponse, effectiveUrl, challenge, null, retriesUsed);
        throw new ChallengeSolveError(`No solver registered for challenge "${challenge}"`, {
          code: "ERR_NO_SOLVER",
          challenge,
          url: effectiveUrl,
          solverId: null,
          requiresBrowser: false,
          response: wrapped
        });
      }
      const solverContext = {
        challenge,
        url: effectiveUrl,
        response: detectionInput,
        cookies: jar,
        ...callerSignal ? { signal: callerSignal } : {},
        request: rawSolverRequest
      };
      let result;
      try {
        result = await solver.solve(solverContext);
      } catch (error) {
        if (error instanceof WaferError) throw error;
        const wrapped = wrapChallengedResponse(challengedResponse, effectiveUrl, challenge, solver.id, retriesUsed);
        const reason = error instanceof Error ? error.message : String(error);
        throw new ChallengeSolveError(`Solver "${solver.id}" failed: ${reason}`, {
          code: "ERR_SOLVER_FAILED",
          challenge,
          url: effectiveUrl,
          solverId: solver.id,
          requiresBrowser: false,
          response: wrapped,
          ...error !== void 0 ? { cause: error } : {}
        });
      }
      if (result.status === "unsolved") {
        const requiresBrowser = result.requiresBrowser === true;
        const wrapped = wrapChallengedResponse(challengedResponse, effectiveUrl, challenge, solver.id, retriesUsed);
        throw new ChallengeSolveError(`Solver "${solver.id}" could not solve ${challenge} challenge: ${result.reason}`, {
          code: requiresBrowser ? "ERR_BROWSER_REQUIRED" : "ERR_SOLVER_FAILED",
          challenge,
          url: effectiveUrl,
          solverId: solver.id,
          requiresBrowser,
          response: wrapped
        });
      }
      for (const cookie of result.cookies ?? []) jar.setCookie(cookie.setCookie, cookie.url || effectiveUrl);
      const replayHeaders = buildRequestHeaders(defaultHeaders, requestHeaders, jar, requestUrl);
      const replayResponse = await runWithTimeout(timeout, callerSignal, (operationSignal) => transport2.fetch(createTransportRequest({
        url: requestUrl,
        method,
        headers: replayHeaders,
        signal: operationSignal,
        ...requestBody !== void 0 ? { body: requestBody } : {},
        ...redirect !== void 0 ? { redirect } : {}
      })));
      recordResponseCookies(replayResponse, requestUrl, jar);
      const replayEffectiveUrl = replayResponse.url || requestUrl;
      let replayChallenge = null;
      if (solveChallenges) replayChallenge = (await inspectResponse(replayResponse, requestUrl, {
        detectBytes,
        detectors,
        method
      })).challenge;
      return wrapResponse(replayResponse, {
        initialChallenge: challenge,
        challenge: replayChallenge,
        solver: solver.id,
        replayed: true,
        retries: retriesUsed
      }, replayEffectiveUrl);
    }
    for (; ; ) {
      const headers = buildRequestHeaders(defaultHeaders, requestHeaders, jar, requestUrl);
      let response;
      try {
        response = await runWithTimeout(timeout, callerSignal, (operationSignal) => transport2.fetch(createTransportRequest({
          url: requestUrl,
          method,
          headers,
          signal: operationSignal,
          ...requestBody !== void 0 ? { body: requestBody } : {},
          ...redirect !== void 0 ? { redirect } : {}
        })));
      } catch (error) {
        if (callerSignal?.aborted) throw error;
        if (retriesUsed < retries) {
          await waitForRetry(backoffDelay(retryDelayMs, retriesUsed), callerSignal);
          retriesUsed += 1;
          continue;
        }
        throw error;
      }
      recordResponseCookies(response, requestUrl, jar);
      const effectiveUrl = response.url || requestUrl;
      let challenge = null;
      let detectionInput = null;
      if (solveChallenges) {
        const inspection = await inspectResponse(response, requestUrl, {
          detectBytes,
          detectors,
          method
        });
        challenge = inspection.challenge;
        detectionInput = inspection.input;
      }
      if (challenge !== null && detectionInput !== null) return handleChallenge({
        challenge,
        input: detectionInput,
        response,
        effectiveUrl
      });
      if (RETRYABLE_STATUSES[response.status] === true && retriesUsed < retries) {
        await discardResponseBody(response);
        await waitForRetry(backoffDelay(retryDelayMs, retriesUsed), callerSignal);
        retriesUsed += 1;
        continue;
      }
      return wrapResponse(response, {
        initialChallenge: null,
        challenge: null,
        solver: null,
        replayed: false,
        retries: retriesUsed
      }, effectiveUrl);
    }
  }
  function buildMethodInit(init, method) {
    return {
      ...init ?? {},
      method
    };
  }
  function buildBodyInit(init, method, body) {
    const request2 = {
      ...init ?? {},
      method
    };
    if (body !== void 0) request2.body = body;
    return request2;
  }
  function close() {
    if (!closing) {
      closed = true;
      const closeMethod = transport2.close;
      if (typeof closeMethod === "function") closing = Promise.resolve().then(() => closeMethod.call(transport2));
      else closing = Promise.resolve();
    }
    return closing;
  }
  return {
    fetch(input, init) {
      return performFetch(input, init);
    },
    get(input, init) {
      return performFetch(input, buildMethodInit(init, "GET"));
    },
    delete(input, init) {
      return performFetch(input, buildMethodInit(init, "DELETE"));
    },
    head(input, init) {
      return performFetch(input, buildMethodInit(init, "HEAD"));
    },
    options(input, init) {
      return performFetch(input, buildMethodInit(init, "OPTIONS"));
    },
    post(input, body, init) {
      return performFetch(input, buildBodyInit(init, "POST", body));
    },
    put(input, body, init) {
      return performFetch(input, buildBodyInit(init, "PUT", body));
    },
    patch(input, body, init) {
      return performFetch(input, buildBodyInit(init, "PATCH", body));
    },
    cookies: persistentJar,
    close
  };
}

// src/index.ts
import { fetch as backendFetch, log, plugin, registerTaskForm } from "matrixrouter";
var RuntimeUrl = class _RuntimeUrl {
  constructor(input, base) {
    __publicField(this, "href");
    __publicField(this, "protocol");
    __publicField(this, "host");
    __publicField(this, "hostname");
    __publicField(this, "pathname");
    const raw = String(input instanceof _RuntimeUrl ? input.href : input);
    let value = raw;
    if (!/^[a-z][a-z\d+.-]*:\/\//i.test(value)) {
      if (base === void 0) throw new TypeError(`Invalid URL: ${raw}`);
      const parent = new _RuntimeUrl(base);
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
    this.hostname = this.host.startsWith("[") ? this.host.slice(1, this.host.indexOf("]")) : this.host.split(":")[0];
    this.pathname = match[3] || "/";
    this.href = `${this.protocol}//${this.host}${this.pathname}${match[4] || ""}${match[5] || ""}`;
  }
  toString() {
    return this.href;
  }
};
var runtimeGlobal = globalThis;
if (typeof runtimeGlobal.URL !== "function") runtimeGlobal.URL = RuntimeUrl;
registerTaskForm("checkin", [
  {
    name: "preset",
    label: "\u7B7E\u5230 preset",
    type: "enum",
    required: true,
    secret: false,
    options: [
      { value: "newapi", label: "NewAPI" },
      { value: "agentrouter-account", label: "AgentRouter" },
      { value: "anyrouter", label: "AnyRouter" },
      { value: "apifuli", label: "AI\u798F\u5229\u7AD9" },
      { value: "apikey-casa", label: "apikey.casa" },
      { value: "chatflowsai", label: "ChatflowsAI" },
      { value: "jarvis", label: "Jarvis" },
      { value: "omniai", label: "OmniAI" },
      { value: "openminds", label: "OpenMinds" },
      { value: "xingchi", label: "\u661F\u6C60" },
      { value: "zenshi", label: "Zenshi" },
      { value: "12zx", label: "12ZX" },
      { value: "iosai", label: "iOSAI\uFF08\u9700 Telegram\uFF09" },
      { value: "keyruo", label: "Keyruo\uFF08\u9700 Telegram\uFF09" },
      { value: "generic", label: "\u901A\u7528 HTTP" }
    ]
  },
  { name: "token", label: "\u672C API key \u7684\u7B7E\u5230\u51ED\u636E" },
  { name: "telegram_account", label: "Telegram \u8D26\u53F7", secret: false }
]);
registerTaskForm("balance", [
  {
    name: "preset",
    label: "\u4F59\u989D preset",
    type: "enum",
    required: true,
    secret: false,
    options: [
      { value: "openai", label: "OpenAI billing" },
      { value: "sub2api", label: "Sub2API" },
      { value: "newapi", label: "NewAPI" },
      { value: "anyrouter", label: "AnyRouter" },
      { value: "generic", label: "\u901A\u7528 HTTP" }
    ]
  },
  { name: "token", label: "\u672C API key \u7684\u4F59\u989D\u51ED\u636E" },
  { name: "user_id", label: "NewAPI \u7528\u6237 ID", secret: false }
]);
var text = (value) => typeof value === "string" ? value.trim() : "";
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
  return /^https?:\/\//i.test(raw) ? `${raw}/` : "";
}
function join(base, path) {
  return `${base.replace(/\/+$/, "")}/${path.replace(/^\/+/, "")}`;
}
function credentialObject(task) {
  const value = text(task.credentials?.token);
  if (!value.startsWith("{")) return {};
  try {
    return object(JSON.parse(value));
  } catch {
    return {};
  }
}
function credentialToken(task) {
  const parsed = credentialObject(task);
  return text(parsed.access_token || parsed.token || task.credentials?.token);
}
function authHeader(task) {
  const token = credentialToken(task);
  if (token.includes("=") && !/^(Bearer|Basic)\s/i.test(token)) return "";
  if (token) return /^(Bearer|Basic)\s/i.test(token) ? token : `Bearer ${token}`;
  return text(task.auth_value);
}
function headersFor(task, extra = {}) {
  const headers = { accept: "application/json", ...extra };
  const authorization = authHeader(task);
  if (authorization) headers.authorization = authorization;
  const cookie = text(task.credentials?.cookie || credentialToken(task));
  if (cookie && cookie.includes("=") && !authorization) headers.cookie = cookie;
  return headers;
}
var transport = {
  name: "matrixrouter-fetch",
  async fetch(request2) {
    const headers = {};
    for (const [name, value] of request2.headers) headers[name] = value;
    return backendFetch(request2.url, {
      method: request2.method,
      headers,
      ...request2.body === void 0 ? {} : { body: request2.body },
      timeoutMs: 6e4
    });
  }
};
async function request(task, url, method = "GET", body, extraHeaders = {}) {
  const headers = headersFor(task, extraHeaders);
  const client = task.wafer ?? createClient({ transport, timeout: 6e4, retries: 0, solveChallenges: true });
  const result = await client.fetch(url, {
    method,
    headers,
    ...body === void 0 ? {} : { body: JSON.stringify(body) }
  });
  let payload = {};
  try {
    payload = object(await result.json());
  } catch {
  }
  return { response: result, payload };
}
function failure(message, status = 0, retryable = false) {
  return { ok: false, retryable, httpStatus: status, error: message };
}
async function newApiCheckin(task, base) {
  const status = await request(task, join(base, "api/user/checkin"));
  if (status.response.status === 401) return failure("NewAPI access token \u5DF2\u5931\u6548");
  if (!status.response.ok) return failure("\u8BFB\u53D6 NewAPI \u7B7E\u5230\u72B6\u6001\u5931\u8D25", status.response.status, status.response.status >= 500);
  const data = object(status.payload.data);
  const stats = object(data.stats);
  if (status.payload.success !== true || typeof data.enabled !== "boolean" || typeof stats.checked_in_today !== "boolean")
    return failure("NewAPI \u7B7E\u5230\u72B6\u6001\u54CD\u5E94\u65E0\u6548");
  if (!data.enabled) return { ok: true, result: { message: "NewAPI \u672A\u5F00\u653E\u7B7E\u5230" } };
  if (stats.checked_in_today) return { ok: true, result: { checked_in: true, message: "NewAPI \u4ECA\u65E5\u5DF2\u7B7E\u5230" } };
  const claim = await request(task, join(base, "api/user/checkin"), "POST");
  if (!claim.response.ok) return failure("NewAPI \u7B7E\u5230\u8BF7\u6C42\u5931\u8D25", claim.response.status, claim.response.status >= 500 || claim.response.status === 429);
  const quota = number(object(claim.payload.data).quota_awarded);
  if (claim.payload.success !== true || quota === null || quota < 0) return failure("NewAPI \u7B7E\u5230\u54CD\u5E94\u7F3A\u5C11\u6709\u6548\u5956\u52B1");
  return { ok: true, result: { checked_in: true, credit: quota / 5e5, message: "NewAPI \u7B7E\u5230\u6210\u529F" } };
}
async function genericCheckin(task) {
  const requestConfig = object(task.request);
  const url = text(requestConfig.url) || text(requestConfig.template_base_url);
  if (!/^https?:\/\//i.test(url)) return failure("\u7B7E\u5230\u76EE\u6807 URL \u65E0\u6548");
  const method = text(requestConfig.method) || "POST";
  const result = await request(task, url, method, requestConfig.body);
  if (!result.response.ok) return failure(`\u7B7E\u5230\u8BF7\u6C42 HTTP ${result.response.status}`, result.response.status, result.response.status >= 500 || result.response.status === 429);
  return { ok: true, result: { checked_in: true, http_status: result.response.status, value: result.payload } };
}
function resultFromPanel(label, status, claim) {
  const wrapped = object(status.payload.data);
  const statusData = Object.keys(wrapped).length > 0 ? wrapped : status.payload;
  const state = object(statusData.checkin ?? statusData);
  const checked = state.checked_in === true || state.checked === true || state.claimed_today === true || state.claimed === true || state.done === true;
  if (state.enabled === false || state.can_checkin === false)
    return { ok: true, result: { checked_in: false, message: `${label} \u672A\u5F00\u653E\u7B7E\u5230` } };
  if (checked) return { ok: true, result: { checked_in: true, message: `${label} \u4ECA\u65E5\u5DF2\u7B7E\u5230` } };
  if (!claim) return failure(`${label} \u7B7E\u5230\u72B6\u6001\u54CD\u5E94\u65E0\u6548`, status.response.status);
  if (!claim.response.ok) return failure(`${label} \u7B7E\u5230\u8BF7\u6C42\u5931\u8D25`, claim.response.status, claim.response.status >= 500 || claim.response.status === 429);
  const claimData = object(claim.payload.data ?? claim.payload);
  const credit = number(claimData.amount ?? claimData.reward ?? claimData.quota_awarded ?? claimData.credit);
  return { ok: true, result: { checked_in: true, ...credit !== null ? { credit } : {}, message: `${label} \u7B7E\u5230\u6210\u529F` } };
}
async function panelCheckin(task, base, label, statusPath, claimPath = statusPath) {
  if (!base) return failure(`${label} Base URL \u65E0\u6548`);
  const status = await request(task, join(base, statusPath));
  if (!status.response.ok) return failure(`${label} \u7B7E\u5230\u72B6\u6001\u67E5\u8BE2\u5931\u8D25`, status.response.status, status.response.status >= 500);
  const state = resultFromPanel(label, status);
  if (state.ok && state.result?.checked_in) return state;
  if (state.ok && state.result?.message?.includes("\u672A\u5F00\u653E")) return state;
  const claim = await request(task, join(base, claimPath), "POST");
  return resultFromPanel(label, status, claim);
}
async function accountLoginCheckin(task, base, label) {
  const parsed = credentialObject(task);
  const username = text(task.credentials?.username || parsed.username);
  const password = text(task.credentials?.password || task.credentials?.secret || parsed.password || parsed.secret);
  if (!base || !username || !password) return failure(`${label} \u9700\u8981 username \u4E0E password`);
  const login = await request(task, join(base, "api/user/login"), "POST", { username, password });
  if (!login.response.ok) return failure(`${label} \u767B\u5F55\u5931\u8D25`, login.response.status, login.response.status >= 500);
  const checked = login.payload.checked_in ?? object(login.payload.data).checked_in;
  if (checked === true) return { ok: true, result: { checked_in: true, message: `${label} \u7B7E\u5230\u6210\u529F` } };
  if (checked === false) return { ok: true, result: { checked_in: true, message: `${label} \u5DF2\u767B\u5F55\uFF0C\u7AD9\u70B9\u672A\u65B0\u589E\u7B7E\u5230\u989D\u5EA6` } };
  return failure(`${label} \u767B\u5F55\u54CD\u5E94\u7F3A\u5C11\u7B7E\u5230\u72B6\u6001`);
}
async function telegramCheckin(task, bot) {
  const account = text(task.credentials?.telegram_account || task.credentials?.telegramAccount);
  if (!account) return failure("\u8BF7\u914D\u7F6E Telegram \u8D26\u53F7");
  if (!plugin || typeof plugin.call !== "function") return failure("Telegram \u63D2\u4EF6 API \u4E0D\u53EF\u7528");
  const sent = await plugin.call("telegram", "sendMessage", {
    account,
    bot,
    message: "/checkin"
  }, { timeoutMs: 12e4 });
  if (!sent || sent.ok !== true || !Number.isSafeInteger(Number(sent.messageId))) {
    return failure(text(sent?.message) || "Telegram \u7B7E\u5230\u6D88\u606F\u53D1\u9001\u5931\u8D25");
  }
  const result = await plugin.call("telegram", "waitForReply", {
    account,
    bot,
    afterId: Number(sent.messageId),
    timeoutMs: 12e4
  }, { timeoutMs: 12e4 });
  if (!result || result.ok !== true) return failure(text(result?.message) || "Telegram \u7B7E\u5230\u5931\u8D25");
  return result;
}
async function telegramRedeemCheckin(task, base, label, bot) {
  const telegram = await telegramCheckin(task, bot);
  if (!telegram.ok) return telegram;
  const reply = text(telegram.text || telegram.replyText);
  if (/已(?:经)?签(?:过)?到|already checked in/i.test(reply))
    return { ok: true, result: { checked_in: true, message: `${label} Telegram \u63D0\u793A\u4ECA\u65E5\u5DF2\u7B7E\u5230` } };
  const match = reply.match(/(?:兑换码|兌換碼|卡密|redemption\\s*code)\\s*(?:是|为|[:：])?\\s*[`*]*([A-Za-z0-9][A-Za-z0-9_-]{7,127})/i);
  const code = match?.[1] || "";
  if (!code) return failure(`${label} \u672A\u4ECE Telegram \u56DE\u590D\u4E2D\u8BC6\u522B\u5230\u5151\u6362\u7801`);
  const redeemed = await request(task, join(base, "api/v1/redeem"), "POST", { code });
  if (!redeemed.response.ok) return failure(`${label} \u5151\u6362\u5931\u8D25`, redeemed.response.status, redeemed.response.status >= 500);
  const data = object(redeemed.payload.data ?? redeemed.payload);
  const credit = number(data.value ?? data.amount ?? data.credit);
  return { ok: true, result: { checked_in: true, ...credit !== null ? { credit } : {}, message: `${label} \u7B7E\u5230\u5E76\u5151\u6362\u6210\u529F` } };
}
async function chatflowsTelegramCheckin(task, base) {
  const telegram = await telegramCheckin(task, "@chatuserfl_bot");
  if (!telegram.ok) return telegram;
  const reply = text(telegram.text || telegram.replyText);
  if (!/签到成功|already checked in|已经签到/i.test(reply))
    return failure("ChatflowsAI Telegram \u672A\u786E\u8BA4\u7B7E\u5230\u6210\u529F");
  return panelCheckin(task, base, "ChatflowsAI", "api/checkin/status", "api/checkin");
}
async function checkin(task) {
  const preset = text(task.credentials?.preset).toLowerCase();
  const base = rootOf(task.request?.template_base_url);
  if (preset === "newapi") return newApiCheckin(task, base);
  if (preset === "agentrouter-account") return accountLoginCheckin(task, base, "AgentRouter");
  if (preset === "anyrouter") return panelCheckin(task, base, "AnyRouter", "api/user/checkin");
  if (preset === "apifuli") return panelCheckin(task, base, "AI\u798F\u5229\u7AD9", "api/v1/redeem/checkin");
  if (preset === "apikey-casa") return panelCheckin(task, base, "apikey.casa", "api/v1/redeem/checkin");
  if (preset === "chatflowsai") return chatflowsTelegramCheckin(task, base);
  if (preset === "jarvis") return panelCheckin(task, base, "Jarvis", "perks/api/status", "perks/api/checkin");
  if (preset === "omniai") return panelCheckin(task, base, "OmniAI", "api/checkin/status", "api/checkin");
  if (preset === "openminds") return panelCheckin(task, base, "OpenMinds", "claim/api/status", "claim/api/daily");
  if (preset === "xingchi") return panelCheckin(task, base, "\u661F\u6C60", "api/v1/user/checkin", "api/v1/user/checkin");
  if (preset === "zenshi") return panelCheckin(task, base, "Zenshi", "api/forum/daily-checkin");
  if (preset === "12zx") return panelCheckin(task, base, "12ZX", "api/users/me/checkin");
  if (preset === "iosai") return telegramRedeemCheckin(task, base, "iOSAI", "@iosiosai_bot");
  if (preset === "keyruo") return telegramRedeemCheckin(task, base, "Keyruo", "@keyruobot");
  if (preset === "generic" || preset === "http") return genericCheckin(task);
  return failure(`\u672A\u77E5\u7B7E\u5230 preset\uFF1A${preset}`);
}
async function readOpenAiBalance(task, base) {
  const subscription = await request(task, join(base, "dashboard/billing/subscription"));
  const endDate = new Date(Date.now() + 864e5).toISOString().slice(0, 10);
  const usage = await request(task, `${join(base, "dashboard/billing/usage")}?start_date=1970-01-01&end_date=${endDate}`);
  if (!subscription.response.ok || !usage.response.ok) return failure("OpenAI billing \u63A5\u53E3\u67E5\u8BE2\u5931\u8D25", subscription.response.status || usage.response.status, true);
  const limit = number(subscription.payload.hard_limit_usd);
  const used = number(usage.payload.total_usage);
  if (limit === null || used === null) return failure("OpenAI billing \u54CD\u5E94\u7F3A\u5C11\u989D\u5EA6\u5B57\u6BB5");
  return { ok: true, result: { balance_micros: Math.round((limit - used / 100) * 1e6), currency: "USD" } };
}
async function balance(task) {
  const preset = text(task.credentials?.preset).toLowerCase();
  const base = rootOf(task.request?.template_base_url);
  if (!base) return failure("\u4F59\u989D\u67E5\u8BE2 Base URL \u65E0\u6548");
  if (preset === "openai") return readOpenAiBalance(task, base);
  if (preset === "sub2api") {
    const result = await request(task, join(base, "v1/usage"));
    const value = number(result.payload.remaining);
    if (!result.response.ok || value === null || object(result.payload).subscription && value < 0)
      return failure("Sub2API usage \u63A5\u53E3\u67E5\u8BE2\u5931\u8D25", result.response.status, true);
    return { ok: true, result: { balance_micros: Math.round(value * 1e6) } };
  }
  if (preset === "newapi" || preset === "anyrouter") {
    const userId = text(task.credentials?.user_id);
    const headers = userId ? { "new-api-user": userId } : {};
    const result = await request(task, join(base, "api/user/self"), "GET", void 0, headers);
    const quota = number(object(result.payload.data).quota);
    const data = object(result.payload.data);
    if (!result.response.ok || result.payload.success === false || data.error || quota === null)
      return failure(`${preset} user/self \u63A5\u53E3\u67E5\u8BE2\u5931\u8D25`, result.response.status, true);
    return { ok: true, result: { balance_micros: Math.round(quota / 5e5 * 1e6), currency: "USD" } };
  }
  if (preset === "generic" || preset === "http") {
    const requestConfig = object(task.request);
    const url = text(requestConfig.url) || text(requestConfig.template_base_url);
    const result = await request(task, url, text(requestConfig.method) || "GET", requestConfig.body);
    const value = number(result.payload.value ?? result.payload.balance ?? object(result.payload.data).balance);
    if (!result.response.ok || value === null) return failure("\u901A\u7528\u4F59\u989D\u54CD\u5E94\u7F3A\u5C11\u6570\u5B57\u989D\u5EA6", result.response.status, true);
    const scale = number(requestConfig.scale) ?? 1e6;
    const currency = text(requestConfig.currency);
    return { ok: true, result: { balance_micros: Math.round(value * scale), ...currency ? { currency } : {} } };
  }
  return failure(`\u672A\u77E5\u4F59\u989D preset\uFF1A${preset}`);
}
async function onPluginTask(task) {
  log.info(`magpie preset ${task.task_type || ""} for account ${task.account_id || ""}`);
  try {
    task.wafer = createClient({ transport, timeout: 6e4, retries: 0, solveChallenges: true });
    const outcome = task.task_type === "checkin" ? await checkin(task) : await balance(task);
    if (outcome.ok && outcome.result?.checked_in) outcome.result.message = outcome.result.message || "\u7B7E\u5230\u6210\u529F";
    return outcome;
  } catch (error) {
    return failure(`\u8BF7\u6C42\u5931\u8D25\uFF1A${error instanceof Error ? error.message : String(error)}`, 0, true);
  }
}
export {
  onPluginTask
};
