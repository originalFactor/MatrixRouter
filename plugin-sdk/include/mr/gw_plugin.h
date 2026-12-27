/*
 * MatrixRouter native plugin ABI v1.
 *
 * Pure C ABI. No STL, C++ exceptions, RTTI, or host-private objects cross the
 * boundary. Every cross-boundary struct starts with `abi_version` and
 * `struct_size`; fields may only be appended at the tail. ABI major must match
 * exactly; minor compatibility is determined by struct_size and capabilities.
 *
 * Ownership rules:
 *  - Input strings/bytes are borrowed by the plugin for the duration of the
 *    hook call only. Plugins must copy anything they retain.
 *  - Host never frees plugin-allocated memory. Plugin never frees host memory.
 *  - Pointers returned by gw_host_api::extension_get are borrowed and valid
 *    only until the current hook call returns.
 *  - The host calls hooks concurrently; plugins must be thread-safe.
 *  - Hooks are synchronous and must return quickly; never block.
 *  - v1 has no PAUSE / continuation / resume API.
 *
 * Capability flags constrain which host APIs are exposed. They are NOT a
 * security sandbox: native plugins run with process privileges.
 */
#ifndef MR_GW_PLUGIN_H
#define MR_GW_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GW_ABI_MAJOR 1u
#define GW_ABI_MINOR 0u
#define GW_ABI_VERSION (((uint32_t)GW_ABI_MAJOR << 16) | (uint32_t)GW_ABI_MINOR)
#define GW_STRUCT_INIT(T) { GW_ABI_VERSION, (uint32_t)sizeof(T) }
#define GW_STRUCT_HAS_FIELD(PTR, TYPE, FIELD) \
  ((PTR) != NULL && (PTR)->struct_size >= \
   (uint32_t)(offsetof(TYPE, FIELD) + sizeof(((TYPE*)0)->FIELD)))
#define GW_FACTORY_DEFAULT "default"

#if defined(_WIN32)
#  if defined(GW_PLUGIN_BUILD)
#    define GW_EXPORT __declspec(dllexport)
#  else
#    define GW_EXPORT
#  endif
#else
#  if defined(GW_PLUGIN_BUILD)
#    define GW_EXPORT __attribute__((visibility("default")))
#  else
#    define GW_EXPORT
#  endif
#endif

typedef struct gw_string {
  const char *data;
  size_t len;
} gw_string;

typedef struct gw_bytes {
  const uint8_t *data;
  size_t len;
} gw_bytes;

/* Capability bits. */
enum {
  GW_CAP_LOG = 1u << 0,
  GW_CAP_METRICS = 1u << 1,
  GW_CAP_REQUEST_KV = 1u << 2,
  GW_CAP_CANDIDATE_SELECT = 1u << 3,
  GW_CAP_REQUEST_HEADER_MODIFY = 1u << 4,
  GW_CAP_RESPONSE_OBSERVE = 1u << 5
};

/* Log levels (uint32_t to keep a frozen struct layout). */
enum {
  GW_LOG_DEBUG = 0,
  GW_LOG_INFO = 1,
  GW_LOG_WARN = 2,
  GW_LOG_ERROR = 3
};

/* Hook decisions. */
enum {
  GW_DECISION_CONTINUE = 0,
  GW_DECISION_ABORT = 1
};

/* Header operation kinds. */
enum {
  GW_HEADER_SET = 0,
  GW_HEADER_REMOVE = 1
};

/* Host API return codes. */
enum {
  GW_OK = 0,
  GW_ERR_NOT_FOUND = 1,
  GW_ERR_TOO_SMALL = 2,
  GW_ERR_DENIED = 3,
  GW_ERR_INVALID_ARGUMENT = 4,
  GW_ERR_INTERNAL = 5
};

typedef struct gw_header_op {
  uint32_t abi_version;
  uint32_t struct_size;
  uint32_t kind; /* GW_HEADER_SET / GW_HEADER_REMOVE */
  uint32_t reserved;
  gw_string name;
  gw_string value; /* ignored for GW_HEADER_REMOVE */
} gw_header_op;

typedef struct gw_hook_result {
  uint32_t abi_version;
  uint32_t struct_size;
  uint32_t decision; /* GW_DECISION_CONTINUE / GW_DECISION_ABORT */
  uint32_t reserved;
  gw_string error_code;
  gw_string error_message;
  /* Honored only for on_request and only with GW_CAP_REQUEST_HEADER_MODIFY.
     Ops must remain valid after the hook returns until the host consumes the
     result; use per-thread or per-call storage, not stack locals. */
  const gw_header_op *header_ops;
  uint32_t header_op_count;
  uint32_t reserved2;
} gw_hook_result;

typedef struct gw_extension_view {
  uint32_t abi_version;
  uint32_t struct_size;
  uint32_t revision;
  uint32_t reserved;
  gw_string data; /* borrowed, valid only during the current hook call */
} gw_extension_view;

/*
 * Host API table. `host_ctx` identifies the plugin instance.
 * Functions check the capability mask granted to that instance and return
 * GW_ERR_DENIED when the capability was not granted.
 */
