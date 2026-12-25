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

export function validateUrlValue(value: string): string | null {
  const v = String(value ?? "").trim();
  const message = t("forms.invalidHttpUrl");
  if (!/^https?:\/\//.test(v)) return message;
  try {
    const parsed = new URL(v);
    const allowed = ["http:", "https:"];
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
        try {
          const errors = codec.validate?.(codec.parse(parsed.value)) ?? {};
          field.error = Object.values(errors)[0] ?? "";
          return errors;
        } catch (error) {
          field.error = errorMessage(error);
          return { __json: field.error };
        }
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

export interface ModelMappingRow {
  name: string;
  upstream: string;
  mode: "alias" | "replace";
}

export const modelMappingCodec: JsonCodec<ModelMappingRow[], JsonObject> = {
  root: "object",
  parse(value) {
    if (!isPlainObject(value)) return [];
    return Object.entries(value).map(([name, rule]) => {
      if (typeof rule === "string") return { name, upstream: rule, mode: "alias" };
      if (!isPlainObject(rule) || typeof rule.upstream !== "string" ||
          (rule.mode !== "alias" && rule.mode !== "replace")) {
        throw new Error(t("providers.invalidMapping"));
      }
      return { name, upstream: rule.upstream, mode: rule.mode };
    });
  },
  serialize(rows) {
    return Object.fromEntries(rows.map(({ name, upstream, mode }) => [
      name.trim(), { upstream: upstream.trim(), mode },
    ]));
  },
  validate(rows) {
    const errors: Record<string, string> = {};
    const seen = new Set<string>();
    rows.forEach(({ name, upstream }, index) => {
      const key = name.trim();
      if (!key || !upstream.trim()) errors[index] = t("forms.valueRequired");
      else if (seen.has(key)) errors[index] = t("forms.duplicateKey", { key });
      seen.add(key);
    });
    return errors;
  },
};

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
  "cache_ttl_hours",
  "timeout_ms",
  "max_requests",
] as const;
export type CompactionIntKey = (typeof COMPACTION_INT_KEYS)[number];

export const COMPACTION_INT_RANGES: Record<CompactionIntKey, [number, number]> = {
  max_items: [2, 100_000],
  cache_ttl_hours: [1, 876_000],
  timeout_ms: [100, 600_000],
  max_requests: [0, 2_147_483_647],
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
  "summary_model",
  "summary_provider",
  "summary_prompt",
] as const;
export type CompactionStringKey = (typeof COMPACTION_STRING_KEYS)[number];

export interface CompactionForm {
  max_items: string;
  target_ratio: string;
  max_ratio: string;
  native_trigger_enabled: TriState;
  compact_endpoint_enabled: TriState;
  compact_endpoint_path: string;
  summary_enabled: TriState;
  summary_model: string;
  summary_provider: string;
  summary_prompt: string;
  pack_enabled: TriState;
  cache_ttl_hours: string;
  timeout_ms: string;
  max_requests: string;
  unknown: JsonObject;
  presentEmpty: Record<string, boolean>;
}

export function defaultCompactionForm(): CompactionForm {
  return {
    max_items: "",
    target_ratio: "",
    max_ratio: "",
    native_trigger_enabled: "inherit",
    compact_endpoint_enabled: "inherit",
    compact_endpoint_path: "",
    summary_enabled: "inherit",
    summary_model: "",
    summary_provider: "",
    summary_prompt: "",
    pack_enabled: "inherit",
    cache_ttl_hours: "",
    timeout_ms: "",
    max_requests: "",
    unknown: {},
    presentEmpty: {},
  };
}

export const COMPACTION_RATIOS = ["target_ratio", "max_ratio"] as const;

const COMPACTION_KNOWN = new Set<string>([
  ...COMPACTION_RATIOS,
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
    if (key in COMPACTION_INT_RANGES || key === "target_ratio" || key === "max_ratio") {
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
  for (const key of COMPACTION_RATIOS) {
    const value = String(form[key]).trim();
    if (value === "") continue;
    const ratio = Number(value);
    if (!(ratio > 0 && ratio <= 1)) throw new Error(t("forms.invalidRatio"));
    out[key] = ratio;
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
  for (const key of COMPACTION_RATIOS) {
    const value = String(form[key]).trim();
    if (value && !(Number(value) > 0 && Number(value) <= 1)) out[key] = t("forms.invalidRatio");
  }
  return out;
}

// ---------- Provider layer config ----------

export interface LayerConfigForm {
  headers: KeyValueState;
  timeouts: TimeoutsForm;
  retry: RetryForm;
  compaction: CompactionForm;
  present: Record<"headers" | "timeouts" | "retry" | "compaction", boolean>;
  unknown: JsonObject;
}

export function defaultLayerConfigForm(): LayerConfigForm {
  return {
    headers: { rows: [], unknown: {} },
    timeouts: defaultTimeoutsForm(),
    retry: defaultRetryForm(),
    compaction: defaultCompactionForm(),
    present: {
      headers: false,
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
      case "model_mapping":
        break;
      case "capabilities":
        if (isPlainObject(raw)) {
          const extra = cloneJson(raw);
          delete extra.models;
          delete extra.max_context_tokens;
          if (Object.keys(extra).length) form.unknown[key] = extra;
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

export const modelsCodec: JsonCodec<string[], string[]> = {
  root: "array",
  parse(value) {
    if (!Array.isArray(value) || value.some((item) => typeof item !== "string")) {
      throw new Error(t("providers.modelsArrayRequired"));
    }
    return [...value];
  },
  serialize: (names) => names.map((name) => name.trim()),
  validate(names) {
    const errors: Record<string, string> = {};
    const error = stringListErrors(names);
    if (error) errors.models = error;
    return errors;
  },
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

export type TaskType = "checkin" | "balance" | "telegram";

export type TaskForms = Partial<Record<Exclude<TaskType, "telegram">, Record<string, {
  name: string;
  fields?: Array<{
    name: string;
    label: string;
    type?: "string" | "enum";
    required?: boolean;
    placeholder?: string;
    options?: Array<string | { value: string; label?: string }>;
  }>;
}>>>;

export interface TaskActionForm {
  pluginId: string;
  credentials: Record<string, string>;
  configured: string[];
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

export interface TelegramTaskForm {
  present: boolean;
  enabled: boolean;
  enabledPresent: boolean;
  account: string;
  bot: string;
  command: string;
  buttonText: string;
  interval: string;
  unknown: JsonObject;
  presentEmpty: Record<string, boolean>;
}

export interface TaskConfigForm {
  shape: "flat" | "sidecar";
  sidecarPresent: boolean;
  sidecarUnknown: JsonObject;
  checkin: TaskActionForm;
  balance: TaskActionForm;
  telegram: TelegramTaskForm;
  unknown: JsonObject;
}

export function defaultTaskActionForm(): TaskActionForm {
  return {
    pluginId: "",
    credentials: {},
    configured: [],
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

export function defaultTelegramTaskForm(): TelegramTaskForm {
  return {
    present: false,
    enabled: false,
    enabledPresent: false,
    account: "",
    bot: "",
    command: "",
    buttonText: "",
    interval: "",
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
    telegram: defaultTelegramTaskForm(),
    unknown: {},
  };
}

const TASK_STRING_FIELDS = ["url", "method", "response_path", "currency"] as const;

function taskActionFromJson(value: unknown): TaskActionForm {
  const action = defaultTaskActionForm();
  if (!isPlainObject(value)) return action;
  action.present = true;
  if (typeof value.plugin_id === "string") action.pluginId = value.plugin_id;
  if (Array.isArray(value.configured_credentials))
    action.configured = value.configured_credentials.filter((key): key is string => typeof key === "string");
  for (const [key, raw] of Object.entries(value)) {
    switch (key) {
      case "plugin_id":
      case "configured_credentials":
        break;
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
  if (action.pluginId) {
    out.plugin_id = action.pluginId;
    if (action.configured.length) out.configured_credentials = [...action.configured];
    const entries = Object.entries(action.credentials).filter(([, value]) => value !== "");
    if (entries.length) out.credentials = Object.fromEntries(entries);
  }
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
  if (action.enabled && !action.pluginId && !action.url) out.plugin_id = t("providers.task.select");
  if (action.url !== "") {
    const err = validateUrlValue(action.url);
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

function telegramTaskFromJson(value: unknown): TelegramTaskForm {
  const form = defaultTelegramTaskForm();
  if (!isPlainObject(value)) return form;
  form.present = true;
  for (const [key, raw] of Object.entries(value)) {
    switch (key) {
      case "enabled":
        if (typeof raw === "boolean") {
          form.enabled = raw;
          form.enabledPresent = true;
        } else {
          form.unknown[key] = cloneJson(raw);
        }
        break;
      case "account":
      case "bot":
      case "command":
      case "buttonText":
        if (typeof raw === "string") {
          form[key] = raw;
          if (raw === "") form.presentEmpty[key] = true;
        } else {
          form.unknown[key] = cloneJson(raw);
        }
        break;
      case "interval": {
        const s = numberToInput(raw);
        if (s !== null) form.interval = s;
        else form.unknown[key] = cloneJson(raw);
        break;
      }
      default:
        form.unknown[key] = cloneJson(raw);
        break;
    }
  }
  return form;
}

function telegramTaskToJson(form: TelegramTaskForm): JsonObject {
  const out = cloneJson(form.unknown);
  if (form.enabledPresent || form.enabled) out.enabled = form.enabled;
  for (const key of ["account", "bot", "command", "buttonText"] as const) {
    const value = form[key];
    if (value !== "" || form.presentEmpty[key]) out[key] = value;
  }
  const intervalText = String(form.interval ?? "").trim();
  if (intervalText !== "") {
    const err = integerError(intervalText, 1);
    if (err) throw new Error(err);
    out.interval = Number(intervalText);
  }
  return out;
}

function validateTelegramTask(form: TelegramTaskForm): Record<string, string> {
  const out: Record<string, string> = {};
  if (form.enabled) {
    if (!form.account.trim()) out.account = t("providers.task.telegramAccountRequired");
    if (!form.bot.trim()) out.bot = t("providers.task.telegramBotRequired");
    if (!form.command.trim()) out.command = t("providers.task.telegramCommandRequired");
  }
  const intervalErr = integerError(form.interval, 1);
  if (intervalErr) out.interval = intervalErr;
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
      if (key === "telegram") {
        if (isPlainObject(raw)) form.telegram = telegramTaskFromJson(raw);
        else form.unknown[key] = cloneJson(raw);
      } else {
        form.unknown[key] = cloneJson(raw);
      }
    }
  } else {
    form.shape = "flat";
    for (const [key, raw] of Object.entries(value)) {
      if (key === "checkin" || key === "balance") {
        if (isPlainObject(raw)) form[key] = taskActionFromJson(raw);
        else form.unknown[key] = cloneJson(raw);
      } else if (key === "telegram") {
        if (isPlainObject(raw)) form.telegram = telegramTaskFromJson(raw);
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
  const actions: Partial<Record<Exclude<TaskType, "telegram">, JsonObject>> = {};
  for (const type of ["checkin", "balance"] as const) {
    const action = form[type];
    const obj = taskActionToJson(action);
    if (action.present || Object.keys(obj).length > 0) actions[type] = obj;
  }
  const telegram = telegramTaskToJson(form.telegram);
  if (form.shape === "sidecar") {
    const sidecar = cloneJson(form.sidecarUnknown);
    if (actions.checkin) sidecar.checkin = actions.checkin;
    if (actions.balance) sidecar.balance = actions.balance;
    if (form.sidecarPresent || Object.keys(sidecar).length > 0) out.sidecar = sidecar;
  } else {
    if (actions.checkin) out.checkin = actions.checkin;
    if (actions.balance) out.balance = actions.balance;
  }
  if (form.telegram.present || Object.keys(telegram).length > 0) out.telegram = telegram;
  return out;
}

export function validateTaskConfig(form: TaskConfigForm): Record<string, string> {
  const out: Record<string, string> = {};
  for (const type of ["checkin", "balance"] as const) {
    for (const [key, message] of Object.entries(validateTaskAction(form[type]))) {
      out[`${type}.${key}`] = message;
    }
  }
  for (const [key, message] of Object.entries(validateTelegramTask(form.telegram))) {
    out[`telegram.${key}`] = message;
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
