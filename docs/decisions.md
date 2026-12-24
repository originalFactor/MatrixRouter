# MatrixRouter 决策记录（M0 关闭开放项）

本文件把 `spec.md` 第 9 节与 `plan.md` 第 6 节的 12 个开放项冻结为首发实现基线。后续变更须新增决策记录并保留历史。

| # | 开放项 | 首发决策 |
|---|---|---|
| 1 | 性能验收目标 | 见 `docs/performance.md`：128 并发 SSE 流、非流式本地 mock 500 rps、P95 网关额外延迟 < 100 ms、单连接缓冲硬上限 256 KiB、目标负载下进程 RSS < 512 MiB、请求体上限 4 MiB。均可在配置中调整。 |
| 2 | 预付余额预留规则 | 按请求发生时绑定的 `price_version` 估算：`prompt_est = 请求文本/JSON 字节数/4 + 消息开销`，`completion_est = max_tokens`（缺省 1024），预留额 = 输入估算费用 + 输出估算费用 + `reserve_floor_micros`。余额不足在调用上游前以 HTTP 402 `insufficient_balance` 拒绝。供应商返回 usage 时按实际 usage 结算；缺失时使用网关估算并在 `usage_records.usage_source` 标记 `gateway_estimate`（部分供应商字段 + 部分估算标记 `mixed`）。实际费用超过预留时按实际金额扣款，允许可用余额变为负数，后续请求被 402 拒绝；不截断账单。金额统一使用整数微单位（1e-6 货币单位），费率按“每百万 token 微单位”存储，费用向上取整到微单位。 |
| 3 | 用户身份 | 登录标识为唯一 `username` + 密码（PBKDF2-HMAC-SHA256，210000 次迭代，随机盐）。角色 `admin` / `user`。首发不启用 MFA。邀请制：管理员创建用户生成一次性邀请 token（仅存 hash，默认 7 天过期），用户在 `POST /api/auth/accept-invite` 设置密码。管理员会话为随机 256-bit token（仅存 hash），HttpOnly + SameSite=Strict Cookie（同时支持 `Authorization: Bearer` 便于自动化）；可登出、按用户撤销全部会话、停用用户。网关调用使用独立的 client API key（仅存 SHA-256 hash，明文只在创建时返回一次）。 |
| 4 | 会话数据 | 会话内容以明文存储在 SQLite 数据目录（依赖操作系统文件权限，不承诺静态加密）；默认 TTL 24 小时，后台清理只删除 `sessions` 与级联 `session_messages`，不删除 usage/billing/audit。提供管理员/所有者删除会话接口。备份使用 SQLite 在线备份或停服复制，备份介质按敏感数据管理；到期数据在恢复后由清理任务继续删除。 |
| 5 | 多协议矩阵（被 #13 扩展） | 见 `docs/protocol-matrix.md`。首发支持：文本、函数工具调用（`tools`/`tool_choice`）、JSON mode（`json_object`）、JSON schema（需能力位）、用户消息图片输入（需 `vision` 能力位）、流式与非流式。原 restriction「reasoning 参数仅同协议透传」与「`previous_response_id` 拒绝」已由 #13/#14 更新为跨协议映射与响应状态缓存展开；语义性不支持字段（`n>1`、`background`、`conversation` 等）显式拒绝；未知非语义字段同协议透传、跨协议忽略。 |
| 6 | WebSocket（已由 #14 取代） | 原设计：客户端路径 `/v1/ws/chat/completions`、`/v1/ws/responses`、`/v1/ws/messages`。已被 #14 的 `/v1/responses` Responses WebSocket 取代，原路径已移除。 |
| 7 | 供应商重试 | 仅在上游响应尚未对客户端可见（未提交）时重试。可重试：连接建立失败（请求体尚未发送）、上游 HTTP 408/429/500/502/503/504、401/403（标记 key 失效或冷却并尝试下一候选）、404（模型/端点不可用）。不可重试：400/409/413/422 等请求错误、内容策略错误、请求体发送完成后连接中断且未收到响应（可能已在上游执行，避免重复计费）、已提交输出后的任何故障。429/5xx 对 key 设置冷却（尊重 `Retry-After`，上限 300 秒）。 |
| 8 | Drogon/Trantor 验证 | 固定 Drogon 1.9.14（vcpkg baseline `0cd8f102740ded67d1f23db399054666f3b95c90`）。验证结论见 `docs/transport.md`：Drogon 用于 HTTP/SSE/WS 服务端；上游增量读取/暂停/取消由独立可替换的上游传输适配层实现（OpenSSL + 阻塞 socket 工作线程 + 有界队列），不依赖 Drogon `HttpClient` 的整包回调，也不使用无界队列。 |
| 9 | 主密钥 | 32 字节主密钥来自环境变量 `MATRIXROUTER_MASTER_KEY`（base64 或 hex）或受保护文件 `master_key_file`（不存在时自动生成并以 0600/当前用户 ACL 写入）。供应商 key 使用 AES-256-GCM 加密，密文信封带 key id：`mr1:<keyid>:<base64(nonce|tag|ciphertext)>`。支持配置 `previous_master_keys` 做读取回退；提供 `matrixrouter rekey` 命令把全部上游 key 重加密到当前主密钥。主密钥不得与数据库备份放在同一可读位置。 |
| 10 | sidecar IPC | 仅 loopback HTTP：主进程 `127.0.0.1:8080` 上的 `/internal/sidecar/*` 端点，要求 `X-Sidecar-Token` 常量时间校验，非 loopback 对端默认拒绝。sidecar 主动轮询 claim/heartbeat 并回写结果；任务表在 SQLite，租约 60 秒，幂等键唯一。sidecar 本地状态文件持久化已完成结果，主进程不可用时结果队列有界（最多 256 条）并停止 claim 新任务。 |
| 11 | 插件发布信任 | 仅加载配置 `plugins.allow[]` 白名单中的动态库；每项可指定 `sha256`、`factory_id`、`granted_capabilities`、插件配置 JSON 与失败策略。hash 不匹配或请求 capability 超出授权则拒绝加载并写审计事件。只在启动/受控重启加载，不提供热卸载；禁用通过配置后重启完成并审计。 |
| 12 | 24 小时图表 | 指标：请求数（总数/成功/失败）、prompt/completion/total tokens、用户收入（billing 金额）、供应商成本（usage 成本）、错误数。粒度 15 分钟（96 桶），时间范围 24 小时；时间戳以 UTC 存储与返回，UI 按浏览器本地时区或管理员选择的时区偏移展示；前端每 30 秒轮询刷新。数据从明细表按时间桶聚合，后续如成为瓶颈再增加可重算聚合表。 |

