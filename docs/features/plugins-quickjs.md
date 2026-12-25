# QuickJS 插件与签到示例

QuickJS（quickjs-ng）作为二级插件运行时内嵌在网关进程中，与原生 ABI v1 插件共用同一套内部扩展接口、能力授权与失败策略。Node sidecar 进程、`/internal/sidecar/*` 端点与 `sidecar` 配置段已删除；签到/余额逻辑迁为 QuickJS 插件示例 `plugins/examples/checkin-demo/`。

决策记录见 `docs/decisions.md` #16–#19。原生 ABI 见 `docs/features/plugins.md`。

## 1. 包格式与加载

- 插件以**目录**或 `.zip` 归档分发，`plugins.allow[]` 的 `path` 指向目录/zip（`.dll/.so/.dylib` 视为原生）。
- `manifest.json`：

```json
{
  "id": "checkin-demo",
  "name": "签到示例",
  "version": "1.0.0",
  "entry": "index.js",
  "type": "quickjs",
  "capabilities": ["outbound_fetch", "persistent_kv", "timers", "provider_context", "log", "config_schema", "route_register", "frontend_assets"],
  "net_allowlist": ["api.example.com", ".example.org"],
  "frontend": { "assetsDir": "web", "navLabel": "签到", "navKey": "checkin" },
  "config_schema": { "type": "object", "properties": { "interval_minutes": { "type": "integer", "default": 1440 } } },
  "priority": 100,
  "fail_policy": "fail_open"
}
```

- 校验：`id` 匹配 `[a-z0-9][a-z0-9._-]{1,63}`；`entry` 必须位于包内（拒绝 `..`/绝对路径/符号链接）；`allow[].sha256` 可选，对整包摘要（manifest + 文件名/内容哈希，**长度前缀规范编码**）校验；`capabilities` 必须在 `granted_capabilities` 之内，否则拒绝并写审计 `plugin_capability_denied`；`config_schema` 校验最终配置（`allow[].config` 与 `plugin_config` 管理配置合并）。
- `.zip` 归档：条目上限 4096、总解压大小上限 64MiB、逐条校验 CRC32 与解压尺寸、拒绝重复条目与不安全路径。
- 模块求值若返回被拒绝/未决 Promise（顶层 `throw`/`await`），加载失败并记录错误。
- 每个插件独立 `JSRuntime` + `JSContext`：`JS_SetMemoryLimit`（`plugins.js_memory_mb`，默认 64）、`JS_SetMaxStackSize`、`JS_SetInterruptHandler`（超过 `plugins.js_timeout_ms` 即中止）。仅提供宿主模块 `"matrixrouter"` 与包内相对 `.js/.mjs` 模块，不加载 `std/`、`os/`，不允许外部网络 import。

## 2. 配置（`plugins` 段）

| 配置 | 默认 | 说明 |
|---|---|---|
| `plugins.enabled` | `false` | 总开关 |
| `plugins.timeout_ms` | `500` | 原生钩子超时/慢调用阈值 |
| `plugins.js_timeout_ms` | `500` | QuickJS 钩子/导出函数执行超时 |
| `plugins.slow_hook_warn_ms` | `50` | 慢钩子日志阈值 |
| `plugins.circuit_breaker_seconds` | `30` | 熔断持续秒数 |
| `plugins.error_budget` / `error_budget_window_seconds` | `5` / `60` | 窗口内连续错误阈值，触发熔断 |
| `plugins.max_quickjs_plugins` | `32` | QuickJS 插件数量上限（每插件一个线程） |
| `plugins.js_memory_mb` / `js_stack_kb` | `64` / `1024` | 运行时内存/栈上限 |
| `plugins.js_fetch_timeout_ms` | `10000` | 宿主 fetch 默认超时 |
| `plugins.kv_max_bytes` | `4194304` | 每插件持久 KV 配额 |
| `plugins.timer_poll_ms` | `250` | 定时器扫描周期 |
| `plugins.route_rate_limit_per_minute` | `60` | 插件路由默认限流 |
| `plugins.route_max_body_bytes` / `route_max_response_bytes` | `1MiB` / `1MiB` | 插件路由请求/响应上限 |
| `plugins.observation_fail_policy` | `fail_open` | 观察钩子默认失败策略 |
| `plugins.allow[]` | `[]` | 白名单：`id, path, sha256?, granted_capabilities, config, fail_policy, priority, kind, net_allowlist, allow_private, secrets` |

