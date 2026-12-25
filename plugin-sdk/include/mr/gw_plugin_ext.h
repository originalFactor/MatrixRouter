/*
 * MatrixRouter native plugin ABI v1 extension tables.
 *
 * These structures are additive extensions discovered through
 * gw_host_api::extension_get() (host -> plugin) or registered through
 * gw_host_api_v2::register_extension() (plugin -> host). They keep the frozen
 * gw_plugin.h structs untouched so existing ABI v1 plugins continue to load
 * unchanged.
 *
 * Same ownership rules as gw_plugin.h: every struct starts with
 * abi_version/struct_size, fields are append-only, and pointers are borrowed
 * for the duration of the call unless stated otherwise.
 */
#ifndef MR_GW_EXTENSION_H
#define MR_GW_EXTENSION_H

#include "mr/gw_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Host-provided extension: pointer to gw_host_api_v2 returned via
 * gw_host_api::extension_get(host_ctx, GW_EXT_HOST_API_V2_ID, 0, &view) with
 * view.data pointing at the struct bytes and view.data.len == struct_size. */
#define GW_EXT_HOST_API_V2_ID "mr.host_api.v2"

/* Host queries this extension id to fetch the plugin's phase hook table; the
 * plugin registers it through gw_host_api_v2::register_extension() during
 * create_instance. */
#define GW_EXT_HOOKS_V2_ID "mr.hooks.v2"

/* Host queries this extension id for plugin-provided provider definitions. */
#define GW_EXT_PROVIDER_HOOKS_ID "mr.provider.hooks.v1"
#define GW_EXT_PLUGIN_API_ID "mr.plugin.api.v1"

/* Extended phases (superset of the four legacy hooks). */
enum {
  GW_PHASE_INGRESS_REQUEST = 0,   /* legacy on_request */
  GW_PHASE_PROVIDER_SELECTED = 1, /* legacy on_upstream_select result */
  GW_PHASE_UPSTREAM_REQUEST = 2,
  GW_PHASE_RESPONSE_CHUNK = 3, /* legacy on_response_chunk */
  GW_PHASE_RESPONSE_COMPLETE = 4,
  GW_PHASE_LOG = 5 /* legacy on_log */
};

/* Extended capability bits (byte/string store, see docs).  The low six bits
 * match gw_plugin.h, new capabilities start at bit 6. */
enum {
  GW_CAP2_MIDDLEWARE_INGRESS = 1u << 6,
  GW_CAP2_MIDDLEWARE_PROVIDER_SELECTED = 1u << 7,
  GW_CAP2_MIDDLEWARE_UPSTREAM_REQUEST = 1u << 8,
  GW_CAP2_MIDDLEWARE_RESPONSE_CHUNK = 1u << 9,
  GW_CAP2_MIDDLEWARE_RESPONSE_COMPLETE = 1u << 10,
  GW_CAP2_ROUTE_REGISTER = 1u << 11,
  GW_CAP2_FRONTEND_ASSETS = 1u << 12,
  GW_CAP2_PROVIDER_REGISTER = 1u << 13,
  GW_CAP2_PROVIDER_CUSTOM_PROTOCOL = 1u << 14,
  GW_CAP2_OUTBOUND_FETCH = 1u << 15,
  GW_CAP2_PERSISTENT_KV = 1u << 16,
  GW_CAP2_TIMERS = 1u << 17,
  GW_CAP2_CONFIG_SCHEMA = 1u << 18,
  GW_CAP2_SECRETS = 1u << 19,
  GW_CAP2_PROVIDER_CONTEXT = 1u << 20,
  GW_CAP2_USER_CONTEXT = 1u << 21
  ,GW_CAP2_PLUGIN_API = 1u << 22
};

/* A native plugin API exported to other plugins. The method callback receives
 * JSON arguments and writes a JSON result using the host buffer convention. */