## 后续决策记录

| # | 主题 | 决策 |
|---|---|---|
| 13 | IR 与协议矩阵（2026-12-23） | 统一内部表示为以 Responses item 模型为骨架的 IR（`backend/include/matrixrouter/protocol/ir.h`）：`input[]` item（Message/Reasoning/FunctionCall/FunctionCallOutput/BuiltinToolCall/BuiltinToolOutput/Compaction/Unknown）、统一 content part、tools（Function/Custom/Builtin）、finish reason 超集、usage 原始明细 `raw`、`raw`+`ext` 同协议透传区。入口支持 Chat Completions（非流式/SSE）、Responses（非流式/SSE/WebSocket）、Anthropic Messages（非流式/SSE）；出口支持 Chat（SSE）、Responses（SSE/WebSocket）、Anthropic（SSE）。网关出口始终以流式调用上游，非流式入口由 IR 事件聚合后一次性序列化。reasoning 按文档换算表跨协议映射（有损）；Anthropic GA 2026-10-21 采样参数在发往 Anthropic 上游时剥离；`max_tokens` 缺省补 4096；内置工具仅同协议透传，跨协议过滤候选。详见 `docs/protocol-matrix.md`。 |
| 14 | WebSocket（取代原 #6，2026-12-23） | 移除 `/v1/ws/chat/completions`、`/v1/ws/responses`、`/v1/ws/messages`。Responses WebSocket 入口改为官方路径 `GET /v1/responses`（Upgrade）：`response.create` 帧、`stream_id` 多 lane（命名 lane 上限 32、in-flight 上限 16、同 lane FIFO）、per-response `sequence_number`、错误事件 `error`。`previous_response_id` 由进程内响应状态缓存展开（`store=true` 可跨连接，`store=false` 仅同连接；TTL 24h、上限 4096 条）；`generate:false` 支持空输出 warmup；`response.steer` 与 `content_part_buffer.*` 暂返回 `unsupported_event`。上游 Responses WebSocket 仅在客户端为 Responses WS 且模板 `capabilities.websocket=true` 时优先使用，否则回退 HTTP/SSE（`gateway.allow_ws_http_fallback` 控制是否强制要求 WS）。连接最长 60 分钟。 |
| 15 | 非流式出口替换（2026-12-23） | 上游非流式响应解析仅作为“忽略 `stream=true` 返回 JSON”的兜底；正常路径始终请求上游流式并按 IR 事件聚合。上游响应中途失败时：流式客户端发送协议错误事件；非流式客户端在未发送任何字节前返回协议化 HTTP 错误并按已累计 usage 结算（不切换供应商）。 |