## 3. 能力清单

`log, metrics, request_kv, candidate_select, request_header_modify, response_observe`（与 ABI v1 位等价）以及 `middleware_ingress, middleware_provider_selected, middleware_upstream_request, middleware_response_chunk, middleware_response_complete, route_register, frontend_assets, provider_register, provider_custom_protocol, outbound_fetch, persistent_kv, timers, config_schema, secrets, provider_context, user_context`。未授权调用返回 JS 异常 `code="capability_denied"`（原生侧 `GW_ERR_DENIED`）。能力位**不是**安全沙箱。

## 4. JS 宿主模块 `"matrixrouter"`

```js
import { fetch, kv, requestKv, log, metric, config, secret, timer, ctx, host,
         registerRoute, registerFrontend, defineProvider } from "matrixrouter";
```

- `fetch(url, { method, headers, body, timeoutMs })`：宿主 `UpstreamConnection` 执行（不在 JS 线程阻塞），受**管理员** `allow[].net_allowlist` 约束（manifest `net_allowlist` 与之取真交集，只能收窄，不能放宽）；回环/私网地址需管理员授予 `allow_private`：字面量（含十进制/十六进制/八进制/短形式 IPv4、IPv4-mapped IPv6、`localhost.`）会检查；未授予 `allow_private` 时连接层对解析结果做 **IP pinning**——解析后按 `TransportOptions::ipFilter` 过滤端点（拒绝回环/私网/链路本地/CGNAT/组播/保留/文档等区间），仅连接被接受的地址列表，不再二次解析（无 DNS rebinding 检查—连接 TOCTOU）；超时会被钳制到当前调用剩余 deadline（≤120s）。返回 `{status, ok, headers, text(), json(), bytes()}`。
- `kv.get/set/delete/list`：持久 KV（`plugin_kv`，需 `persistent_kv`）。
- `requestKv.get/set/delete`：请求期 KV（需 `request_kv`，仅钩子内有效）。
- `log.debug/info/warn/error`，`metric(name, value, labels?)`，`config(key?)`。
- `secret(name)`：需 `secrets` 能力；**默认拒绝**——管理员 `allow[].secrets` 必须显式列出 name（否则 `secret_denied`，空名单不允许任何 secret）。`secrets` 条目可为字符串或 `{name, hosts?, scheme?/schemes?}`：配置了 `hosts` 时该 secret 只能发往这些 host（空=插件 net_allowlist），配置了 scheme 时只能走该 scheme；无 scheme 配置时默认只允许 `https`（`allow_private` 环境可用明文 http）。立即按名字解析（未配置抛 `secret_not_found`），返回**不透明句柄对象**（冻结空对象、无任何自有属性/Symbol，既不可枚举也不可读出任何 token）；宿主按该 JS 对象身份登记句柄，只有原对象本身能在 `fetch` 请求头/体中解析为明文，`JSON.stringify` 得 `{}`，`{...ref}` 等克隆/伪造对象一律 `secret_not_found`。任务 `auth_value` 同样以宿登记的不透明句柄下发给 JS（`callExportWithSecret` 注入第一个对象参数），并绑定到该任务的目标 host（任务快照中的 `url`/`template_base_url`，无目标 host 时拒绝发送）。`hosts`/scheme 按每个引用句柄独立校验（交集语义：任一不通过则整次 fetch 拒绝，不能通过并集/组合放宽）。同名的 `secret(name)` 复用同一句柄（并发句柄上限 256），在 `clearSecretTokens`（任务结束）/卸载时失效。
- `timer.setTimeout/setInterval/clear/cron(expr, cb)`：宿主调度，重入时跳过并记 `timer_overlap`。`cron` 支持完整 5 字段 UTC cron（分/时/日/月/周，`*`、列表、范围、步长），表达式非法在注册时抛 `invalid_argument`；`*` 与 `*/1` 视为不限制，`*/n`（n>1）参与日/周 OR 规则。
- `ctx`：当前调用上下文（`requestId, attemptNo, userId, model, protocol, stream, sessionId, provider?`），`user_context`/`provider_context` 门控。
- `host.getUser/getUsageSummary/listProviderAccounts/getProviderAccount/reportCheckin/reportBalance`。
- `plugin.call(pluginId, method, args)`：需 `plugin_api` 能力。调用另一个获得 `plugin_api` 的插件导出的同名函数，参数和返回值使用 JSON。调用方和目标插件不能是同一插件。
- `registerRoute(method, path, [options,] handler)`：仅模块加载期调用、需 `route_register`；路径必须在 `/<ns>/api/` 下。`options = { auth?: "admin"|"user"|"public"（默认 admin）, rateLimitPerMinute?, maxBodyBytes? }`，非法 `auth` 使加载失败。Handler 返回 `{status, contentType?, headers?, body}`，status 限于 100–599；header 名须为合法 RFC 7230 字段名（禁止 CR/LF/冒号/控制符），响应头使用共享禁止清单（`content-length/transfer-encoding/set-cookie/connection/content-type/cache-control/CSP/XFO/nosniff/location/refresh/www-authenticate/ACAO/ACAC/…/HSTS/Vary/COOP/CORP/COEP/Permissions-Policy/Alt-Svc`），上限 64 个、重复（大小写不敏感）拒绝、值禁止 CR/LF 且 ≤4096 字节。传给 handler 的请求头已按共享凭据词表剔除（`authorization/token/secret/key/credential/session/signature/password/cookie/otp/csrf/code/sig/jwt` 等词根）。`public` 档路由仅对 `Origin: null`（插件 iframe 不透明源）返回 `Access-Control-Allow-Origin: null`（无 Allow-Credentials），preflight `OPTIONS` 与公开路由共用每 IP 限流；错误响应（公开路由上的 404/413/429）带 CORS 头。`user` 档仅接受管理会话登录用户。路由路径正则允许 id 含 `.` 与 `_`。
- `registerFrontend({navLabel, navKey, icon, assetsDir})`：托管 `/plugins/<id>/<assetsDir 内文件>`（需 `frontend_assets` 与**未撤销**的管理员会话；仅 `assetsDir` 内文件可读，包代码/manifest 永不暴露；响应 `Cache-Control: private, no-cache`，CSP 含 `base-uri 'none'; form-action 'none'; object-src 'none'`）。未调用时回退 manifest `frontend` 字段（仅当授予 `frontend_assets`）。管理端 iframe 使用 `sandbox="allow-scripts allow-forms"`（无 `allow-same-origin`），插件页为不透明源，不能以同源身份调用管理 API。
- `defineProvider(def)`：阶段 4 自定义供应商定义。内置协议 id（`openai_chat/openai_responses/anthropic_messages`）保留不可占用（`reserved_protocol`）；`def.id` 会自动加上 `<pluginId>.` 命名空间前缀，模板协议引用该命名空间 id。模式 A `endpointTemplate` 与模式 B `buildRequest` 返回的 URL 必须与模板/账户 endpoint 同 scheme+host+port（否则 `plugin_provider_target_denied`）。

