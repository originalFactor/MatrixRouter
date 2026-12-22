// MatrixRouter example plugin implemented in C++20 against the pure C ABI v1.
#define GW_PLUGIN_BUILD
#include "mr/gw_plugin.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

std::string toStd(gw_string s) { return s.data ? std::string(s.data, s.len) : std::string(); }

struct CppExampleInstance {
  gw_plugin_instance base;
  const gw_host_api *host = nullptr;
  std::atomic<int64_t> request_calls{0};
  std::atomic<int64_t> chunk_events{0};
  std::atomic<int64_t> select_calls{0};
  uint32_t prefer_index = 0;
  bool prefer_last = false;
  std::atomic<bool> destroyed{false};
};

int32_t onRequestImpl(gw_plugin_instance *base, const gw_request_info *req,
                      gw_hook_result *result) {
  auto *inst = reinterpret_cast<CppExampleInstance *>(base);
  if (inst->destroyed.load()) return GW_ERR_INTERNAL;
  inst->request_calls.fetch_add(1);

  // Max 1023 bytes are copied; borrowed input pointers are valid only for the call.
  std::string model = toStd(req->model);
  inst->host->kv_set(inst->host->host_ctx, "cpp_seen_model", model.substr(0, 512).c_str());
  inst->host->log(inst->host->host_ctx, GW_LOG_INFO,
                  "gw_example_cpp: on_request (thread-safe atomic counter)");
  inst->host->metric_add(inst->host->host_ctx, "gw_example_cpp_requests", 1.0, "{}");

  char kv[128];
  size_t kv_len = sizeof(kv);
  if (inst->host->kv_get(inst->host->host_ctx, "cpp_seen_model", kv, &kv_len) == GW_OK) {
    inst->host->log(inst->host->host_ctx, GW_LOG_DEBUG, "gw_example_cpp: kv read ok");
  }

  result->decision = GW_DECISION_CONTINUE;
  return GW_OK;
}

int32_t onUpstreamSelectImpl(gw_plugin_instance *base, const gw_upstream_select_ctx *ctx,
                             uint32_t *out_selected_index, gw_hook_result *result) {
  auto *inst = reinterpret_cast<CppExampleInstance *>(base);
  if (inst->destroyed.load()) return GW_ERR_INTERNAL;
  inst->select_calls.fetch_add(1);
  result->decision = GW_DECISION_CONTINUE;
  if (ctx->candidate_count == 0) return GW_OK;

  uint32_t index = 0;
  if (inst->prefer_last) {
    index = ctx->candidate_count - 1;
  } else if (inst->prefer_index < ctx->candidate_count) {
    index = inst->prefer_index;
  }
  *out_selected_index = index;
  inst->host->metric_add(inst->host->host_ctx, "gw_example_cpp_select", 1.0, "{}");
  return GW_OK;
}

int32_t onResponseChunkImpl(gw_plugin_instance *base, const gw_response_chunk *chunk,
                            gw_hook_result *result) {
  auto *inst = reinterpret_cast<CppExampleInstance *>(base);
  if (inst->destroyed.load()) return GW_ERR_INTERNAL;
  inst->chunk_events.fetch_add(1);
  std::string type = toStd(chunk->delta_type);
  if (type == "finish") {
    inst->host->metric_add(inst->host->host_ctx, "gw_example_cpp_finish", 1.0, "{}");
  }
  result->decision = GW_DECISION_CONTINUE;
  return GW_OK;
}

int32_t onLogImpl(gw_plugin_instance *base, const gw_log_event *event, gw_hook_result *result) {
  auto *inst = reinterpret_cast<CppExampleInstance *>(base);
  if (inst->destroyed.load()) return GW_ERR_INTERNAL;
  (void)event;
  result->decision = GW_DECISION_CONTINUE;
  return GW_OK;
}

const gw_plugin_hooks gHooks = {
    GW_ABI_VERSION,
    static_cast<uint32_t>(sizeof(gw_plugin_hooks)),
    onRequestImpl,
    onUpstreamSelectImpl,
    onResponseChunkImpl,
    onLogImpl,
};

void destroyInstance(gw_plugin_instance *base) {
  auto *inst = reinterpret_cast<CppExampleInstance *>(base);
  inst->destroyed.store(true);
  delete inst;
}

const gw_plugin_descriptor gDescriptor = {
    GW_ABI_VERSION,
    static_cast<uint32_t>(sizeof(gw_plugin_descriptor)),
    {"gw_example_cpp", 14},
    {"Example C++ Plugin", 18},
    {"1.0.0", 5},
    GW_CAP_LOG | GW_CAP_REQUEST_KV | GW_CAP_METRICS | GW_CAP_CANDIDATE_SELECT |
        GW_CAP_RESPONSE_OBSERVE,
    0,
};

const gw_plugin_descriptor *getDescriptor() { return &gDescriptor; }

int32_t createInstance(const gw_host_api *host_api, const gw_string *config_json,
                       gw_plugin_instance **out_instance) {
  if (!host_api || !out_instance) return GW_ERR_INVALID_ARGUMENT;
  auto *inst = new CppExampleInstance();
  inst->base.abi_version = GW_ABI_VERSION;
  inst->base.struct_size = static_cast<uint32_t>(sizeof(inst->base));
  inst->base.plugin_data = nullptr;
  inst->base.hooks = &gHooks;
  inst->base.destroy = destroyInstance;
  inst->host = host_api;

  // Read the plugin-scoped config through the host API (never host secrets).
  char buf[64];
  size_t len = sizeof(buf);
  if (host_api->config_get(host_api->host_ctx, "prefer_index", buf, &len) == GW_OK) {
    inst->prefer_index = static_cast<uint32_t>(std::strtoul(buf, nullptr, 10));
  }
  len = sizeof(buf);
  if (host_api->config_get(host_api->host_ctx, "prefer_last", buf, &len) == GW_OK) {
    inst->prefer_last = std::strcmp(buf, "true") == 0 || std::strcmp(buf, "1") == 0;
  }

  *out_instance = &inst->base;
  return GW_OK;
}

const gw_factory gFactory = {
    GW_ABI_VERSION,
    static_cast<uint32_t>(sizeof(gw_factory)),
    getDescriptor,
    createInstance,
    nullptr,
};

} // namespace

extern "C" GW_EXPORT int32_t gw_entry(const char *factory_id, uint32_t abi_major,
                                      uint32_t abi_minor, const gw_factory **out_factory) {
  (void)abi_minor;
  if (!factory_id || !out_factory) return GW_ERR_INVALID_ARGUMENT;
  if (abi_major != GW_ABI_MAJOR) return 2;
  if (std::strcmp(factory_id, GW_FACTORY_DEFAULT) != 0) return 3;
  *out_factory = &gFactory;
  return GW_OK;
}