typedef struct gw_plugin_api {
  uint32_t abi_version;
  uint32_t struct_size;
  void (*invoke)(gw_plugin_instance *instance, const char *method,
                 const char *args_json, char *out_buf, size_t *inout_len,
                 int32_t *out_status);
} gw_plugin_api;

/* One patch operation on an HTTP request/response. */
typedef struct gw_http_patch {
  uint32_t abi_version;
  uint32_t struct_size;
  gw_string endpoint; /* optional replacement URL (len==0 => keep) */
  gw_string method;   /* optional replacement method */
  gw_string body;     /* optional replacement body */
  const gw_header_op *header_ops;
  uint32_t header_op_count;
  uint32_t reserved;
} gw_http_patch;

/* Unified phase hook decision (superset of gw_hook_result). */
typedef struct gw_phase_result {
  uint32_t abi_version;
  uint32_t struct_size;
  uint32_t decision; /* GW_DECISION_CONTINUE / GW_DECISION_ABORT */
  uint32_t reserved;
  gw_string error_code;
  gw_string error_message;
  const gw_header_op *header_ops;
  uint32_t header_op_count;
  uint32_t reserved2;
  gw_http_patch patch; /* all fields zero => no patch */
  /* Short-circuit response (IngressRequest/UpstreamRequest only). */
  int32_t short_circuit_status; /* 0 = none */
  gw_string short_circuit_content_type;
  gw_string short_circuit_body;
} gw_phase_result;

typedef struct gw_phase_call {
  uint32_t abi_version;
  uint32_t struct_size;
  uint32_t phase; /* GW_PHASE_* */
  uint32_t attempt_no;
  const gw_request_info *request;       /* always present */
  const gw_upstream_select_ctx *select; /* ProviderSelected */
  const gw_response_chunk *chunk;       /* ResponseChunk */
  const gw_log_event *log_event;        /* Log */
  gw_string payload_json; /* phase-specific JSON (IR request/event, patch view) */
  uint32_t reserved;
} gw_phase_call;

/* Phase hook table registered by a plugin via register_extension(GW_EXT_HOOKS_V2_ID). */
typedef struct gw_hooks_v2 {
  uint32_t abi_version;
  uint32_t struct_size;
  int32_t (*invoke_phase)(gw_plugin_instance *instance, const gw_phase_call *call,
                          gw_phase_result *result);
} gw_hooks_v2;

/* Asynchronous operation handle returned by outbound fetch. */
typedef struct gw_async_op gw_async_op;

typedef void (*gw_async_callback)(void *user_data, int32_t status, const gw_string *result_json);

/* Function table appended as a host extension. */
typedef struct gw_host_api_v2 {
  uint32_t abi_version;
  uint32_t struct_size;
  void *host_ctx;

  /* Persistent plugin KV (requires GW_CAP2_PERSISTENT_KV). */
  int32_t (*kv_perm_get)(void *host_ctx, const char *key, char *out_buf, size_t *inout_len);
  int32_t (*kv_perm_set)(void *host_ctx, const char *key, const char *value);
  int32_t (*kv_perm_delete)(void *host_ctx, const char *key);
  int32_t (*kv_perm_list)(void *host_ctx, const char *prefix, char *out_buf, size_t *inout_len);

  /* Outbound HTTP fetch (requires GW_CAP2_OUTBOUND_FETCH). Result is a JSON
   * object {status, headers, body_base64}; status codes follow GW_ERR_*. */
  int32_t (*fetch_async)(void *host_ctx, const char *request_json, gw_async_callback cb,
                         void *user_data, gw_async_op **out_op);
  void (*async_cancel)(void *host_ctx, gw_async_op *op);

  /* Timers (requires GW_CAP2_TIMERS). Returns a timer id, or 0 on error. */
  uint64_t (*set_interval)(void *host_ctx, uint32_t interval_ms, gw_async_callback cb,
                           void *user_data);
  uint64_t (*set_timeout)(void *host_ctx, uint32_t delay_ms, gw_async_callback cb,
                          void *user_data);
  void (*clear_timer)(void *host_ctx, uint64_t timer_id);

  /* Plugin-to-host extension registration (during create_instance only). */
  int32_t (*register_extension)(void *host_ctx, const char *extension_id, uint32_t revision,
                                const void *ops);

  /* Context helpers (capability-gated). Results are JSON strings written into
   * out_buf/inout_len following the config_get convention. */
  int32_t (*request_context)(void *host_ctx, char *out_buf, size_t *inout_len);
  int32_t (*config_get)(void *host_ctx, const char *key, char *out_buf, size_t *inout_len);

  /* Resolve a secret reference to plaintext (requires GW_CAP2_SECRETS). The
   * caller wipes and frees the returned buffer with free_secret. */
  int32_t (*secret_get)(void *host_ctx, const char *name, char *out_buf, size_t *inout_len);
  void (*free_secret)(void *host_ctx, char *buf);
  int32_t (*plugin_call)(void *host_ctx, const char *plugin_id, const char *method,
                         const char *args_json, char *out_buf, size_t *inout_len);
} gw_host_api_v2;

