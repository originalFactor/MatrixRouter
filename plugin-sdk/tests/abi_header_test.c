/* Compile-only check: this translation unit is compiled as C (not C++) and
 * verifies the ABI header stays usable from a C99 compiler. */
#include "mr/gw_plugin.h"
#include "mr/gw_plugin_ext.h"

#include <stddef.h>

typedef char gw_check_u32[(sizeof(uint32_t) == 4) ? 1 : -1];
typedef char gw_check_string[(sizeof(gw_string) == 2 * sizeof(void *)) ? 1 : -1];
typedef char gw_check_abi[(GW_ABI_MAJOR == 1u) ? 1 : -1];

#ifndef __cplusplus
typedef char gw_compiled_as_c[(sizeof("c") == 2) ? 1 : -1];
#endif

int mr_abi_header_test_entry(void) {
  gw_plugin_descriptor desc;
  gw_plugin_hooks hooks;
  gw_host_api api;
  gw_factory factory;
  gw_hook_result result;
  gw_candidate cand;
  gw_request_info req;

  desc.abi_version = GW_ABI_VERSION;
  desc.struct_size = (uint32_t)sizeof(desc);
  desc.plugin_id.data = "test";
  desc.plugin_id.len = 4;
  desc.display_name.data = "Test";
  desc.display_name.len = 4;
  desc.plugin_version.data = "0.1";
  desc.plugin_version.len = 3;
  desc.requested_capabilities = GW_CAP_LOG;
  desc.reserved = 0;

  hooks.abi_version = GW_ABI_VERSION;
  hooks.struct_size = (uint32_t)sizeof(hooks);
  hooks.on_request = NULL;
  hooks.on_upstream_select = NULL;
  hooks.on_response_chunk = NULL;
  hooks.on_log = NULL;

  api.abi_version = GW_ABI_VERSION;
  api.struct_size = (uint32_t)sizeof(api);
  api.host_ctx = NULL;
  api.log = NULL;
  api.config_get = NULL;
  api.kv_set = NULL;
  api.kv_get = NULL;
  api.kv_delete = NULL;
  api.metric_add = NULL;
  api.extension_get = NULL;

  factory.abi_version = GW_ABI_VERSION;
  factory.struct_size = (uint32_t)sizeof(factory);
  factory.get_descriptor = NULL;
  factory.create_instance = NULL;
  factory.deinit = NULL;

  result.abi_version = GW_ABI_VERSION;
  result.struct_size = (uint32_t)sizeof(result);
  result.decision = GW_DECISION_CONTINUE;
  result.reserved = 0;
  result.error_code.data = NULL;
  result.error_code.len = 0;
  result.error_message.data = NULL;
  result.error_message.len = 0;
  result.header_ops = NULL;
  result.header_op_count = 0;
  result.reserved2 = 0;

  cand.abi_version = GW_ABI_VERSION;
  cand.struct_size = (uint32_t)sizeof(cand);
  cand.account_id.data = NULL;
  cand.account_id.len = 0;
  cand.template_id.data = NULL;
  cand.template_id.len = 0;
  cand.protocol.data = NULL;
  cand.protocol.len = 0;
  cand.model.data = NULL;
  cand.model.len = 0;
  cand.priority = 0;
  cand.weight = 1;

  req.abi_version = GW_ABI_VERSION;
  req.struct_size = (uint32_t)sizeof(req);
  req.request_id.data = NULL;
  req.request_id.len = 0;
  req.user_id.data = NULL;
  req.user_id.len = 0;
  req.session_id.data = NULL;
  req.session_id.len = 0;
  req.model.data = NULL;
  req.model.len = 0;
  req.client_protocol.data = NULL;
  req.client_protocol.len = 0;
  req.trace_id.data = NULL;
  req.trace_id.len = 0;
  req.metadata_json.data = NULL;
  req.metadata_json.len = 0;
  req.stream = 0;
  req.attempt_budget = 0;

  (void)desc;
  (void)hooks;
  (void)api;
  (void)factory;
  (void)result;
  (void)cand;
  (void)req;

  gw_plugin_hooks truncated_hooks = {0};
  truncated_hooks.abi_version = GW_ABI_VERSION;
  truncated_hooks.struct_size =
      (uint32_t)(offsetof(gw_plugin_hooks, on_request) + sizeof(truncated_hooks.on_request));
  if (!GW_STRUCT_HAS_FIELD(&truncated_hooks, gw_plugin_hooks, on_request) ||
      GW_STRUCT_HAS_FIELD(&truncated_hooks, gw_plugin_hooks, on_log)) {
    return 1;
  }

  gw_plugin_api null_api = {0};
  null_api.abi_version = GW_ABI_VERSION;
  null_api.struct_size = (uint32_t)sizeof(null_api);
  if (!GW_STRUCT_HAS_FIELD(&null_api, gw_plugin_api, invoke) || null_api.invoke != NULL) {
    return 2;
  }

  gw_host_api short_api = {0};
  short_api.abi_version = GW_ABI_VERSION;
  short_api.struct_size = (uint32_t)offsetof(gw_host_api, extension_get);
  if (GW_STRUCT_HAS_FIELD(&short_api, gw_host_api, extension_get)) return 3;
  return 0;
}

int main(void) { return mr_abi_header_test_entry(); }
