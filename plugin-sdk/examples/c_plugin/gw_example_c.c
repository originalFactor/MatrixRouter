/* MatrixRouter example plugin written in C99 against ABI v1. */
#define GW_PLUGIN_BUILD
#include "mr/gw_plugin.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  gw_plugin_instance base;
  const gw_host_api *host;
  int64_t request_calls;
  int64_t chunk_events;
} c_example_instance;

/* Header ops returned through gw_hook_result must stay valid after the hook
 * returns until the host consumes the result. `static` would race across
 * worker threads, so the example uses one slot per thread. */
#if defined(_MSC_VER)
#define GW_EXAMPLE_THREAD_LOCAL __declspec(thread)
#else
#define GW_EXAMPLE_THREAD_LOCAL _Thread_local
#endif
static GW_EXAMPLE_THREAD_LOCAL gw_header_op g_header_op;

static gw_string gw_mkstr(const char *s) {
  gw_string r;
  r.data = s;
  r.len = s ? strlen(s) : 0;
  return r;
}

static void gw_copy_string(char *dst, size_t cap, gw_string src) {
  size_t n;
  if (!dst || cap == 0) return;
  n = src.len < cap - 1 ? src.len : cap - 1;
  if (n > 0 && src.data) memcpy(dst, src.data, n);
  dst[n] = '\0';
}

static int32_t c_on_request(gw_plugin_instance *base, const gw_request_info *req,
                            gw_hook_result *result) {
  c_example_instance *inst = (c_example_instance *)base;
  char model[128];
  char kv_buf[64];
  size_t kv_len = sizeof(kv_buf);
  gw_header_op *op = &g_header_op;

  inst->request_calls++;

  gw_copy_string(model, sizeof(model), req->model);
  inst->host->log(inst->host->host_ctx, GW_LOG_INFO, "gw_example_c: on_request");

  /* Request-private KV stays isolated per request and plugin instance. */
  inst->host->kv_set(inst->host->host_ctx, "seen_model", model);
  if (inst->host->kv_get(inst->host->host_ctx, "seen_model", kv_buf, &kv_len) == GW_OK) {
    inst->host->log(inst->host->host_ctx, GW_LOG_DEBUG, "gw_example_c: kv roundtrip ok");
  }

  inst->host->metric_add(inst->host->host_ctx, "gw_example_c_requests", 1.0, "{}");

  memset(op, 0, sizeof(*op));
  op->abi_version = GW_ABI_VERSION;
  op->struct_size = (uint32_t)sizeof(*op);
  op->kind = GW_HEADER_SET;
  op->name = gw_mkstr("X-Example-Plugin");
  op->value = gw_mkstr("c-v1");
  result->header_ops = op;
  result->header_op_count = 1;
  result->decision = GW_DECISION_CONTINUE;
  return GW_OK;
}

static int32_t c_on_response_chunk(gw_plugin_instance *base, const gw_response_chunk *chunk,
                                   gw_hook_result *result) {
  c_example_instance *inst = (c_example_instance *)base;
  (void)chunk;
  inst->chunk_events++;
  inst->host->metric_add(inst->host->host_ctx, "gw_example_c_chunks", 1.0, "{}");
  result->decision = GW_DECISION_CONTINUE;
  return GW_OK;
}

static int32_t c_on_log(gw_plugin_instance *base, const gw_log_event *event,
                        gw_hook_result *result) {
  (void)base;
  (void)event;
  result->decision = GW_DECISION_CONTINUE;
  return GW_OK;
}

static const gw_plugin_hooks g_hooks = {
    GW_ABI_VERSION,
    (uint32_t)sizeof(gw_plugin_hooks),
    c_on_request,
    NULL, /* upstream selection is optional */
    c_on_response_chunk,
    c_on_log,
};

static void c_destroy(gw_plugin_instance *base) {
  free(base);
}

static const gw_plugin_descriptor g_descriptor = {
    GW_ABI_VERSION,
    (uint32_t)sizeof(gw_plugin_descriptor),
    {"gw_example_c", 12},
    {"Example C Plugin", 16},
    {"1.0.0", 5},
    GW_CAP_LOG | GW_CAP_REQUEST_KV | GW_CAP_METRICS | GW_CAP_REQUEST_HEADER_MODIFY |
        GW_CAP_RESPONSE_OBSERVE,
    0,
};

static const gw_plugin_descriptor *c_get_descriptor(void) {
  return &g_descriptor;
}

static int32_t c_create_instance(const gw_host_api *host_api, const gw_string *config_json,
                                 gw_plugin_instance **out_instance) {
  c_example_instance *inst;
  (void)config_json;
  if (!host_api || !out_instance) return GW_ERR_INVALID_ARGUMENT;
  inst = (c_example_instance *)calloc(1, sizeof(*inst));
  if (!inst) return GW_ERR_INTERNAL;
  inst->base.abi_version = GW_ABI_VERSION;
  inst->base.struct_size = (uint32_t)sizeof(inst->base);
  inst->base.plugin_data = NULL;
  inst->base.hooks = &g_hooks;
  inst->base.destroy = c_destroy;
  inst->host = host_api;
  *out_instance = &inst->base;
  return GW_OK;
}

static const gw_factory g_factory = {
    GW_ABI_VERSION,
    (uint32_t)sizeof(gw_factory),
    c_get_descriptor,
    c_create_instance,
    NULL,
};

GW_EXPORT int32_t gw_entry(const char *factory_id, uint32_t abi_major, uint32_t abi_minor,
                           const gw_factory **out_factory) {
  (void)abi_minor;
  if (!factory_id || !out_factory) return GW_ERR_INVALID_ARGUMENT;
  if (abi_major != GW_ABI_MAJOR) return 2;
  if (strcmp(factory_id, GW_FACTORY_DEFAULT) != 0) return 3;
  *out_factory = &g_factory;
  return GW_OK;
}
