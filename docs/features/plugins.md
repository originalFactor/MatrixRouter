# 原生插件（C ABI v1）

插件以进程内动态库形式运行，通过冻结的 C ABI v1 与网关交互。头文件与示例见 `plugin-sdk/`。实现见 `backend/src/plugins/manager.cpp`。

## 1. ABI 概况

- 头文件：`plugin-sdk/include/mr/gw_plugin.h`
- ABI 主版本 1；工厂通过 `gw_entry(factory_id, abi_major, abi_minor, &factory)` 交付钩子与元数据。
- 边界内不使用 STL/异常/RTTI；字符串/字节以 `gw_string`/`gw_bytes` 传递。
- 钩子同步执行，可被并发调用；借用指针仅在钩子调用期间有效。
- 钩子返回 `GW_*` 错误码，**不得**跨越 ABI 抛出异常。

## 2. 能力位

| 能力 | 位 | 用途 |
|---|---|---|
| `GW_CAP_LOG` | 1<<0 | 写日志 |
| `GW_CAP_METRICS` | 1<<1 | 上报指标 |
| `GW_CAP_REQUEST_KV` | 1<<2 | 请求键值扩展 |
| `GW_CAP_CANDIDATE_SELECT` | 1<<3 | 修改上游候选选择 |
| `GW_CAP_REQUEST_HEADER_MODIFY` | 1<<4 | 增删上游请求头（白名单限制） |
| `GW_CAP_RESPONSE_OBSERVE` | 1<<5 | 观察响应 |

能力位**不是**安全沙箱：插件在进程内运行，拥有宿主进程全部权限。能力位仅用于声明与校验。

## 3. 配置与加载

`plugins` 配置段：

```json
{
  "plugins": {
    "enabled": true,
    "slow_hook_warn_ms": 50,
    "timeout_ms": 500,
    "observation_fail_policy": "fail_open",
    "allow": [
      {
        "id": "example_c",
        "path": "plugins/gw_example_c.dll",
        "sha256": "<64-hex>",
        "factory_id": "default",
        "granted_capabilities": ["log", "request_kv"],
        "fail_policy": "fail_open",
        "config": {}
      }
    ]
  }
}
```

| 字段 | 说明 |
|---|---|
| `id` | 配置标识（必填且唯一，须等于插件包/原生插件 id；`ns:<id>` 形式同样要求去掉前缀后等于插件 id） |
| `path` | 动态库路径，必填 |
| `sha256` | 可选，非空则强制校验库哈希，不匹配拒绝加载 |
| `factory_id` | 传入 `gw_entry` 的工厂 ID |
| `granted_capabilities` | 授权能力位：字符串名 `log` / `metrics` / `request_kv` / `candidate_select` / `request_header_modify` / `response_observe`（别名 `kv`、`header_modify`、`observe`），或位掩码整数 |
| `fail_policy` | 观察类钩子失败策略：`fail_open` / `fail_closed`；缺省取全局 `observation_fail_policy` |
| `config` | 插件配置 JSON |

加载规则：

- 加载 `plugins.allow[]` 中列出的文件。若 `path` 是普通目录，会自动发现其直接子目录中的 QuickJS 包和直接子文件中的 ZIP/DLL。`plugins.enabled=false` 时全部不加载。
- hash 不匹配、请求能力超出授权、ABI 不符、工厂缺失 → 拒绝加载并记录审计事件，其他插件继续加载。
- 策略类钩子（`on_request`、`on_upstream_select`）失败 **fail closed**（拒绝请求/按插件错误处理）；观察类钩子遵循 `fail_policy` 或全局 `observation_fail_policy`。
- 原生插件在启动时加载，也支持管理员热卸载。卸载会等待活动回调退出，再销毁实例并释放动态库。停用会保留插件路径和配置但不加载，启用时立即重新加载并写审计。
- `slow_hook_warn_ms` 触发慢钩子告警，`timeout_ms` 为钩子超时预算。

## 4. 钩子