**能力门控**（原生与 QuickJS 钩子同规则：未授予能力的钩子根本不被调用、不会收到 payload）：每个阶段除要求相应能力外还必须在授权集中（`capabilityAllowsPhase`）：`IngressRequest`（`middleware_ingress` 或 `request_header_modify`）、`ProviderSelected`（`middleware_provider_selected` 或 `candidate_select`）、`UpstreamRequest`（`middleware_upstream_request`）、`ResponseChunk`/`ResponseComplete`（`middleware_response_chunk`/`middleware_response_complete` 或 `response_observe`）、`Log`（`log`）。未授予能力的钩子**根本不会被调用**（不会收到 payload）。`UpstreamRequest` 阶段传给插件的 `headers` 已剔除 `authorization/x-api-key/api-key/proxy-authorization/cookie/set-cookie/x-goog-api-key/x-auth-token/x-access-token` 等凭据头；插件 `endpoint` patch 仅允许同 scheme+host+port（禁止改 host）。`method` 仅允许 GET/POST/PUT/PATCH/DELETE。决策字段按阶段与能力过滤：`abort` 需要该阶段 middleware 能力；`headers` 仅 ingress+`request_header_modify`；chunk 的 `drop`/`delta` 仅 `middleware_response_chunk`（仅 `response_observe` 的插件不能改写 chunk）；`shortCircuit` 校验 status 100–599 与 header 名/值（无 CRLF）。