| 16 | QuickJS 运行时与统一扩展接口（取代 #10 与 spec「不运行脚本插件」表述） | 引入内嵌 QuickJS（quickjs-ng v0.18.0）作为二级插件运行时；原生插件（ABI v1）与 QuickJS 插件落地到同一内部扩展接口 `ExtensionProvider`/`ExtensionPhase`（`backend/include/matrixrouter/plugins/extension.h`），共享统一能力声明（`log, metrics, request_kv, candidate_select, request_header_modify, response_observe` 与新增 `middleware_*, route_register, frontend_assets, provider_register, provider_custom_protocol, outbound_fetch, persistent_kv, timers, config_schema, secrets, provider_context, user_context`）、管理员授权（`plugins.allow[]` 白名单 + `granted_capabilities` + manifest 交叉校验，未授权调用返回 `capability_denied`）与失败策略。删除 Node sidecar 进程、`/internal/sidecar/*` 端点、`/api/sidecar/*` 与 `sidecar` 配置段；`sidecar_tasks/sidecar_state` 表保留只读不再写入（可选 `DELETE FROM sidecar_tasks` 清理）。签到逻辑迁移为 QuickJS 插件示例（`plugins/examples/checkin-demo`），任务表改为 `plugin_task`、宿主调度器替代 `runSidecarScheduler`。原有 #11 对原生插件的信任模型继续适用。 |
| 17 | JS 插件包格式与生命周期 | QuickJS 插件以目录或 `.zip` 包分发（`manifest.json` 声明 `id/name/version/entry/type/capabilities/config_schema/frontend/priority/fail_policy/net_allowlist`），`plugins.allow[]` 条目指向目录/zip，`sha256` 可选校验整包摘要（manifest + 文件列表）。加载期校验 id 格式、entry 必须位于包内且拒绝 `..`/绝对路径/符号链接、能力 `requested ⊆ granted`、`config_schema` 校验配置。每个插件独立 `JSRuntime`+`JSContext`（`JS_SetMemoryLimit`、`JS_SetMaxStackSize`、`JS_SetInterruptHandler` 超时中止），并在专用 `PluginJsWorker` 线程执行全部 JS 调用——Drogon IO 线程与 WorkerPool 线程从不执行 JS。管理员可 `POST /api/plugins/{id}/{reload,unload}` 对 QuickJS 插件热重载/卸载（先建新 runtime 成功再切换，失败保留旧实例）；原生插件仍只启动加载、无热卸载（#11）。 |
| 18 | Middleware 顺序、超时与背压 | 钩子阶段顺序：`IngressRequest`（鉴权后、路由前）→ `ProviderSelected` → `UpstreamRequest`（encode + header 组装后、`openHttp` 前）→ `ResponseChunk`（每个 delta 事件，同步调用，WorkerPool 线程阻塞 ≤ `plugins.js_timeout_ms`）→ `ResponseComplete`（`finalize` 结算后，只读观察）→ `Log`。插件按 `priority`（默认 100）+ 注册序排序，原生与 JS 混合排序。策略阶段（Ingress/ProviderSelected/UpstreamRequest/ResponseChunk，以及声明 `middleware_response_chunk` 的插件）fail-closed；观察阶段（ResponseComplete/Log）按插件 `fail_policy`（默认 `fail_open`）。超时/连续错误（`error_budget`/`error_budget_window_seconds`）触发熔断（`circuit_breaker_seconds`），熔断期间跳过该插件并按 fail policy 处理，可 `POST /api/plugins/{id}/reset-circuit` 重置。流式 chunk 不改动 `BoundedStreamQueue` 背压：逐事件调用、禁止无限聚合，patch 仅能改当前 `delta` 文本或 `drop=true`（`drop` 为显式扩展，默认不发）；返回 `abort` 走既有 `pluginAborted` 路径。 |
| 19 | 自定义 Provider 语义 | 阶段 4 起插件可通过 `defineProvider` 声明供应商类型：模式 A（`provider_register`）复用内置三协议，插件提供 `endpointTemplate`/`transform`/`models`/`checkin`/`balance`；模式 B（`provider_custom_protocol`）提供 `buildRequest(irRequest, ctx)` 与 `parseResponseStream(response, ctx)` 生成/解析 IR 事件流。传输（`UpstreamConnection`，超时/取消/重试）、`IRStreamAccumulator` 与 `finalize` 计费仍由宿主负责；插件事件 `sequence` 必须单调递增，违者 fail 该 attempt；取消信号通过 `ctx.signal` 传递并关闭连接；流式中途错误发 `ResponseFailed`，重试仅发生在未提交前。原生侧通过 `GW_EXT_PROVIDER_HOOKS_ID` 扩展表（`gw_provider_hooks`）提供等价能力；`ProviderTemplate.protocol` 接受插件注册的协议 id。 |