| 钩子 | 类别 | 说明 |
|---|---|---|
| `on_request` | 策略（fail closed） | 执行前、路由前；可拒绝请求、添加请求头（`GW_CAP_REQUEST_HEADER_MODIFY`）、读写请求 KV |
| `on_upstream_select` | 策略（fail closed） | 候选生成后；可修改候选索引（`GW_CAP_CANDIDATE_SELECT`，索引须 `< candidate_count`），不能扩大候选集或绕过策略 |
| `on_response_chunk` | 观察（按 `fail_policy`） | 流式/响应阶段观察响应内容（`GW_CAP_RESPONSE_OBSERVE`） |
| `on_log` | 观察（按 `fail_policy`） | 写日志（`GW_CAP_LOG`） |

`on_request` 请求头修改被宿主限制：拒绝修改 `authorization`、`x-api-key`、`host`、`content-length`、`cookie`。

## 5. 开发与测试

- 示例：`plugin-sdk/examples/c_plugin/gw_example_c.c`、`cpp_plugin/`。
- 编译测试：`plugin-sdk/tests/abi_header_test.c`（编译期 ABI 头检查，作为对象目标参与构建）。
- 运行时验证：`node scripts\e2e_test.mjs` 覆盖插件加载与钩子执行；管理后台 `/plugins` 与 `GET /api/plugins` 查看加载状态与指标（hook 调用/错误/慢调用计数）。
- ABI v1 冻结、仅可追加；修改头文件须同步 `plugin-sdk/tests/abi_header_test.c` 并在 `docs/decisions.md` 记录。


## 统一扩展接口与扩展能力（阶段 0/1）

原生 ABI v1 与 QuickJS 插件落在同一内部接口 `ExtensionProvider`/`ExtensionPhase`（`backend/include/matrixrouter/plugins/extension.h`）上，共享能力字符串与失败策略：

- 阶段：`IngressRequest / ProviderSelected / UpstreamRequest / ResponseChunk / ResponseComplete / Log`（顺序与语义见 `docs/decisions.md` #18）。
- 能力名（`plugins.allow[].granted_capabilities`）在原有六个之上新增 `middleware_ingress, middleware_provider_selected, middleware_upstream_request, middleware_response_chunk, middleware_response_complete, route_register, frontend_assets, provider_register, provider_custom_protocol, outbound_fetch, persistent_kv, timers, config_schema, secrets, provider_context, user_context, plugin_api`。未授权调用返回错误（原生 `GW_ERR_DENIED`，JS 抛 `capability_denied`）。
- 跨插件 API 需要双方获得 `plugin_api`。QuickJS 插件通过 `import { plugin } from "matrixrouter"` 后调用 `plugin.call("target-plugin", "method", args)`，目标插件导出同名函数。Native 插件通过 `gw_host_api_v2::plugin_call` 调用目标插件，目标插件在 `create_instance` 中通过 `register_extension(GW_EXT_PLUGIN_API_ID, 1, &api)` 注册 `gw_plugin_api`。参数和返回值均为 JSON。
- 原生 ABI 向后兼容：既有结构体与 `GW_ABI_MAJOR=1`/`GW_ABI_MINOR=0` 不变；新增能力通过 host extension 表暴露（`plugin-sdk/include/mr/gw_plugin_ext.h`：`gw_host_api_v2`、`gw_hooks_v2`、`gw_provider_hooks`、`gw_phase_call`/`gw_phase_result`，经 `gw_host_api::extension_get` 查询；插件在 `create_instance` 内用 `gw_host_api_v2::register_extension` 注册 `mr.hooks.v2` / `mr.provider.hooks.v1`）。旧插件无需改动。
- 熔断：超时或连续错误（`plugins.error_budget`/`error_budget_window_seconds`）触发 `plugins.circuit_breaker_seconds` 熔断，可通过 `POST /api/plugins/{id}/reset-circuit` 重置。
- QuickJS 运行时、包格式、JS 宿主 API、线程模型与签到示例见 `docs/features/plugins-quickjs.md`；决策见 `docs/decisions.md` #16–#19。
