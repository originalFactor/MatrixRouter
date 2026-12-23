# 教程 9：编写并启用 C 插件

目标：用 `plugin-sdk` 编写一个最小插件，通过白名单加载，并用 `on_request` 钩子添加一个上游请求头。

## 1. 了解 ABI

- 头文件：`plugin-sdk/include/mr/gw_plugin.h`（C ABI v1，冻结、仅可追加）。
- 入口：`gw_entry(factory_id, abi_major, abi_minor, &factory)`；示例 C 插件的 `factory_id` 是 `GW_FACTORY_DEFAULT`（`"default"`）。
- 钩子：`on_request`（策略，fail closed）、`on_upstream_select`（策略）、`on_response_chunk`（观察）、`on_log`（观察）。
- 能力位：`GW_CAP_*` 声明用途；**不是安全沙箱**，插件进程内运行。
- 边界内不使用 STL/异常/RTTI；借用指针仅在钩子期间有效；钩子同步且可并发调用。

参考完整示例：`plugin-sdk/examples/c_plugin/gw_example_c.c`。

## 2. 最小插件骨架

```c
#include "mr/gw_plugin.h"

/* header_ops 必须存活到宿主消费结果返回之后；用线程局部槽位，勿用栈变量。 */
#if defined(_MSC_VER)
#define MY_TLS __declspec(thread)
#else
#define MY_TLS _Thread_local
#endif
static MY_TLS gw_header_op g_header_op;

/* 描述符字段：abi_version=GW_ABI_VERSION、struct_size、plugin_id/display_name/
 * plugin_version、requested_capabilities；完整实现见示例。 */
static gw_plugin_descriptor g_desc = {
  .abi_version = GW_ABI_VERSION,
  .struct_size = (uint32_t)sizeof(gw_plugin_descriptor),
  .plugin_id = {"my-plugin", 9},
  .display_name = {"My Plugin", 9},
  .plugin_version = {"0.1.0", 5},
  .requested_capabilities = GW_CAP_REQUEST_HEADER_MODIFY,
};

static int32_t my_on_request(gw_plugin_instance *inst, const gw_request_info *req,
                             gw_hook_result *out) {
  (void)inst; (void)req;
  gw_header_op *op = &g_header_op;
  memset(op, 0, sizeof(*op));
  op->abi_version = GW_ABI_VERSION;
  op->struct_size = (uint32_t)sizeof(*op);
  op->kind = GW_HEADER_SET;          /* GW_HEADER_SET / GW_HEADER_REMOVE */
  op->name.data = "X-My-Plugin";
  op->name.len = 12;
  op->value.data = "v1";
  op->value.len = 2;
  out->header_ops = op;
  out->header_op_count = 1;
  out->decision = GW_DECISION_CONTINUE;
  return GW_OK;
}

static const gw_plugin_hooks g_hooks = {
  .abi_version = GW_ABI_VERSION,
  .struct_size = sizeof(gw_hooks),
  .on_request = my_on_request,
};

/* gw_entry / create_instance / destroy 见示例插件 */
```

`gw_hook_result` 的字段与请求头操作定义（`gw_header_op`）以 `plugin-sdk/include/mr/gw_plugin.h` 为准；`on_request` 修改请求头会被宿主限制（不能修改 `authorization`、`x-api-key`、`host`、`content-length`、`cookie`）。

## 3. 编译

参考仓库 CMake 中示例插件的目标（`gw_example_c.dll` / `gw_example_cpp.dll`），用 MSVC x64 以动态库形式编译到 `plugins/`。

## 4. 配置白名单并重启

```json
{
  "plugins": {
    "enabled": true,
    "slow_hook_warn_ms": 50,
    "timeout_ms": 500,
    "observation_fail_policy": "fail_open",
    "allow": [
      {
        "id": "my-plugin",
        "path": "plugins/my_plugin.dll",
        "sha256": "<编译产物的 SHA-256（小写 hex）>",
        "factory_id": "default",
        "granted_capabilities": ["request_header_modify"],
        "fail_policy": "fail_open",
        "config": {}
      }
    ]
  }
}
```

- `granted_capabilities` 可用字符串名 `log` / `metrics` / `request_kv` / `candidate_select` / `request_header_modify` / `response_observe`（别名 `kv`、`header_modify`、`observe`），或位掩码整数。
- 提供 `sha256` 时哈希不匹配会拒绝加载并写审计；请求能力超出授权同样拒绝加载。
- 不提供热加载；修改配置后重启网关。

## 5. 验证

1. 启动日志与 `GET /admin/api/plugins`（后台 `/admin/plugins`）应显示 `loaded`，并带 hook 调用/错误/慢调用指标。
2. 发起一个请求，mock 或真实上游应收到你添加的请求头。
3. 临时改坏 `sha256` 或把库改成无效文件，重启后应看到加载失败与审计事件，且其他插件不受影响。

完整规则见 [`docs/features/plugins.md`](../features/plugins.md)。