/* IR event structure exchanged with custom provider hooks (append-only). */
typedef struct gw_ir_usage {
  int64_t prompt_tokens;
  int64_t completion_tokens;
  int64_t cache_read_tokens;
  int64_t cache_write_tokens;
  int64_t reasoning_tokens;
  uint32_t has_prompt;
  uint32_t has_completion;
} gw_ir_usage;

typedef struct gw_ir_event {
  uint32_t abi_version;
  uint32_t struct_size;
  uint32_t type; /* IREventType ordinal: 0=ResponseStarted,1=ItemStarted,2=TextDelta,
                    3=ReasoningDelta,4=FunctionCallArgsDelta,5=ItemCompleted,
                    6=UsageUpdated,7=ResponseCompleted,8=ResponseFailed,9=Ping */
  uint32_t output_index;
  uint32_t content_index;
  gw_string response_id;
  gw_string model;
  gw_string item_id;
  gw_string delta;
  gw_string signature;
  gw_string stop_reason;
  gw_ir_usage usage;
  int32_t error_status;
  int32_t error_retryable;
  gw_string error_type;
  gw_string error_code;
  gw_string error_message;
  uint64_t sequence;
  uint32_t reserved;
} gw_ir_event;

/* Custom provider definition exchanged through the GW_EXT_PROVIDER_HOOKS_ID
 * extension. mode 0 = built-in protocol adapter, mode 1 = custom protocol
 * (build_request + parse_chunk + finish). Output buffers follow the
 * GW_ERR_TOO_SMALL convention (inout_len in = capacity, out = required). */
typedef struct gw_provider_hooks {
  uint32_t abi_version;
  uint32_t struct_size;
  uint32_t mode;
  gw_string provider_id;
  gw_string display_name;
  gw_string protocol; /* built-in protocol name for mode 0 */
  gw_string endpoint_template;
  gw_string models_json;
  /* mode 0: transform request; mode 1: build request. Returns JSON
   * {url, method, headers, body_base64} in out_buf. */
  int32_t (*build_request)(gw_plugin_instance *instance, const gw_string *ir_request_json,
                           const gw_string *ctx_json, char *out_buf, size_t *inout_len);
  /* Parse one response chunk into an array of gw_ir_event (JSON returned in out_buf).
   * Returns GW_OK when more data is needed, GW_ERR_NOT_FOUND when finished. */
  int32_t (*parse_chunk)(gw_plugin_instance *instance, const gw_bytes *chunk, int is_eof,
                         char *out_buf, size_t *inout_len);
  /* Optional final flush. */
  int32_t (*finish)(gw_plugin_instance *instance, char *out_buf, size_t *inout_len);
} gw_provider_hooks;

/* A plugin may also return its provider definition as JSON through the same
 * extension id: gw_extension_view.data carries the JSON string. */

#ifdef __cplusplus
}
#endif

#endif /* MR_GW_EXTENSION_H */