**Middleware 导出约定**：模块命名导出 `onRequest / onProviderSelected / onUpstreamRequest / onResponseChunk / onResponseComplete / onLog`，或 `export default { middleware: { ingress, providerSelected, upstreamRequest, responseChunk, responseComplete, onLog }, hooks: {...} }`。返回值：`{continue: true}`、`{headers:{...}}`（`null` 表示删除，黑名单 header 报 `plugin_forbidden_header`）、`{abort: true, errorCode, errorMessage}`、`{drop: true}` / `{delta: "..."}`（ResponseChunk）、`{patch:{endpoint?, headers?, body?}}`（UpstreamRequest）、`{shortCircuit:{status, headers, body}}`（Ingress/Upstream）。

## 5. 线程模型

- 每个 QuickJS 插件有专用单线程 `PluginJsWorker`（队列上限 256）；所有钩子、路由 handler、定时回调、任务函数都在该线程执行。WorkerPool/Drogon IO 线程仅投递并带超时等待，**从不执行 JS**。作业以 `shared_ptr` 持有插件状态与值参数、结果写入互斥保护的结果盒；调用方超时后取消作业，若尚未开始直接丢弃，不会触及已销毁的栈帧。
- 插件任务调度器与定时器扫描在独立后台线程运行（不在 Drogon IO loop）；fetch 完成通过 `wakeup` 投递到该插件的 worker 线程恢复 Promise。
- `fetch` 在插件专属 fetch 线程调用阻塞 `UpstreamConnection`，完成后再投递回 JS 线程 resolve Promise。
- 定时器由 Drogon loop 每 `timer_poll_ms` 轮询触发；同一回调仍运行时跳过。
- 插件路由/前端资源经 `backend/src/ingress/plugin_routes.cpp` 单通配 handler 分发；IO 线程仅做鉴权/限流/大小校验。

## 6. 生命周期与管理 API

