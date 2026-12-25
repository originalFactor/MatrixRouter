import { describe, expect, it } from "vitest";
import {
  capabilitiesCodec,
  capabilitiesFromJson,
  createJsonField,
  headersCodec,
  keyValueRowErrors,
  layerConfigCodec,
  modelEntriesFromJson,
  modelEntriesToJson,
  modelMappingCodec,
  modelsCodec,
  retryCodec,
  routingConfigCodec,
  serializeCapabilities,
  taskConfigCodec,
  taskConfigFromJson,
  taskConfigToJson,
  timeoutsCodec,
  validateCapabilities,
  validateLayerConfig,
} from "./jsonForms";

describe("capabilities round-trip", () => {
  it("drops legacy feature switches, keeps models/max context and unknown keys", () => {
    const form = capabilitiesFromJson({
      stream: true,
      streaming: false,
      tools: false,
      vision: true,
      websocket: true,
      native_compaction: true,
      max_context_tokens: 128000,
      models: ["m1"],
      custom: { nested: [1, 2] },
    });
    expect(serializeCapabilities(form)).toEqual({
      max_context_tokens: 128000,
      models: ["m1"],
      custom: { nested: [1, 2] },
    });

    expect(serializeCapabilities(capabilitiesFromJson({ stream: false, tools: false }))).toEqual(
      {},
    );
    expect(serializeCapabilities(capabilitiesFromJson({}))).toEqual({});
  });

  it("keeps unknown models array elements in place", () => {
    const form = capabilitiesFromJson({
      models: ["m1", 42, "m2"],
      max_context_tokens: 0,
    });
    expect(serializeCapabilities(form)).toEqual({ models: ["m1", 42, "m2"] });
  });

  it("validates max context and empty model names", () => {
    const form = capabilitiesFromJson({ max_context_tokens: -1, models: ["ok", ""] });
    const errors = validateCapabilities(form);
    expect(errors.max_context_tokens).toBeTruthy();
    expect(errors.models).toBeTruthy();
  });
});

describe("object key/value round-trip", () => {
  it("preserves unknown scalar keys and empty objects", () => {
    const mapping = modelMappingCodec.parse({ alias: "upstream", empty: "", num: 1 });
    expect(modelMappingCodec.serialize(mapping)).toEqual({
      alias: "upstream",
      empty: "",
      num: 1,
    });
    // empty strings and non-string values fail validation
    const errors = modelMappingCodec.validate?.(mapping) ?? {};
    expect(errors.__unknown__).toBeTruthy();
    expect(Object.keys(errors).length).toBeGreaterThan(1);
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

describe("layer config round-trip", () => {
  it("preserves unknown keys, empty sections, and compaction string empties", () => {
    const sample = {
      headers: {},
      capabilities: { models: ["m1"], custom_cap: 1 },
      model_mapping: { alias: "upstream" },
      timeouts: { connect_ms: 100, weird_timeout: 2 },
      retry: { max_attempts: 3 },
      compaction: { max_items: 50, summary_provider: "", custom_c: 1 },
      extra: { deep: [1, 2] },
      emptyObj: {},
    };
    const form = layerConfigCodec.parse(sample);
    expect(layerConfigCodec.serialize(form)).toEqual(sample);
    expect(layerConfigCodec.serialize(layerConfigCodec.parse({}))).toEqual({});

    // Legacy capability switches are ignored and dropped by the layer form.
    const legacy = layerConfigCodec.parse({
      capabilities: { streaming: false, tools: false, models: ["m1"] },
    });
    expect(layerConfigCodec.serialize(legacy)).toEqual({ capabilities: { models: ["m1"] } });
  });

  it("validates malformed header rows", () => {
    const form = layerConfigCodec.parse({
      headers: { "Bad Header": "1", "X-Ok": "a\r\nb" },
    });
    const errors = validateLayerConfig(form);
    expect(Object.keys(errors).some((key) => key.startsWith("headers."))).toBe(true);
  });
});

describe("models round-trip", () => {
  it("preserves strings, mapped objects, shorthand, unknown fields and unknown shapes in place", () => {
    const sample = [
      "plain",
      { name: "alias", upstream: "upstream-model", extra: { deep: true } },
      { id: "old-alias", target: "old-upstream" },
      { short: "short-upstream" },
      42,
      { weird: 1 },
      { name: "", upstream: "x" },
    ];
    const entries = modelEntriesFromJson(sample);
    expect(modelEntriesToJson(entries)).toEqual(sample);
    expect(modelEntriesToJson(modelEntriesFromJson([]))).toEqual([]);
  });

  it("validates empty model names", () => {
    const entries = modelEntriesFromJson(["", { name: "  ", upstream: "x" }]);
    const errors = modelsCodec.validate?.(entries) ?? {};
    expect(Object.keys(errors)).toHaveLength(2);
  });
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

describe("JsonFieldController", () => {
  it("coerces numeric values coming from type=number inputs", () => {
    const caps = capabilitiesFromJson({});
    (caps as unknown as { max_context_tokens: number }).max_context_tokens = 64000;
    expect(serializeCapabilities(caps)).toEqual({ max_context_tokens: 64000 });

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
    const field = createJsonField(capabilitiesCodec, {
      models: ["m1"],
      max_context_tokens: 64000,
    });
    expect(field.mode).toBe("form");
    field.toggle();
    expect(field.mode).toBe("json");
    expect(JSON.parse(field.raw)).toEqual({ models: ["m1"], max_context_tokens: 64000 });

    field.raw = "{invalid";
    field.toggle();
    expect(field.mode).toBe("json");
    expect(field.error).toBeTruthy();
    expect(() => field.serialize()).toThrow();

    field.raw = JSON.stringify({ models: ["m2"], custom: 1 });
    field.toggle();
    expect(field.mode).toBe("form");
    expect(field.form.models).toEqual(["m2"]);
    expect(field.serialize()).toEqual({ models: ["m2"], custom: 1 });
  });

  it("supports array-root models JSON and rejects root type mismatches", () => {
    const field = createJsonField(modelsCodec, ["a", { name: "b", upstream: "c", extra: 1 }]);
    field.toggle();
    expect(JSON.parse(field.raw)).toEqual(["a", { name: "b", upstream: "c", extra: 1 }]);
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
