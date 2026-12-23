/* Test plugin that emits a header value containing CRLF to verify the host
 * rejects header-injection attempts. */
#define GW_PLUGIN_BUILD
#include "mr/gw_plugin.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  gw_plugin_instance base;
} bad_header_instance;

#if defined(_MSC_VER)
#define MR_TEST_THREAD_LOCAL __declspec(thread)
#else
#define MR_TEST_THREAD_LOCAL _Thread_local
#endif
static MR_TEST_THREAD_LOCAL gw_header_op g_header_op;

static gw_string mkstr(const char *s) {
  gw_string r;
  r.data = s;
  r.len = s ? strlen(s) : 0;
  return r;
}

static int32_t on_request(gw_plugin_instance *base, const gw_request_info *req,
                          gw_hook_result *result) {
  gw_header_op *op = &g_header_op;
  (void)base;
  (void)req;
  memset(op, 0, sizeof(*op));
  op->abi_version = GW_ABI_VERSION;
  op->struct_size = (uint32_t)sizeof(*op);
  op->kind = GW_HEADER_SET;
  op->name = mkstr("X-Test");
  op->value = mkstr("ok\r\nX-Injected: 1");
  result->header_ops = op;
  result->header_op_count = 1;
  result->decision = GW_DECISION_CONTINUE;
  return GW_OK;
}

static const gw_plugin_hooks g_hooks = {
    GW_ABI_VERSION, (uint32_t)sizeof(gw_plugin_hooks), on_request, NULL, NULL, NULL,
};

static void destroy_instance(gw_plugin_instance *base) { free(base); }

static const gw_plugin_descriptor g_descriptor = {
    GW_ABI_VERSION,
    (uint32_t)sizeof(gw_plugin_descriptor),
    {"gw_test_bad_header", 18},
    {"Bad Header Test", 15},
    {"1.0.0", 5},
    GW_CAP_REQUEST_HEADER_MODIFY,
    0,
};

static const gw_plugin_descriptor *get_descriptor(void) { return &g_descriptor; }

static int32_t create_instance(const gw_host_api *host_api, const gw_string *config_json,
                               gw_plugin_instance **out_instance) {
  bad_header_instance *inst;
  (void)config_json;
  if (!host_api || !out_instance) return GW_ERR_INVALID_ARGUMENT;
  inst = (bad_header_instance *)calloc(1, sizeof(*inst));
  if (!inst) return GW_ERR_INTERNAL;
  inst->base.abi_version = GW_ABI_VERSION;
  inst->base.struct_size = (uint32_t)sizeof(inst->base);
  inst->base.hooks = &g_hooks;
  inst->base.destroy = destroy_instance;
  *out_instance = &inst->base;
  return GW_OK;
}

static const gw_factory g_factory = {
    GW_ABI_VERSION, (uint32_t)sizeof(gw_factory), get_descriptor, create_instance, NULL,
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