- 启动：原生插件先加载，再加载 QuickJS 包（manifest → runtime → 执行入口 → 快照路由/前端/供应商登记 → 接入管线）。
- 热重载/卸载仅限 QuickJS 插件：重载在锁外构建新实例；锁内 `commitJsProviderLocked` 在一个临界区替换该插件的 routes/providers/lifecycle（先全量校验再写入，冲突/失败时回滚旧注册并保留旧实例），成功后换入新实例并 `rebuildOrdered()`，旧实例在锁外 `shutdown()`。带路由/provider 的插件可正常重载。
- 加载期绑定：package `id` 必须等于管理员 `allow[].id`（`ns:<id>` 形式也要求去掉 `ns:` 后等于 package id；`ns:` 只覆盖路由命名空间，不豁免身份绑定），否则 `plugin_id_mismatch`；重复 `id`（含 `foo` 与 `ns:foo`、native 与 native、native 与 QuickJS）的后一个插件被拒绝。插件任务无隐式 fallback：必须绑定 `plugin_id`，仅当恰有一个可处理该任务类型的插件时自动推断，否则入队返回 `plugin_id_required`。`POST /api/plugins/{id}/reload`、`POST /api/plugins/{id}/unload`（`requireAdmin`，写审计 `plugin_reloaded/plugin_unloaded`）；原生插件仍只启动加载（#11）。
- 其它：`GET /api/plugins`（含 `kind, priority, hooks_registered, routes, providers, circuit, frontend`）、`POST /api/plugins/{id}/reset-circuit`、`POST /api/plugins/{id}/config`、`GET /api/plugin-frontends`、`GET /api/plugin-tasks`、`POST /api/plugin-tasks/{id}/cancel`、`POST /api/provider-accounts/{id}/tasks`（手动触发，body `{type, plugin_id?, idempotency_key?}`）。

## 7. 注册账户任务与凭据表单

QuickJS 插件在 `manifest.json` 的 `task_forms` 中按任务类型注册字段，并导出 `onPluginTask(task)` 或同名函数 `checkin`、`balance`。控制台按已加载的插件和实际导出过滤选项。以下清单片段注册两个任务。

```json
{
  "task_forms": {
    "checkin": [
      { "name": "authorization", "label": "Authorization", "required": true, "placeholder": "Bearer …" },
      { "name": "cookie", "label": "Cookie" }
    ],
    "balance": [
      { "name": "authorization", "label": "Authorization", "required": true }
    ]
  }
}
```

每项任务最多 32 个单行凭据字段，空数组表示该任务无需凭据。`name` 在同一表单内唯一，长度为 1 至 64 个字符，可用英文字母、数字、下划线和连字符，保留 `__proto__`、`constructor`、`prototype`。`label` 必填，`required` 默认为 `false`。

宿主按账户、任务类型、插件 ID 加密保存凭据。任务队列记录绑定标识，执行前复核绑定和目标地址。插件用 `task.credentials.authorization` 等不透明引用作为 `fetch` 请求头的完整值。引用只在本次任务内有效，限账户首个基础地址的主机和端口，并受出站授权约束。插件自行决定路径、方法、请求体和结果解析。绑定任务可独立于供应商 API 密钥池运行。

```js
import { fetch } from "matrixrouter";

export async function checkin(task) {
  const base = task.request.template_base_url.replace(/\/+$/, "");
  const response = await fetch(base + "/checkin", {
    method: "POST",
    headers: { authorization: task.credentials.authorization }
  });
  return { ok: response.ok, result: { checked_in: response.ok } };
}
```

### 签到示例（checkin-demo）

`plugins/examples/checkin-demo/`：

- `manifest.json`：声明 `outbound_fetch, persistent_kv, timers, provider_context, secrets, log, config_schema, route_register, frontend_assets`。
- `index.js` 导出 `onPluginTask(task)`。表单绑定时向账户首个基础地址追加 `/checkin` 或 `/balance`，使用填写的 Authorization 和可选 Cookie，余额读取 `data.balance` 并乘以 1000000。
- 旧 URL 配置保留以下处理方式
  - 方法默认签到 `POST`、余额 `GET`；`headers` 原样合并；
  - 认证头通过宿主注入的 `task.auth_value` 引用（`bearer` → `Authorization: Bearer <key>`；`x-api-key` → `X-Api-Key`），明文不进入 JS 变量；
  - 自动补 `Idempotency-Key`；
  - `extractPath` 支持点路径与数组下标（`data.balance`、`data.0.balance`、`data[0].balance`）；
  - `balance_micros = Math.round(numeric * scale)`；`currency = parsed.currency || parsed.balance_currency || config.currency`；
  - 签到成功 `checked_in=true`；返回 `{ok, retryable, httpStatus, result, error}`；
  - 路由 `GET /p-checkin-demo/api/last-checkin` 读取 `kv` 中最近结果；`web/index.html` 作为 iframe 前端入口。
