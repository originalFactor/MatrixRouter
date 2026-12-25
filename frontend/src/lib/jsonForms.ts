import { reactive } from "vue";
import { t } from "../i18n";

export type JsonObject = Record<string, unknown>;
export type JsonFieldMode = "form" | "json";
export type JsonRootKind = "object" | "array";

export function isPlainObject(value: unknown): value is JsonObject {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

export function cloneJson<T>(value: T): T {
  if (value === undefined) return value;
  return JSON.parse(JSON.stringify(value)) as T;
}

let rowSeq = 0;
export function newRowId(): string {
  rowSeq += 1;
  return `row-${rowSeq}`;
}

function errorMessage(error: unknown): string {
  if (error instanceof Error && error.message) return error.message;
  return String(error);
}

function hasOwn(obj: JsonObject, key: string): boolean {
  return Object.prototype.hasOwnProperty.call(obj, key);
}

function numberToInput(value: unknown): string | null {
  if (typeof value !== "number" || !Number.isFinite(value)) return null;
  return String(value);
}

export function integerError(text: string, min: number, max?: number): string | null {
  const s = String(text ?? "").trim();
  if (!s) return null;
  const n = Number(s);
  if (!Number.isFinite(n) || !Number.isInteger(n) || n < min || (max !== undefined && n > max)) {
    return max !== undefined
      ? t("forms.integerRange", { min, max })
      : t("forms.integerMin", { min });
  }
  return null;
}

export function numberRangeError(text: string, min: number, max: number): string | null {
  const s = String(text ?? "").trim();
  if (!s) return null;
  const n = Number(s);
  if (!Number.isFinite(n) || n < min || n > max) {
    return t("forms.numberRange", { min, max });
  }
  return null;
}

export function validateUrlValue(value: string, allowWs = true): string | null {
  const v = String(value ?? "").trim();
  const message = allowWs ? t("forms.invalidUrl") : t("forms.invalidHttpUrl");
  if (!v) return message;
  try {
    const parsed = new URL(v);
    const allowed = allowWs ? ["http:", "https:", "ws:", "wss:"] : ["http:", "https:"];
    if (!allowed.includes(parsed.protocol) || !parsed.host) return message;
    return null;
  } catch {
    return message;
  }
}

const HTTP_TOKEN_RE = /^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/;

export function isValidHeaderName(name: string): boolean {
  return HTTP_TOKEN_RE.test(name);
}

export function isValidHeaderValue(value: string): boolean {
  return !/[\r\n\0]/.test(value);
}

export function headerNameError(key: string): string | null {
  return isValidHeaderName(key) ? null : t("forms.invalidHeaderName");
}

export function headerValueError(value: string | boolean): string | null {
  if (typeof value !== "string") return t("forms.invalidHeaderValue");
  return isValidHeaderValue(value) ? null : t("forms.invalidHeaderValue");
}

export function nonEmptyStringError(value: string | boolean): string | null {
  return typeof value === "string" && value.trim() !== "" ? null : t("forms.mustBeNonEmptyString");
}

export function validateHeadersUnknown(unknown: JsonObject): string | null {
  for (const [key, value] of Object.entries(unknown)) {
    if (typeof value !== "string" || !isValidHeaderName(key) || !isValidHeaderValue(value)) {
      return t("forms.invalidHeader");
    }
  }
  return null;
}

export function validateModelMappingUnknown(unknown: JsonObject): string | null {
  for (const value of Object.values(unknown)) {
    if (typeof value !== "string" || value.trim() === "") {
      return t("forms.mustBeNonEmptyString");
    }
  }
  return null;
}

// ---------- JSON-backed field controller ----------

export interface JsonCodec<F, J> {
  root: JsonRootKind;
  parse(value: unknown): F;
  serialize(form: F): J;
  validate?(form: F): Record<string, string>;
}

export interface JsonFieldController<F, J> {
  form: F;
  mode: JsonFieldMode;
  raw: string;
  error: string;
  load(value: unknown): void;
  setError(message: string): void;
  enterJson(): boolean;
  leaveJson(): boolean;
  toggle(): void;
  serialize(): J;
  validate(): Record<string, string>;
}

type ParseRootResult = { ok: true; value: unknown } | { ok: false; error: string };

function parseJsonRoot(text: string, root: JsonRootKind): ParseRootResult {
  let parsed: unknown;
  try {
    parsed = JSON.parse(text);
  } catch {
    return { ok: false, error: t("forms.invalidJson") };
  }
  if (root === "object" && !isPlainObject(parsed)) {
    return { ok: false, error: t("forms.jsonObjectRequired") };
  }
  if (root === "array" && !Array.isArray(parsed)) {
    return { ok: false, error: t("forms.jsonArrayRequired") };
  }
  return { ok: true, value: parsed };
}

export function createJsonField<F, J>(
  codec: JsonCodec<F, J>,
  initial?: unknown,
): JsonFieldController<F, J> {
  const fallback = (): unknown => (codec.root === "array" ? [] : {});
  let field!: JsonFieldController<F, J>;
  field = reactive({
    form: codec.parse(initial === undefined ? fallback() : initial),
    mode: "form" as JsonFieldMode,
    raw: "",
    error: "",
    load(value: unknown) {
      field.form = codec.parse(value === undefined ? fallback() : value);
      field.mode = "form";
      field.raw = "";
      field.error = "";
    },
    setError(message: string) {
      field.error = message;
    },
    enterJson(): boolean {
      if (field.mode === "json") return true;
      try {
        const value = codec.serialize(field.form);
        field.raw = JSON.stringify(value === undefined ? fallback() : value, null, 2);
        field.error = "";
        field.mode = "json";
        return true;
      } catch (error) {
        field.error = errorMessage(error);
        return false;
      }
    },
    leaveJson(): boolean {
      if (field.mode !== "json") return true;
      const parsed = parseJsonRoot(field.raw, codec.root);
      if (!parsed.ok) {
        field.error = parsed.error;
        return false;
      }
      try {
        field.form = codec.parse(parsed.value);
        field.mode = "form";
        field.raw = "";
        field.error = "";
        return true;
      } catch (error) {
        field.error = errorMessage(error);
        return false;
      }
    },
    toggle() {
      if (field.mode === "form") field.enterJson();
      else field.leaveJson();
    },
    serialize(): J {
      if (field.mode === "json") {
        const parsed = parseJsonRoot(field.raw, codec.root);
        if (!parsed.ok) {
          field.error = parsed.error;
          throw new Error(parsed.error);
        }
        field.error = "";
        return parsed.value as J;
      }
      try {
        const value = codec.serialize(field.form);
        field.error = "";
        return value;
      } catch (error) {
        field.error = errorMessage(error);
        throw error;
      }
    },
    validate(): Record<string, string> {
      if (field.mode === "json") {
        const parsed = parseJsonRoot(field.raw, codec.root);
        if (!parsed.ok) {
          field.error = parsed.error;
          return { __json: parsed.error };
        }
        const parsedForm = codec.parse(parsed.value);
        const errors = codec.validate ? codec.validate(parsedForm) : {};
        const messages = Object.values(errors);
        field.error = messages.length ? messages[0] : "";
        return errors;
      }
      return codec.validate ? codec.validate(field.form) : {};
    },
  }) as unknown as JsonFieldController<F, J>;
  return field;
}

// ---------- Key/value object editor ----------

export type KeyValueType = "string" | "number" | "boolean";

export interface KeyValueRow {
  id: string;
  key: string;
  type: KeyValueType;
  /** Strings and numbers are edited as text; booleans use a boolean value. */
  value: string | boolean;
}

export interface KeyValueState {
  rows: KeyValueRow[];
  unknown: JsonObject;
}

export interface KeyValueRowError {
  key?: string;
  value?: string;
}

export interface KeyValueValidationOptions {
  allowedTypes?: KeyValueType[];
  requireValue?: boolean;
  validateKey?: (key: string) => string | null;
  validateValue?: (value: string | boolean, row: KeyValueRow) => string | null;
}

export function keyValueRowErrors(
  rows: KeyValueRow[],
  opts: KeyValueValidationOptions = {},
): Record<string, KeyValueRowError> {
  const errors: Record<string, KeyValueRowError> = {};
  const keyCounts = new Map<string, number>();
  for (const row of rows) {
    if (row.key.trim() !== "") {
      keyCounts.set(row.key, (keyCounts.get(row.key) || 0) + 1);
    }
  }
  for (const row of rows) {
    const err: KeyValueRowError = {};
    if (row.key.trim() === "") {
      err.key = t("forms.keyRequired");
    } else if (opts.validateKey) {
      const message = opts.validateKey(row.key);
      if (message) err.key = message;
    }
    if ((keyCounts.get(row.key) || 0) > 1) {
      err.key = t("forms.duplicateKey", { key: row.key });
    }
    if (opts.allowedTypes && !opts.allowedTypes.includes(row.type)) {
      err.value = t("forms.invalidNumber");
    }
    if (row.type === "number") {
      const s = String(row.value ?? "").trim();
      if (s === "" || !Number.isFinite(Number(s))) err.value = t("forms.invalidNumber");
    } else if (row.type === "string") {
      if (opts.requireValue && String(row.value ?? "").trim() === "") {
        err.value = t("forms.valueRequired");
      }
    }
    if (opts.validateValue) {
      const message = opts.validateValue(row.value, row);
      if (message) err.value = message;
    }
    if (err.key || err.value) errors[row.id] = err;
  }
  return errors;
}

export function joinRowError(err: KeyValueRowError): string {
  return [err.key, err.value].filter(Boolean).join("; ");
}

export function keyValueFromJson(
  value: unknown,
  opts: { stringOnly?: boolean } = {},
): KeyValueState {
  const state: KeyValueState = { rows: [], unknown: {} };
  if (!isPlainObject(value)) return state;
  const allowed: KeyValueType[] = opts.stringOnly
    ? ["string"]
    : ["string", "number", "boolean"];
  for (const [key, raw] of Object.entries(value)) {
    if (typeof raw === "string") {
      state.rows.push({ id: newRowId(), key, type: "string", value: raw });
    } else if (typeof raw === "boolean" && allowed.includes("boolean")) {
      state.rows.push({ id: newRowId(), key, type: "boolean", value: raw });
    } else if (typeof raw === "number" && allowed.includes("number")) {
      state.rows.push({ id: newRowId(), key, type: "number", value: String(raw) });
    } else {
      state.unknown[key] = cloneJson(raw);
    }
  }
  return state;
}

export function serializeKeyValueState(state: KeyValueState): JsonObject {
  const out = cloneJson(state.unknown);
  const seen = new Set<string>();
  for (const row of state.rows) {
    const key = row.key;
    const valueIsBlank =
      row.type === "boolean" ? !row.value : String(row.value ?? "").trim() === "";
    if (key.trim() === "") {
      if (valueIsBlank) continue;
      throw new Error(t("forms.keyRequired"));
    }
    if (seen.has(key)) throw new Error(t("forms.duplicateKey", { key }));
    seen.add(key);
    if (row.type === "number") {
      const s = String(row.value ?? "").trim();
      const n = Number(s);
      if (s === "" || !Number.isFinite(n)) throw new Error(t("forms.invalidNumber"));
      out[key] = n;
    } else if (row.type === "boolean") {
      out[key] =
        typeof row.value === "boolean" ? row.value : String(row.value).toLowerCase() === "true";
    } else {
      out[key] = String(row.value ?? "");
    }
  }
  return out;
}

export interface KeyValueCodecOptions {
  stringOnly?: boolean;
  requireValue?: boolean;
  validateKey?: (key: string) => string | null;
  validateValue?: (value: string | boolean, row: KeyValueRow) => string | null;
  validateUnknown?: (unknown: JsonObject) => string | null;
}

export function createKeyValueCodec(
  opts: KeyValueCodecOptions = {},
): JsonCodec<KeyValueState, JsonObject> {
  return {
    root: "object",
    parse: (value) => keyValueFromJson(value, { stringOnly: opts.stringOnly }),
    serialize: (form) => serializeKeyValueState(form),
    validate: (form) => {
      const rows = keyValueRowErrors(form.rows, {
        allowedTypes: opts.stringOnly ? ["string"] : undefined,
        requireValue: opts.requireValue,
        validateKey: opts.validateKey,
        validateValue: opts.validateValue,
      });
      const out: Record<string, string> = {};
      for (const [id, err] of Object.entries(rows)) out[id] = joinRowError(err);
      if (opts.validateUnknown) {
        const message = opts.validateUnknown(form.unknown);
        if (message) out.__unknown__ = message;
      }
      return out;
    },
  };
}

export const headersCodec: JsonCodec<KeyValueState, JsonObject> = createKeyValueCodec({
  stringOnly: true,
  validateKey: headerNameError,
  validateValue: headerValueError,
  validateUnknown: validateHeadersUnknown,
});

export const modelMappingCodec: JsonCodec<KeyValueState, JsonObject> = createKeyValueCodec({
  stringOnly: true,
  requireValue: true,
  validateValue: nonEmptyStringError,
  validateUnknown: validateModelMappingUnknown,
});

export const taskHeadersCodec: JsonCodec<KeyValueState, JsonObject> = headersCodec;

// ---------- String list helpers (unknown array elements preserved in place) ----------

export interface StringListExtra {
  /** Number of string items that appeared before this unknown element. */
  after: number;
  value: unknown;
}

export interface StringListState {
  items: string[];
  extras: StringListExtra[];
}

export function splitStringList(value: unknown): StringListState {
  const state: StringListState = { items: [], extras: [] };
  if (!Array.isArray(value)) return state;
  for (const item of value) {
    if (typeof item === "string") state.items.push(item);
    else state.extras.push({ after: state.items.length, value: cloneJson(item) });
  }
  return state;
}

export function joinStringList(state: StringListState): unknown[] {
  const out: unknown[] = [];
  const total = state.items.length;
  for (let index = 0; index <= total; index += 1) {
    for (const extra of state.extras) {
      const pos = Math.min(Math.max(0, extra.after), total);
      if (pos === index) out.push(cloneJson(extra.value));
    }
    if (index < total) out.push(state.items[index]);
  }
  return out;
}

export function stringListErrors(items: string[]): string | null {
  if (items.some((item) => item.trim() === "")) return t("forms.valueRequired");
  return null;
}

// ---------- Capabilities ----------

export const CAPABILITY_BOOL_KEYS = [
  "streaming",
  "tools",
  "json_mode",
  "json_schema",
  "reasoning",
  "vision",
  "websocket",
  "native_compaction",
] as const;

export type CapabilityBoolKey = (typeof CAPABILITY_BOOL_KEYS)[number];

export const CAPABILITY_DEFAULTS: Record<CapabilityBoolKey, boolean> = {
  streaming: true,
  tools: true,
  json_mode: true,
  json_schema: false,
  reasoning: false,
  vision: false,
  websocket: false,
  native_compaction: false,
};

export interface CapabilitiesForm {
  streaming: boolean;
  tools: boolean;
  json_mode: boolean;
  json_schema: boolean;
  reasoning: boolean;
  vision: boolean;
  websocket: boolean;
  native_compaction: boolean;
  max_context_tokens: string;
  models: string[];
  modelsExtras: StringListExtra[];
  unknown: JsonObject;
}

export function defaultCapabilitiesForm(): CapabilitiesForm {
  return {
    streaming: CAPABILITY_DEFAULTS.streaming,
    tools: CAPABILITY_DEFAULTS.tools,
    json_mode: CAPABILITY_DEFAULTS.json_mode,
    json_schema: CAPABILITY_DEFAULTS.json_schema,
    reasoning: CAPABILITY_DEFAULTS.reasoning,
    vision: CAPABILITY_DEFAULTS.vision,
    websocket: CAPABILITY_DEFAULTS.websocket,
    native_compaction: CAPABILITY_DEFAULTS.native_compaction,
    max_context_tokens: "0",
    models: [],
    modelsExtras: [],
    unknown: {},
  };
}

function capabilityBool(obj: JsonObject, key: string, alias: string | null, fallback: boolean): boolean {
  if (hasOwn(obj, key) && typeof obj[key] === "boolean") return obj[key] as boolean;
  if (alias && hasOwn(obj, alias) && typeof obj[alias] === "boolean") return obj[alias] as boolean;
  return fallback;
}

const CAPABILITY_KNOWN_KEYS = new Set<string>([
  ...CAPABILITY_BOOL_KEYS,
  "stream",
  "max_context_tokens",
  "models",
]);

export function capabilitiesFromJson(value: unknown): CapabilitiesForm {
  const form = defaultCapabilitiesForm();
  if (!isPlainObject(value)) return form;
  form.streaming = capabilityBool(value, "streaming", "stream", CAPABILITY_DEFAULTS.streaming);
  for (const key of CAPABILITY_BOOL_KEYS) {
    if (key === "streaming") continue;
    if (hasOwn(value, key) && typeof value[key] === "boolean") {
      form[key] = value[key] as boolean;
    }
  }
  for (const [key, raw] of Object.entries(value)) {
    if (key === "stream" || key === "streaming") {
      if (typeof raw !== "boolean") form.unknown[key] = cloneJson(raw);
      continue;
    }
    if ((CAPABILITY_BOOL_KEYS as readonly string[]).includes(key)) {
      if (typeof raw !== "boolean") form.unknown[key] = cloneJson(raw);
      continue;
    }
    if (key === "max_context_tokens") {
      const s = numberToInput(raw);
      if (s !== null) form.max_context_tokens = s;
      else form.unknown[key] = cloneJson(raw);
      continue;
    }
    if (key === "models") {
      if (Array.isArray(raw)) {
        const list = splitStringList(raw);
        form.models = list.items;
        form.modelsExtras = list.extras;
      } else {
        form.unknown[key] = cloneJson(raw);
      }
      continue;
    }
    if (!CAPABILITY_KNOWN_KEYS.has(key)) form.unknown[key] = cloneJson(raw);
  }
  return form;
}

export function serializeCapabilities(form: CapabilitiesForm): JsonObject {
  const out = cloneJson(form.unknown);
  for (const key of CAPABILITY_BOOL_KEYS) {
    if (form[key] !== CAPABILITY_DEFAULTS[key]) out[key] = form[key];
  }
  const maxText = String(form.max_context_tokens ?? "").trim();
  if (maxText !== "") {
    const n = Number(maxText);
    if (!Number.isFinite(n) || !Number.isInteger(n) || n < 0) {
      throw new Error(t("forms.integerMin", { min: 0 }));
    }
    if (n !== 0) out.max_context_tokens = n;
  }
  const models = joinStringList({ items: form.models, extras: form.modelsExtras });
  if (models.length > 0) out.models = models;
  return out;
}

export function validateCapabilities(form: CapabilitiesForm): Record<string, string> {
  const out: Record<string, string> = {};
  const maxErr = integerError(form.max_context_tokens, 0);
  if (maxErr) out.max_context_tokens = maxErr;
  if (form.models.some((model) => model.trim() === "")) {
    out.models = t("forms.modelNameRequired");
  }
  return out;
}

export const capabilitiesCodec: JsonCodec<CapabilitiesForm, JsonObject> = {
  root: "object",
  parse: capabilitiesFromJson,
  serialize: serializeCapabilities,
  validate: validateCapabilities,
};

// ---------- Timeouts ----------

export const TIMEOUT_KEYS = ["connect_ms", "ttft_ms", "idle_ms", "total_ms"] as const;
export type TimeoutKey = (typeof TIMEOUT_KEYS)[number];

export interface TimeoutsForm {
  connect_ms: string;
  ttft_ms: string;
  idle_ms: string;
  total_ms: string;
  unknown: JsonObject;
}

export function defaultTimeoutsForm(): TimeoutsForm {
  return { connect_ms: "", ttft_ms: "", idle_ms: "", total_ms: "", unknown: {} };
}

export function timeoutsFromJson(value: unknown): TimeoutsForm {
  const form = defaultTimeoutsForm();
  if (!isPlainObject(value)) return form;
  for (const [key, raw] of Object.entries(value)) {
    if ((TIMEOUT_KEYS as readonly string[]).includes(key)) {
      const s = numberToInput(raw);
      if (s !== null) form[key as TimeoutKey] = s;
      else form.unknown[key] = cloneJson(raw);
    } else {
      form.unknown[key] = cloneJson(raw);
    }
  }
  return form;
}

export function serializeTimeouts(form: TimeoutsForm): JsonObject {
  const out = cloneJson(form.unknown);
  for (const key of TIMEOUT_KEYS) {
    const text = String(form[key] ?? "").trim();
    if (!text) continue;
    const err = integerError(text, 0, 86_400_000);
    if (err) throw new Error(err);
    out[key] = Number(text);
  }
  return out;
}

export function validateTimeouts(form: TimeoutsForm): Record<string, string> {
  const out: Record<string, string> = {};
  for (const key of TIMEOUT_KEYS) {
    const err = integerError(form[key], 0, 86_400_000);
    if (err) out[key] = err;
  }
  return out;
}

export const timeoutsCodec: JsonCodec<TimeoutsForm, JsonObject> = {
  root: "object",
  parse: timeoutsFromJson,
  serialize: serializeTimeouts,
  validate: validateTimeouts,
};

// ---------- Retry ----------

export interface RetryForm {
  max_attempts: string;
  backoff_ms: string;
  backoff_multiplier: string;
  max_backoff_ms: string;
  unknown: JsonObject;
}

export function defaultRetryForm(): RetryForm {
  return {
    max_attempts: "",
    backoff_ms: "",
    backoff_multiplier: "",
    max_backoff_ms: "",
    unknown: {},
  };
}

const RETRY_KEYS = ["max_attempts", "backoff_ms", "backoff_multiplier", "max_backoff_ms"] as const;
type RetryKey = (typeof RETRY_KEYS)[number];

export function retryFromJson(value: unknown): RetryForm {
  const form = defaultRetryForm();
  if (!isPlainObject(value)) return form;
  for (const [key, raw] of Object.entries(value)) {
    if ((RETRY_KEYS as readonly string[]).includes(key)) {
      const s = numberToInput(raw);
      if (s !== null) form[key as RetryKey] = s;
      else form.unknown[key] = cloneJson(raw);
    } else {
      form.unknown[key] = cloneJson(raw);
    }
  }
  return form;
}

export function serializeRetry(form: RetryForm): JsonObject {
  const out = cloneJson(form.unknown);
  const specs: Array<{ key: RetryKey; min: number; max: number; integer: boolean }> = [
    { key: "max_attempts", min: 1, max: 20, integer: true },
    { key: "backoff_ms", min: 0, max: 600_000, integer: true },
    { key: "backoff_multiplier", min: 1, max: 10, integer: false },
    { key: "max_backoff_ms", min: 0, max: 600_000, integer: true },
  ];
  for (const spec of specs) {
    const text = String(form[spec.key] ?? "").trim();
    if (!text) continue;
    const err = spec.integer
      ? integerError(text, spec.min, spec.max)
      : numberRangeError(text, spec.min, spec.max);
    if (err) throw new Error(err);
    out[spec.key] = Number(text);
  }
  return out;
}

export function validateRetry(form: RetryForm): Record<string, string> {
  const out: Record<string, string> = {};
  const checks: Array<[RetryKey, string | null]> = [
    ["max_attempts", integerError(form.max_attempts, 1, 20)],
    ["backoff_ms", integerError(form.backoff_ms, 0, 600_000)],
    ["backoff_multiplier", numberRangeError(form.backoff_multiplier, 1, 10)],
    ["max_backoff_ms", integerError(form.max_backoff_ms, 0, 600_000)],
  ];
  for (const [key, err] of checks) {
    if (err) out[key] = err;
  }
  return out;
}

export const retryCodec: JsonCodec<RetryForm, JsonObject> = {
  root: "object",
  parse: retryFromJson,
  serialize: serializeRetry,
  validate: validateRetry,
};

// ---------- Compaction (layer override) ----------

export const COMPACTION_INT_KEYS = [
  "max_items",
  "keep_recent_items",
  "summary_max_chars",
  "pack_item_max_chars",
  "pack_total_max_chars",
  "cache_ttl_hours",
  "summary_timeout_ms",
  "compact_timeout_ms",
  "max_rounds",
] as const;
export type CompactionIntKey = (typeof COMPACTION_INT_KEYS)[number];

export const COMPACTION_INT_RANGES: Record<CompactionIntKey, [number, number]> = {
  max_items: [2, 100_000],
  keep_recent_items: [0, 99_999],
  summary_max_chars: [16, 1_000_000],
  pack_item_max_chars: [16, 1_000_000],
  pack_total_max_chars: [16, 10_000_000],
  cache_ttl_hours: [1, 876_000],
  summary_timeout_ms: [100, 600_000],
  compact_timeout_ms: [100, 600_000],
  max_rounds: [1, 64],
};

export const COMPACTION_BOOL_KEYS = [
  "native_trigger_enabled",
  "compact_endpoint_enabled",
  "summary_enabled",
  "pack_enabled",
] as const;
export type CompactionBoolKey = (typeof COMPACTION_BOOL_KEYS)[number];
export type TriState = "inherit" | "true" | "false";

export const COMPACTION_STRING_KEYS = [
  "compact_endpoint_path",
  "compact_endpoint_provider",
  "summary_model",
  "summary_provider",
  "summary_prompt",
] as const;
export type CompactionStringKey = (typeof COMPACTION_STRING_KEYS)[number];

export interface CompactionForm {
  max_items: string;
  keep_recent_items: string;
  native_trigger_enabled: TriState;
  compact_endpoint_enabled: TriState;
  compact_endpoint_path: string;
  compact_endpoint_provider: string;
  summary_enabled: TriState;
  summary_model: string;
  summary_provider: string;
  summary_prompt: string;
  summary_max_chars: string;
  pack_enabled: TriState;
  pack_item_max_chars: string;
  pack_total_max_chars: string;
  cache_ttl_hours: string;
  summary_timeout_ms: string;
  compact_timeout_ms: string;
  max_rounds: string;
  unknown: JsonObject;
  presentEmpty: Record<string, boolean>;
}

export function defaultCompactionForm(): CompactionForm {
  return {
    max_items: "",
    keep_recent_items: "",
    native_trigger_enabled: "inherit",
    compact_endpoint_enabled: "inherit",
    compact_endpoint_path: "",
    compact_endpoint_provider: "",
    summary_enabled: "inherit",
    summary_model: "",
    summary_provider: "",
    summary_prompt: "",
    summary_max_chars: "",
    pack_enabled: "inherit",
    pack_item_max_chars: "",
    pack_total_max_chars: "",
    cache_ttl_hours: "",
    summary_timeout_ms: "",
    compact_timeout_ms: "",
    max_rounds: "",
    unknown: {},
    presentEmpty: {},
  };
}

const COMPACTION_KNOWN = new Set<string>([
  ...COMPACTION_INT_KEYS,
  ...COMPACTION_BOOL_KEYS,
  ...COMPACTION_STRING_KEYS,
]);

export function compactionFromJson(value: unknown): CompactionForm {
  const form = defaultCompactionForm();
  if (!isPlainObject(value)) return form;
  for (const [key, raw] of Object.entries(value)) {
    if (!COMPACTION_KNOWN.has(key)) {
      form.unknown[key] = cloneJson(raw);
      continue;
    }
    if (key in COMPACTION_INT_RANGES) {
      const s = numberToInput(raw);
      if (s !== null) (form as unknown as Record<string, unknown>)[key] = s;
      else form.unknown[key] = cloneJson(raw);
    } else if ((COMPACTION_BOOL_KEYS as readonly string[]).includes(key)) {
      if (typeof raw === "boolean") {
        (form as unknown as Record<string, unknown>)[key] = raw ? "true" : "false";
      } else {
        form.unknown[key] = cloneJson(raw);
      }
    } else if ((COMPACTION_STRING_KEYS as readonly string[]).includes(key)) {
      if (typeof raw === "string") {
        if (raw === "") form.presentEmpty[key] = true;
        (form as unknown as Record<string, unknown>)[key] = raw;
      } else {
        form.unknown[key] = cloneJson(raw);
      }
    }
  }
  return form;
}

export function serializeCompaction(form: CompactionForm): JsonObject {
  const out = cloneJson(form.unknown);
  for (const key of COMPACTION_INT_KEYS) {
    const text = String(form[key] ?? "").trim();
    if (!text) continue;
    const [min, max] = COMPACTION_INT_RANGES[key];
    const err = integerError(text, min, max);
    if (err) throw new Error(err);
    out[key] = Number(text);
  }
  for (const key of COMPACTION_BOOL_KEYS) {
    if (form[key] === "true") out[key] = true;
    else if (form[key] === "false") out[key] = false;
  }
  for (const key of COMPACTION_STRING_KEYS) {
    const value = form[key];
    if (value !== "") out[key] = value;
    else if (form.presentEmpty[key]) out[key] = "";
  }
  return out;
}

export function validateCompaction(form: CompactionForm): Record<string, string> {
  const out: Record<string, string> = {};
  for (const key of COMPACTION_INT_KEYS) {
    const [min, max] = COMPACTION_INT_RANGES[key];
    const err = integerError(form[key], min, max);
    if (err) out[key] = err;
  }
  const maxText = String(form.max_items ?? "").trim();
  const keepText = String(form.keep_recent_items ?? "").trim();
  if (maxText && keepText && !out.max_items && !out.keep_recent_items) {
    if (Number(keepText) >= Number(maxText)) {
      out.keep_recent_items = t("forms.compactionKeepLess");
    }
  }
  return out;
}

// ---------- Provider layer config ----------

export interface LayerConfigForm {
  headers: KeyValueState;
  capabilities: CapabilitiesForm;
  model_mapping: KeyValueState;
  timeouts: TimeoutsForm;
  retry: RetryForm;
  compaction: CompactionForm;
  present: Record<"headers" | "capabilities" | "model_mapping" | "timeouts" | "retry" | "compaction", boolean>;
  unknown: JsonObject;
}

export function defaultLayerConfigForm(): LayerConfigForm {
  return {
    headers: { rows: [], unknown: {} },
    capabilities: defaultCapabilitiesForm(),
    model_mapping: { rows: [], unknown: {} },
    timeouts: defaultTimeoutsForm(),
    retry: defaultRetryForm(),
    compaction: defaultCompactionForm(),
    present: {
      headers: false,
      capabilities: false,
      model_mapping: false,
      timeouts: false,
      retry: false,
      compaction: false,
    },
    unknown: {},
  };
}

export function layerConfigFromJson(value: unknown): LayerConfigForm {
  const form = defaultLayerConfigForm();
  if (!isPlainObject(value)) return form;
  for (const [key, raw] of Object.entries(value)) {
    switch (key) {
      case "headers":
        if (isPlainObject(raw)) {
          form.present.headers = true;
          form.headers = keyValueFromJson(raw, { stringOnly: true });
        } else {
          form.unknown[key] = cloneJson(raw);
        }
        break;
      case "capabilities":
        if (isPlainObject(raw)) {
          form.present.capabilities = true;
          form.capabilities = capabilitiesFromJson(raw);
        } else {
          form.unknown[key] = cloneJson(raw);
        }
        break;
      case "model_mapping":
        if (isPlainObject(raw)) {
          form.present.model_mapping = true;
          form.model_mapping = keyValueFromJson(raw, { stringOnly: true });
        } else {
          form.unknown[key] = cloneJson(raw);
        }
        break;
      case "timeouts":
        if (isPlainObject(raw)) {
          form.present.timeouts = true;
          form.timeouts = timeoutsFromJson(raw);
        } else {
          form.unknown[key] = cloneJson(raw);
        }
        break;
      case "retry":
        if (isPlainObject(raw)) {
          form.present.retry = true;
          form.retry = retryFromJson(raw);
        } else {
          form.unknown[key] = cloneJson(raw);
        }
        break;
      case "compaction":
        if (isPlainObject(raw)) {
          form.present.compaction = true;
          form.compaction = compactionFromJson(raw);
        } else {
          form.unknown[key] = cloneJson(raw);
        }
        break;
      default:
        form.unknown[key] = cloneJson(raw);
        break;
    }
  }
  return form;
}

export function serializeLayerConfig(form: LayerConfigForm): JsonObject {
  const out = cloneJson(form.unknown);
  const include = (key: keyof LayerConfigForm["present"], obj: JsonObject): void => {
    if (form.present[key] || Object.keys(obj).length > 0) out[key] = obj;
  };
  include("headers", serializeKeyValueState(form.headers));
  include("capabilities", serializeCapabilities(form.capabilities));
  include("model_mapping", serializeKeyValueState(form.model_mapping));
  include("timeouts", serializeTimeouts(form.timeouts));
  include("retry", serializeRetry(form.retry));
  include("compaction", serializeCompaction(form.compaction));
  return out;
}

export function validateLayerConfig(form: LayerConfigForm): Record<string, string> {
  const out: Record<string, string> = {};
  const headerRows = keyValueRowErrors(form.headers.rows, {
    allowedTypes: ["string"],
    validateKey: headerNameError,
    validateValue: headerValueError,
  });
  for (const [id, err] of Object.entries(headerRows)) out[`headers.${id}`] = joinRowError(err);
  const headerUnknown = validateHeadersUnknown(form.headers.unknown);
  if (headerUnknown) out["headers.__unknown__"] = headerUnknown;

  const mappingRows = keyValueRowErrors(form.model_mapping.rows, {
    allowedTypes: ["string"],
    requireValue: true,
    validateValue: nonEmptyStringError,
  });
  for (const [id, err] of Object.entries(mappingRows)) {
    out[`model_mapping.${id}`] = joinRowError(err);
  }
  const mappingUnknown = validateModelMappingUnknown(form.model_mapping.unknown);
  if (mappingUnknown) out["model_mapping.__unknown__"] = mappingUnknown;

  for (const [key, message] of Object.entries(validateCapabilities(form.capabilities))) {
    out[`capabilities.${key}`] = message;
  }
  for (const [key, message] of Object.entries(validateTimeouts(form.timeouts))) {
    out[`timeouts.${key}`] = message;
  }
  for (const [key, message] of Object.entries(validateRetry(form.retry))) {
    out[`retry.${key}`] = message;
  }
  for (const [key, message] of Object.entries(validateCompaction(form.compaction))) {
    out[`compaction.${key}`] = message;
  }
  return out;
}

export const layerConfigCodec: JsonCodec<LayerConfigForm, JsonObject> = {
  root: "object",
  parse: layerConfigFromJson,
  serialize: serializeLayerConfig,
  validate: validateLayerConfig,
};

// ---------- Model list (strings + mapped objects, unknown entries preserved) ----------

export const MODEL_NAME_KEYS = ["name", "model", "id", "alias"] as const;
export const MODEL_UPSTREAM_KEYS = ["upstream", "upstream_model", "target", "to"] as const;

export interface ModelEntryState {
  id: string;
  kind: "string" | "object" | "unknown";
  /** String entry value. */
  name: string;
  /** Object entry fields. */
  nameKey: string;
  nameValue: string;
  upstreamKey: string;
  upstreamValue: string;
  upstreamPresent: boolean;
  shorthand: boolean;
  extras: JsonObject;
  raw: unknown;
}

export function newStringModelEntry(name = ""): ModelEntryState {
  return {
    id: newRowId(),
    kind: "string",
    name,
    nameKey: "",
    nameValue: "",
    upstreamKey: "",
    upstreamValue: "",
    upstreamPresent: false,
    shorthand: false,
    extras: {},
    raw: undefined,
  };
}

export function newObjectModelEntry(): ModelEntryState {
  return {
    id: newRowId(),
    kind: "object",
    name: "",
    nameKey: "name",
    nameValue: "",
    upstreamKey: "upstream",
    upstreamValue: "",
    upstreamPresent: false,
    shorthand: false,
    extras: {},
    raw: undefined,
  };
}

function newUnknownModelEntry(raw: unknown): ModelEntryState {
  return {
    id: newRowId(),
    kind: "unknown",
    name: "",
    nameKey: "",
    nameValue: "",
    upstreamKey: "",
    upstreamValue: "",
    upstreamPresent: false,
    shorthand: false,
    extras: {},
    raw: cloneJson(raw),
  };
}

function modelEntryFromValue(value: unknown): ModelEntryState {
  if (typeof value === "string") return newStringModelEntry(value);
  if (!isPlainObject(value)) return newUnknownModelEntry(value);

  let nameKey = "";
  let nameValue = "";
  for (const key of MODEL_NAME_KEYS) {
    if (hasOwn(value, key) && typeof value[key] === "string" && (value[key] as string).trim() !== "") {
      nameKey = key;
      nameValue = value[key] as string;
      break;
    }
  }
  if (!nameKey) {
    for (const key of MODEL_NAME_KEYS) {
      if (hasOwn(value, key) && typeof value[key] === "string") {
        nameKey = key;
        nameValue = value[key] as string;
        break;
      }
    }
  }
  if (!nameKey) {
    const keys = Object.keys(value);
    if (keys.length === 1 && typeof value[keys[0]] === "string") {
      const entry = newObjectModelEntry();
      entry.shorthand = true;
      entry.nameValue = keys[0];
      entry.upstreamValue = value[keys[0]] as string;
      entry.upstreamPresent = true;
      return entry;
    }
    return newUnknownModelEntry(value);
  }

  let upstreamKey = "";
  let upstreamValue = "";
  let upstreamPresent = false;
  for (const key of MODEL_UPSTREAM_KEYS) {
    if (hasOwn(value, key) && typeof value[key] === "string" && (value[key] as string).trim() !== "") {
      upstreamKey = key;
      upstreamValue = value[key] as string;
      upstreamPresent = true;
      break;
    }
  }
  if (!upstreamKey && !upstreamPresent) {
    for (const key of MODEL_UPSTREAM_KEYS) {
      if (hasOwn(value, key) && typeof value[key] === "string") {
        upstreamKey = key;
        upstreamValue = value[key] as string;
        upstreamPresent = true;
        break;
      }
    }
  }

  const extras: JsonObject = {};
  for (const [key, raw] of Object.entries(value)) {
    if (key === nameKey || (upstreamKey && key === upstreamKey)) continue;
    extras[key] = cloneJson(raw);
  }

  return {
    id: newRowId(),
    kind: "object",
    name: "",
    nameKey,
    nameValue,
    upstreamKey,
    upstreamValue,
    upstreamPresent,
    shorthand: false,
    extras,
    raw: undefined,
  };
}

export function modelEntriesFromJson(value: unknown): ModelEntryState[] {
  if (value === null || value === undefined) return [];
  if (!Array.isArray(value)) return [newUnknownModelEntry(value)];
  return value.map(modelEntryFromValue);
}

export function modelEntriesToJson(entries: ModelEntryState[]): unknown[] {
  return entries.map((entry) => {
    if (entry.kind === "string") return entry.name;
    if (entry.kind === "unknown") return cloneJson(entry.raw);
    if (entry.shorthand) return { [entry.nameValue]: entry.upstreamValue };
    const out = cloneJson(entry.extras);
    out[entry.nameKey || "name"] = entry.nameValue;
    if (entry.upstreamPresent || entry.upstreamValue !== "") {
      out[entry.upstreamKey || "upstream"] = entry.upstreamValue;
    }
    return out;
  });
}

export function validateModelEntries(entries: ModelEntryState[]): Record<string, string> {
  const out: Record<string, string> = {};
  for (const entry of entries) {
    if (entry.kind === "string" && entry.name.trim() === "") {
      out[entry.id] = t("forms.modelNameRequired");
    } else if (entry.kind === "object" && entry.nameValue.trim() === "") {
      out[entry.id] = t("forms.modelNameRequired");
    }
  }
  return out;
}

export const modelsCodec: JsonCodec<ModelEntryState[], unknown[]> = {
  root: "array",
  parse: modelEntriesFromJson,
  serialize: modelEntriesToJson,
  validate: validateModelEntries,
};

// ---------- Routing policy config ----------

export const ROUTING_LIST_KEYS = [
  "allowed_protocols",
  "allowed_accounts",
  "exclude_accounts",
] as const;
export type RoutingListKey = (typeof ROUTING_LIST_KEYS)[number];

export interface RoutingConfigForm {
  allowed_protocols: StringListState;
  allowed_accounts: StringListState;
  exclude_accounts: StringListState;
  present: Record<RoutingListKey, boolean>;
  unknown: JsonObject;
}

export function defaultRoutingConfigForm(): RoutingConfigForm {
  return {
    allowed_protocols: { items: [], extras: [] },
    allowed_accounts: { items: [], extras: [] },
    exclude_accounts: { items: [], extras: [] },
    present: { allowed_protocols: false, allowed_accounts: false, exclude_accounts: false },
    unknown: {},
  };
}

export function routingConfigFromJson(value: unknown): RoutingConfigForm {
  const form = defaultRoutingConfigForm();
  if (!isPlainObject(value)) return form;
  for (const [key, raw] of Object.entries(value)) {
    if ((ROUTING_LIST_KEYS as readonly string[]).includes(key)) {
      if (Array.isArray(raw)) {
        form[key as RoutingListKey] = splitStringList(raw);
        form.present[key as RoutingListKey] = true;
      } else {
        form.unknown[key] = cloneJson(raw);
      }
    } else {
      form.unknown[key] = cloneJson(raw);
    }
  }
  return form;
}

export function serializeRoutingConfig(form: RoutingConfigForm): JsonObject {
  const out = cloneJson(form.unknown);
  for (const key of ROUTING_LIST_KEYS) {
    const state = form[key];
    if (form.present[key] || state.items.length > 0 || state.extras.length > 0) {
      out[key] = joinStringList(state);
    }
  }
  return out;
}

export function validateRoutingConfig(form: RoutingConfigForm): Record<string, string> {
  const out: Record<string, string> = {};
  for (const key of ROUTING_LIST_KEYS) {
    const err = stringListErrors(form[key].items);
    if (err) out[key] = err;
  }
  return out;
}

export const routingConfigCodec: JsonCodec<RoutingConfigForm, JsonObject> = {
  root: "object",
  parse: routingConfigFromJson,
  serialize: serializeRoutingConfig,
  validate: validateRoutingConfig,
};

// ---------- Provider task_config (check-in / balance) ----------

export type TaskType = "checkin" | "balance";

export interface TaskActionForm {
  present: boolean;
  enabled: boolean;
  enabledPresent: boolean;
  interval_minutes: string;
  url: string;
  method: string;
  headers: KeyValueState;
  headersPresent: boolean;
  bodyKind: "none" | "string" | "object" | "preserved";
  bodyText: string;
  bodyRows: KeyValueState;
  bodyRaw: unknown;
  response_path: string;
  scale: string;
  currency: string;
  unknown: JsonObject;
  presentEmpty: Record<string, boolean>;
}

export interface TaskConfigForm {
  shape: "flat" | "sidecar";
  sidecarPresent: boolean;
  sidecarUnknown: JsonObject;
  checkin: TaskActionForm;
  balance: TaskActionForm;
  unknown: JsonObject;
}

export function defaultTaskActionForm(): TaskActionForm {
  return {
    present: false,
    enabled: false,
    enabledPresent: false,
    interval_minutes: "",
    url: "",
    method: "",
    headers: { rows: [], unknown: {} },
    headersPresent: false,
    bodyKind: "none",
    bodyText: "",
    bodyRows: { rows: [], unknown: {} },
    bodyRaw: undefined,
    response_path: "",
    scale: "",
    currency: "",
    unknown: {},
    presentEmpty: {},
  };
}

export function defaultTaskConfigForm(): TaskConfigForm {
  return {
    shape: "flat",
    sidecarPresent: false,
    sidecarUnknown: {},
    checkin: defaultTaskActionForm(),
    balance: defaultTaskActionForm(),
    unknown: {},
  };
}

const TASK_STRING_FIELDS = ["url", "method", "response_path", "currency"] as const;

function taskActionFromJson(value: unknown): TaskActionForm {
  const action = defaultTaskActionForm();
  if (!isPlainObject(value)) return action;
  action.present = true;
  for (const [key, raw] of Object.entries(value)) {
    switch (key) {
      case "enabled":
        if (typeof raw === "boolean") {
          action.enabled = raw;
          action.enabledPresent = true;
        } else {
          action.unknown[key] = cloneJson(raw);
        }
        break;
      case "interval_minutes": {
        const s = numberToInput(raw);
        if (s !== null) action.interval_minutes = s;
        else action.unknown[key] = cloneJson(raw);
        break;
      }
      case "url":
      case "method":
      case "response_path":
      case "currency":
        if (typeof raw === "string") {
          action[key] = raw;
          if (raw === "") action.presentEmpty[key] = true;
        } else {
          action.unknown[key] = cloneJson(raw);
        }
        break;
      case "headers":
        if (isPlainObject(raw)) {
          action.headers = keyValueFromJson(raw, { stringOnly: true });
          action.headersPresent = true;
        } else {
          action.unknown[key] = cloneJson(raw);
        }
        break;
      case "body":
        if (typeof raw === "string") {
          action.bodyKind = "string";
          action.bodyText = raw;
        } else if (isPlainObject(raw)) {
          action.bodyKind = "object";
          action.bodyRows = keyValueFromJson(raw);
        } else {
          action.bodyKind = "preserved";
          action.bodyRaw = cloneJson(raw);
        }
        break;
      case "scale": {
        const s = numberToInput(raw);
        if (s !== null) action.scale = s;
        else action.unknown[key] = cloneJson(raw);
        break;
      }
      default:
        action.unknown[key] = cloneJson(raw);
        break;
    }
  }
  return action;
}

export function taskActionToJson(action: TaskActionForm): JsonObject {
  const out = cloneJson(action.unknown);
  if (action.enabledPresent || action.enabled) out.enabled = action.enabled;
  const intervalText = String(action.interval_minutes ?? "").trim();
  if (intervalText !== "") {
    const err = integerError(intervalText, 1);
    if (err) throw new Error(err);
    out.interval_minutes = Number(intervalText);
  }
  for (const key of TASK_STRING_FIELDS) {
    const value = action[key];
    if (value !== "" || action.presentEmpty[key]) out[key] = value;
  }
  if (
    action.headersPresent ||
    action.headers.rows.length > 0 ||
    Object.keys(action.headers.unknown).length > 0
  ) {
    out.headers = serializeKeyValueState(action.headers);
  }
  if (action.bodyKind === "string") {
    out.body = action.bodyText;
  } else if (action.bodyKind === "object") {
    out.body = serializeKeyValueState(action.bodyRows);
  } else if (action.bodyKind === "preserved") {
    out.body = cloneJson(action.bodyRaw);
  }
  const scaleText = String(action.scale ?? "").trim();
  if (scaleText !== "") {
    const n = Number(scaleText);
    if (!Number.isFinite(n)) throw new Error(t("forms.finiteNumber"));
    out.scale = n;
  }
  return out;
}

export function validateTaskAction(action: TaskActionForm): Record<string, string> {
  const out: Record<string, string> = {};
  if (action.url !== "") {
    const err = validateUrlValue(action.url, false);
    if (err) out.url = err;
  }
  const intervalErr = integerError(action.interval_minutes, 1);
  if (intervalErr) out.interval_minutes = intervalErr;
  const scaleText = String(action.scale ?? "").trim();
  if (scaleText !== "") {
    const n = Number(scaleText);
    if (!Number.isFinite(n)) out.scale = t("forms.finiteNumber");
  }
  const headerRows = keyValueRowErrors(action.headers.rows, {
    allowedTypes: ["string"],
    validateKey: headerNameError,
    validateValue: headerValueError,
  });
  for (const [id, err] of Object.entries(headerRows)) out[`headers.${id}`] = joinRowError(err);
  const headerUnknown = validateHeadersUnknown(action.headers.unknown);
  if (headerUnknown) out["headers.__unknown__"] = headerUnknown;

  if (action.bodyKind === "object") {
    const bodyRows = keyValueRowErrors(action.bodyRows.rows, {
      allowedTypes: ["string", "number", "boolean"],
    });
    for (const [id, err] of Object.entries(bodyRows)) out[`body.${id}`] = joinRowError(err);
  }
  return out;
}

export function taskConfigFromJson(value: unknown): TaskConfigForm {
  const form = defaultTaskConfigForm();
  if (!isPlainObject(value)) return form;
  const sidecar = value.sidecar;
  if (isPlainObject(sidecar)) {
    form.shape = "sidecar";
    form.sidecarPresent = true;
    for (const [key, raw] of Object.entries(sidecar)) {
      if (key === "checkin" || key === "balance") {
        if (isPlainObject(raw)) form[key] = taskActionFromJson(raw);
        else form.sidecarUnknown[key] = cloneJson(raw);
      } else {
        form.sidecarUnknown[key] = cloneJson(raw);
      }
    }
    for (const [key, raw] of Object.entries(value)) {
      if (key === "sidecar") continue;
      form.unknown[key] = cloneJson(raw);
    }
  } else {
    form.shape = "flat";
    for (const [key, raw] of Object.entries(value)) {
      if (key === "checkin" || key === "balance") {
        if (isPlainObject(raw)) form[key] = taskActionFromJson(raw);
        else form.unknown[key] = cloneJson(raw);
      } else {
        form.unknown[key] = cloneJson(raw);
      }
    }
  }
  return form;
}

export function taskConfigToJson(form: TaskConfigForm): JsonObject {
  const out = cloneJson(form.unknown);
  const actions: Partial<Record<TaskType, JsonObject>> = {};
  for (const type of ["checkin", "balance"] as const) {
    const action = form[type];
    const obj = taskActionToJson(action);
    if (action.present || Object.keys(obj).length > 0) actions[type] = obj;
  }
  if (form.shape === "sidecar") {
    const sidecar = cloneJson(form.sidecarUnknown);
    if (actions.checkin) sidecar.checkin = actions.checkin;
    if (actions.balance) sidecar.balance = actions.balance;
    if (form.sidecarPresent || Object.keys(sidecar).length > 0) out.sidecar = sidecar;
  } else {
    if (actions.checkin) out.checkin = actions.checkin;
    if (actions.balance) out.balance = actions.balance;
  }
  return out;
}

export function validateTaskConfig(form: TaskConfigForm): Record<string, string> {
  const out: Record<string, string> = {};
  for (const type of ["checkin", "balance"] as const) {
    for (const [key, message] of Object.entries(validateTaskAction(form[type]))) {
      out[`${type}.${key}`] = message;
    }
  }
  return out;
}

export const taskConfigCodec: JsonCodec<TaskConfigForm, JsonObject> = {
  root: "object",
  parse: taskConfigFromJson,
  serialize: taskConfigToJson,
  validate: validateTaskConfig,
};

export function firstError(maps: Array<Record<string, string>>): string | null {
  for (const map of maps) {
    for (const message of Object.values(map)) {
      if (message) return message;
    }
  }
  return null;
}
