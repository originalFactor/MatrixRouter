import { describe, expect, it } from "vitest";
import {
  compactionFromJson,
  serializeCompaction,
  validateCompaction,
  validateUrlValue,
  createJsonField,
  headersCodec,
  keyValueRowErrors,
  layerConfigCodec,
  modelMappingCodec,
  modelsCodec,
  retryCodec,
  routingConfigCodec,
  taskConfigCodec,
  taskConfigFromJson,
  taskConfigToJson,
  timeoutsCodec,
  validateLayerConfig,
} from "./jsonForms";

describe("object key/value round-trip", () => {
  it("normalizes legacy aliases and preserves replacement mode", () => {
    const mapping = modelMappingCodec.parse({ alias: "up", other: { upstream: "m", mode: "replace" } });
    expect(modelMappingCodec.serialize(mapping)).toEqual({
      alias: { upstream: "up", mode: "alias" },
      other: { upstream: "m", mode: "replace" },
    });
    mapping.push({ name: " alias ", upstream: "dup", mode: "alias" });
    expect(modelMappingCodec.validate?.(mapping)).toHaveProperty("2");
  });

  it("preserves header names/values and detects duplicate keys", () => {
    const state = headersCodec.parse({ "X-Test": "1" });
    expect(headersCodec.serialize(state)).toEqual({ "X-Test": "1" });
    const errors = keyValueRowErrors(
      [
        { id: "a", key: "X-Dup", type: "string", value: "1" },
        { id: "b", key: "X-Dup", type: "string", value: "2" },
      ],
      { allowedTypes: ["string"] },
    );
    expect(errors.a?.key).toBeTruthy();
    expect(errors.b?.key).toBeTruthy();
  });
});

describe("timeouts / retry round-trip", () => {
  it("round-trips valid values, explicit zero, unknown keys, and empty objects", () => {
    const timeouts = { connect_ms: 0, ttft_ms: 5000, custom: "keep" };
    expect(timeoutsCodec.serialize(timeoutsCodec.parse(timeouts))).toEqual(timeouts);
    expect(timeoutsCodec.serialize(timeoutsCodec.parse({}))).toEqual({});

    const retry = {
      max_attempts: 2,
      backoff_ms: 100,
      backoff_multiplier: 1.5,
      max_backoff_ms: 2000,
      custom: { a: true },
    };
    expect(retryCodec.serialize(retryCodec.parse(retry))).toEqual(retry);
    expect(retryCodec.validate?.(retryCodec.parse({ max_attempts: 21 }))).toHaveProperty(
      "max_attempts",
    );
  });
});

describe("provider settings", () => {
  it("requires HTTP(S) base URLs even for WebSocket connections", () => {
    expect(validateUrlValue("https://example.com/v1")).toBeNull();
    expect(validateUrlValue("http://localhost:8080")).toBeNull();
    expect(validateUrlValue("ws://example.com")).toBeTruthy();
    expect(validateUrlValue("wss://example.com")).toBeTruthy();
  });

  it("validates both ratios and allows independent rotation", () => {
    const form = compactionFromJson({ target_ratio: 0, max_ratio: 1.01, max_requests: -1 });
    expect(Object.keys(validateCompaction(form)).sort()).toEqual(["max_ratio", "max_requests", "target_ratio"]);
    form.target_ratio = "0.5";
    form.max_ratio = "1";
    form.max_requests = "0";
    expect(validateCompaction(form)).toEqual({});
    expect(serializeCompaction(form)).toEqual({ target_ratio: 0.5, max_ratio: 1, max_requests: 0 });
  });
});