- 宿主调度器 `runPluginTaskScheduler`（`backend/src/plugins/scheduler.cpp`）每 5s 领取到期 `plugin_task`，在插件 JS 线程执行 `onPluginTask`，成功后把 `balance_micros/currency/checked_in` 写回 `provider_accounts`（`balance_micros/balance_currency/last_checkin_at/last_balance_at`）；可重试失败按 `min(300, 5*attempts²)` 秒退避（最多 `plugins.max_task_attempts`，默认 5）；同时扫描 `task_config.sidecar.<type>`（或 `task_config.<type>`，旧 `nonsecret_config` 作为兼容回退）中 `enabled` 的配置按 `interval_minutes` 分桶去重入队（替代原 sidecar 调度）。
- 任务快照字段：`task_type`、`account_id`、`provider_id`、`key_id`、`provider_key_id`、`auth_style`、`template_protocol`、`template_base_url`、`inbound_protocol`、`outbound_protocol`、`url`、`method`、`headers`、`body`、`response_path`、`scale`、`currency`。其中 `template_protocol`/`template_base_url` 保留旧字段名但值为分层生效配置的实际出站协议与基地址（URL 经脱敏）；`provider_id` 为供应商账户 id，`key_id`/`provider_key_id` 为选中的密钥 id（不透明），`inbound_protocol`/`outbound_protocol` 均为生效协议。快照在入库/下发前深度脱敏，不含任何密钥明文（鉴权通过宿主注入的 `task.auth_value` 句柄完成）。

**迁移步骤**（从旧 sidecar 升级）：

1. 删除 sidecar 进程与 systemd/supervisor 单元，删除 `MATRIXROUTER_SIDECAR_TOKEN` 等环境变量。
2. 从配置文件中删除 `sidecar` 段（旧段会被记为未知 key 警告并忽略，不阻断启动）。
3. 在 `plugins.enabled=true` 下把 `plugins/examples/checkin-demo` 目录加入 `plugins.allow[]`，授予所需能力。
4. 供应商账户任务配置建议使用新字段 `task_config`（旧 `nonsecret_config.sidecar.checkin/balance` 仍兼容回退读取）。
5. 旧表 `sidecar_tasks/sidecar_state` 不再写入；确认无需历史后可 `DELETE FROM sidecar_tasks`。
6. 管理后台 **Sidecar** 页面移除，任务改在 **Plugins** 页面查看/取消（`/api/plugin-tasks`）。


## 已知加固缺口（低权限信任仍不满足）

- `fetch` 的出站 IP pinning：只在未授予 `allow_private` 时启用（未启用时解析结果不限）；`allow_private` 仅管理员可授予。未配置 `hosts` 的 secret 仍可在存活期内发往插件 net_allowlist 内 host；未配置过期/任务绑定（任务结束或卸载时全部失效）。
- 脱敏为启发式（header 名含 auth/token/secret/key/credential/session/signature/password 等词即剔除；URL query 参数名含同类词即打码；userinfo 打码、fragment 移除），ctx `provider.endpoint/baseUrl` 与 provider reqCtx/transform ctx 同样脱敏。
- 原生 C ABI `gw_host_api_v2` 多数函数仍为占位（`host.*` 在 JS 侧返回 null）；原生插件无法注册路由/前端资源。
- `registerRoute` 的 `auth:"user"` 仅覆盖管理后台登录用户；`public` 档限流按调用方 IP 分桶。
- 钩子 deadline 仍为 `js_timeout_ms`（默认 500ms）；`drainJobs` 超过 10000 个 pending job 视为失败。
- 重载/卸载在管理 API 请求线程执行（join 可能等待 worker/fetch）。