typedef struct gw_host_api {
  uint32_t abi_version;
  uint32_t struct_size;
  void *host_ctx;

  void (*log)(void *host_ctx, uint32_t level, const char *message);

  /*
   * Reads a key from the plugin-scoped config object (never host secrets).
   * inout_len: in = capacity of out_buf; out = required size including NUL.
   * Returns GW_OK, GW_ERR_NOT_FOUND, or GW_ERR_TOO_SMALL.
   */
  int32_t (*config_get)(void *host_ctx, const char *key, char *out_buf, size_t *inout_len);

  /*
   * Request-private key/value store, isolated per (plugin instance, request).
   * Usable only while a hook is executing on the calling thread.
   */
  int32_t (*kv_set)(void *host_ctx, const char *key, const char *value);
  int32_t (*kv_get)(void *host_ctx, const char *key, char *out_buf, size_t *inout_len);
  int32_t (*kv_delete)(void *host_ctx, const char *key);

  void (*metric_add)(void *host_ctx, const char *name, double value, const char *labels_json);

  /*
   * Queries a host extension by id and revision (revision 0 = latest).
   * Returns GW_OK, GW_ERR_NOT_FOUND, or GW_ERR_DENIED.
   */
  int32_t (*extension_get)(void *host_ctx, const char *extension_id, uint32_t revision,
                           gw_extension_view *out_view);
} gw_host_api;

typedef struct gw_plugin_descriptor {
  uint32_t abi_version;
  uint32_t struct_size;
  gw_string plugin_id;
  gw_string display_name;
  gw_string plugin_version;
  uint32_t requested_capabilities;
  uint32_t reserved;
} gw_plugin_descriptor;

typedef struct gw_request_info {
  uint32_t abi_version;
  uint32_t struct_size;
  gw_string request_id;
  gw_string user_id;
  gw_string session_id; /* may be empty */
  gw_string model;
  gw_string client_protocol;
  gw_string trace_id;
  gw_string metadata_json; /* sanitized metadata: no keys, no prompt body */
  uint32_t stream;
  uint32_t attempt_budget;
} gw_request_info;

typedef struct gw_candidate {
  uint32_t abi_version;
  uint32_t struct_size;
  gw_string account_id;
  gw_string template_id;
  gw_string protocol;
  gw_string model; /* upstream model after template mapping */
  int32_t priority;
  uint32_t weight;
} gw_candidate;

typedef struct gw_upstream_select_ctx {
  uint32_t abi_version;
  uint32_t struct_size;
  gw_string request_id;
  gw_string policy_id;
  gw_string previous_error_category;
  const gw_candidate *candidates; /* read-only, borrowed for the call */
  uint32_t candidate_count;
  uint32_t attempt_no; /* 1-based */
} gw_upstream_select_ctx;

typedef struct gw_response_chunk {
  uint32_t abi_version;
  uint32_t struct_size;
  gw_string request_id;
  gw_string protocol;
  gw_string delta_type; /* "text" | "reasoning" | "tool_call" | "finish" | "event" */
  gw_string delta_text; /* borrowed; may be empty */
  uint64_t sequence;
  uint32_t attempt_no;
  uint32_t is_final;
} gw_response_chunk;

typedef struct gw_log_event {
  uint32_t abi_version;
  uint32_t struct_size;
  gw_string request_id;
  uint32_t level;
  uint32_t reserved;
  gw_string message;
} gw_log_event;

typedef struct gw_plugin_instance gw_plugin_instance;

typedef struct gw_plugin_hooks {
  uint32_t abi_version;
  uint32_t struct_size;
  /*
   * All hooks return 0 on normal completion (decision in `result`) and
   * non-zero on plugin error. Host applies fail-closed to policy hooks
   * (on_request, on_upstream_select) and configurable fail policy to
   * observation hooks (on_response_chunk, on_log).
   */
  int32_t (*on_request)(gw_plugin_instance *instance, const gw_request_info *request,
                        gw_hook_result *result);
  int32_t (*on_upstream_select)(gw_plugin_instance *instance,
                                const gw_upstream_select_ctx *ctx,
                                uint32_t *out_selected_index, gw_hook_result *result);
  int32_t (*on_response_chunk)(gw_plugin_instance *instance, const gw_response_chunk *chunk,
                               gw_hook_result *result);
  int32_t (*on_log)(gw_plugin_instance *instance, const gw_log_event *event,
                    gw_hook_result *result);
} gw_plugin_hooks;

struct gw_plugin_instance {
  uint32_t abi_version;
  uint32_t struct_size;
  void *plugin_data;          /* owned by plugin */
  const gw_plugin_hooks *hooks; /* owned by plugin, read-only for host */
  void (*destroy)(gw_plugin_instance *instance);
};

typedef struct gw_factory {
  uint32_t abi_version;
  uint32_t struct_size;
  const gw_plugin_descriptor *(*get_descriptor)(void);
  int32_t (*create_instance)(const gw_host_api *host_api, const gw_string *config_json,
                             gw_plugin_instance **out_instance);
  /* Optional. Called after all instances are destroyed and no hook is active. */
  void (*deinit)(void);
} gw_factory;

/*
 * The single exported symbol of a plugin library.
 * On success returns 0 and writes a factory pointer into *out_factory whose
 * lifetime is the loaded library. Non-zero on rejection.
 */
typedef int32_t (*gw_entry_fn)(const char *factory_id, uint32_t abi_major, uint32_t abi_minor,
                               const gw_factory **out_factory);

GW_EXPORT int32_t gw_entry(const char *factory_id, uint32_t abi_major, uint32_t abi_minor,
                           const gw_factory **out_factory);

#ifdef __cplusplus
}
#endif

#endif /* MR_GW_PLUGIN_H */