describe("layer config round-trip", () => {
  it("preserves unknown keys, empty sections, and compaction string empties", () => {
    const sample = {
      headers: {},
      capabilities: { custom_cap: 1 },
      timeouts: { connect_ms: 100, weird_timeout: 2 },
      retry: { max_attempts: 3 },
      compaction: { max_items: 50, summary_provider: "", custom_c: 1 },
      extra: { deep: [1, 2] },
      emptyObj: {},
    };
    const form = layerConfigCodec.parse(sample);
    expect(layerConfigCodec.serialize(form)).toEqual(sample);
    expect(layerConfigCodec.serialize(layerConfigCodec.parse({}))).toEqual({});

    const legacy = layerConfigCodec.parse({
      capabilities: { max_context_tokens: 42, models: ["m1"] },
      model_mapping: { alias: "target" },
    });
    expect(layerConfigCodec.serialize(legacy)).toEqual({});
  });

  it("validates malformed header rows", () => {
    const form = layerConfigCodec.parse({
      headers: { "Bad Header": "1", "X-Ok": "a\r\nb" },
    });
    const errors = validateLayerConfig(form);
    expect(Object.keys(errors).some((key) => key.startsWith("headers."))).toBe(true);
  });
});

it("rejects embedded mappings in model lists", () => {
  expect(() => modelsCodec.parse([{ name: "alias", upstream: "target" }])).toThrow();
  expect(modelsCodec.serialize([" m "])).toEqual(["m"]);
});

describe("routing config round-trip", () => {
  it("preserves unknown keys and unknown array element positions", () => {
    const sample = {
      allowed_protocols: ["chat", 7, "responses"],
      allowed_accounts: [],
      exclude_accounts: ["acct-1"],
      extra: { keep: true },
    };
    expect(routingConfigCodec.serialize(routingConfigCodec.parse(sample))).toEqual(sample);
    expect(routingConfigCodec.serialize(routingConfigCodec.parse({}))).toEqual({});
  });
});

describe("task_config round-trip", () => {
  it("sends only newly entered plugin credentials and keeps each task independent", () => {
    const saved = {
      checkin: { plugin_id: "daily", configured_credentials: ["token"], enabled: true },
      balance: { plugin_id: "wallet", configured_credentials: ["token"] },
    };
    const form = taskConfigFromJson(saved);
    expect(taskConfigToJson(form)).toEqual(saved);
    form.checkin.credentials = { token: "", cookie: "new" };
    expect(taskConfigToJson(form)).toEqual({
      ...saved,
      checkin: { ...saved.checkin, credentials: { cookie: "new" } },
    });
  });

  it("round-trips sidecar shape with unknown fields, bodies, headers and nested values", () => {
    const sample = {
      sidecar: {
        checkin: {
          enabled: true,
          interval_minutes: 1440,
          url: "https://provider.example.com/checkin",
          method: "POST",
          headers: { "X-Test": "1" },
          body: { hello: "world", nested: { a: 1 }, num: 2, flag: true },
          extra_action: "keep",
        },
        balance: {
          url: "https://provider.example.com/balance",
          method: "GET",
          response_path: "data.balance",
          scale: 1000000,
        },
        keep_sidecar: 1,
      },
      custom: { enabled: false },
    };
    const form = taskConfigCodec.parse(sample);
    expect(taskConfigCodec.serialize(form)).toEqual(sample);
  });

  it("round-trips flat shape and empty object", () => {
    const flat = { checkin: { enabled: false, custom: 1 }, other: true };
    expect(taskConfigCodec.serialize(taskConfigCodec.parse(flat))).toEqual(flat);
    expect(taskConfigCodec.serialize(taskConfigCodec.parse({}))).toEqual({});
  });

  it("preserves non-object bodies as-is", () => {
    const sample = { checkin: { url: "https://x.example/checkin", body: ["a", "b"] } };
    expect(taskConfigCodec.serialize(taskConfigCodec.parse(sample))).toEqual(sample);
  });

  it("validates url, interval and headers", () => {
    const form = taskConfigFromJson({
      checkin: {
        url: "ftp://bad",
        interval_minutes: 0,
        headers: { "Bad Name": "v", "X-Good": "a\nb" },
      },
    });
    const errors = taskConfigCodec.validate?.(form) ?? {};
    expect(Object.keys(errors).some((key) => key.endsWith(".url"))).toBe(true);
    expect(Object.keys(errors).some((key) => key.endsWith(".interval_minutes"))).toBe(true);
  });
});