| 20 | 计费定价简化（2026-12-24） | 价格版本改为：模型匹配取最长字面量（如记录 `gpt-4o-mini` 与 `gpt-4`，`*gpt-4o-mini*` 解析到前者、`*gpt-4*` 解析到后者）；移除供应商匹配、货币字段（固定 USD）、生效/失效时间改为 5 段 UTC CRON 表达式数组 `effective_crons`（准入分钟任一命中即生效，空数组长期有效）；移除供应商成本（`provider_*` 费率及 `usage_records.provider_cost_micros` 统计），只保留用户扣费。迁移 `0005_price_cron_pricing.sql` 重建 `price_versions`。 |

| 21 | 价格目录同步（2026-12-24） | 新增 `POST /api/price-versions/sync-catalog`：从 `accounting.catalog_url`（默认 `https://pi.dev/api/models`）拉取目录（provider → model → cost，USD/百万 token），归一化模型 ID（去 bedrock `*.`/区域/厂商前缀、openrouter `*/`/`vendor/`/`~` 前缀），按归一化模型名去重并 upsert `price_versions`（精确 `model_pattern`；费率变化才更新并递增 `config_version`）。目录来源在 worker 线程阻塞抓取，结束后经事件循环回复；结果写审计 `price_catalog_synced`。 |

| 22 | Windows TLS 系统证书（2026-12-24） | Windows 下 OpenSSL `set_default_verify_paths()` 不读取系统证书库，导致未配置 `ca_bundle_path` 时公开 CA 的 HTTPS（含目录同步）握手失败。修复：`TransportOptions` 未指定 `ca_bundle_path` 时，用 Win32 CryptoAPI 枚举 `ROOT`/`CA` 系统证书库并把证书加入 SSL 上下文信任库（`X509_STORE_add_cert`），与 POSIX 默认路径行为对齐。 |

| 23 | 价格分页与十进制显示（2026-12-24） | `GET /api/price-versions` 增加 `limit`（默认 20，最大 500）/`offset` 分页并返回 `total`；后台价格表使用通用 `DataPagination` 组件（每页 20）。价格单价在 UI 中以普通十进制 USD/百万 token 显示和录入（`fmtUsdRateFromMicros`/`parseUsdRateToMicros`），存储与 API 仍为整数微单位（1 USD = 1e6 micros），不改变计费语义。 |


## 额外实现约定

- 数据库默认 `data/matrixrouter.db`（SQLite WAL，`foreign_keys=ON`，`busy_timeout=5000`）。
- 时间戳统一 UTC ISO-8601 毫秒精度 `YYYY-MM-DDTHH:MM:SS.sssZ`。
- ID 使用随机 UUIDv4；trace ID 为 32 位十六进制随机串。
- 网关 API key 格式 `mr_<12 hex>_<40 hex>`，存储 SHA-256 hash 与前 12 位展示 prefix。
- 会话跨请求使用请求头 `X-MatrixRouter-Session-Id`（可选）；响应头返回 `X-MatrixRouter-Session-Id`。首次请求可不带，成功后响应头给出服务端生成的 session ID；后续请求带上即可续接历史。请求失败不创建/更新会话消息。
- 管理 API 位于 `/api/*`，网关 API 位于 `/v1/*`，管理 UI 位于 `/dashboard`。