describe("Telegram task config", () => {
  it("round-trips Telegram task fields and validates required values", () => {
    const saved = {
      telegram: {
        enabled: true,
        account: "acct-1",
        bot: "daily_bot",
        command: "/checkin",
        buttonText: "Confirm",
        interval: 1440,
      },
    };
    const form = taskConfigFromJson(saved);
    expect(taskConfigToJson(form)).toEqual(saved);
    form.telegram.command = "";
    const errors = taskConfigCodec.validate?.(form) ?? {};
    expect(errors["telegram.command"]).toBeTruthy();
    form.telegram.command = "/checkin";
    form.telegram.interval = "0";
    expect(taskConfigCodec.validate?.(form)).toHaveProperty("telegram.interval");
  });

  it("preserves existing checkin config beside Telegram config", () => {
    const saved = {
      checkin: { plugin_id: "checkin-demo", enabled: true, interval_minutes: 60 },
      telegram: { account: "acct-1", bot: "bot", command: "/checkin" },
    };
    expect(taskConfigToJson(taskConfigFromJson(saved))).toEqual(saved);
  });
});

describe("JsonFieldController", () => {
  it("coerces numeric values coming from type=number inputs", () => {
    const compaction = compactionFromJson({ native_trigger_enabled: false, max_requests: 0, target_ratio: 0.45, max_ratio: 0.8, timeout_ms: 5000 });
    expect(serializeCompaction(compaction)).toEqual({ native_trigger_enabled: false, max_requests: 0, target_ratio: 0.45, max_ratio: 0.8, timeout_ms: 5000 });
    const timeouts = timeoutsCodec.parse({});
    (timeouts as unknown as { connect_ms: number }).connect_ms = 5000;
    expect(timeoutsCodec.serialize(timeouts)).toEqual({ connect_ms: 5000 });

    const retry = retryCodec.parse({});
    (retry as unknown as { max_attempts: number }).max_attempts = 2;
    expect(retryCodec.serialize(retry)).toEqual({ max_attempts: 2 });

    const layer = layerConfigCodec.parse({});
    (layer.compaction as unknown as { max_items: number }).max_items = 50;
    expect(layerConfigCodec.serialize(layer)).toEqual({ compaction: { max_items: 50 } });

    const task = taskConfigFromJson({});
    (task.checkin as unknown as { interval_minutes: number }).interval_minutes = 1440;
    (task.checkin as unknown as { scale: number }).scale = 1000000;
    expect(taskConfigToJson(task)).toEqual({
      checkin: { interval_minutes: 1440, scale: 1000000 },
    });
  });

  it("syncs form <-> JSON and stays in JSON mode on parse errors", () => {
    const field = createJsonField(timeoutsCodec, { connect_ms: 64000 });
    expect(field.mode).toBe("form");
    field.toggle();
    expect(field.mode).toBe("json");
    expect(JSON.parse(field.raw)).toEqual({ connect_ms: 64000 });

    field.raw = "{invalid";
    field.toggle();
    expect(field.mode).toBe("json");
    expect(field.error).toBeTruthy();
    expect(() => field.serialize()).toThrow();

    field.raw = JSON.stringify({ connect_ms: 5000, custom: 1 });
    field.toggle();
    expect(field.mode).toBe("form");
    expect(field.form.connect_ms).toEqual("5000");
    expect(field.serialize()).toEqual({ connect_ms: 5000, custom: 1 });
  });

  it("supports array-root models JSON and rejects root type mismatches", () => {
    const field = createJsonField(modelsCodec, ["a", "b"]);
    field.toggle();
    expect(JSON.parse(field.raw)).toEqual(["a", "b"]);
    field.raw = '{"name":"not-an-array"}';
    field.toggle();
    expect(field.mode).toBe("json");
    expect(field.error).toBeTruthy();
    field.raw = "[]";
    field.toggle();
    expect(field.mode).toBe("form");
    expect(field.form).toEqual([]);
  });
});
