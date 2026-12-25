# 路由与重试

路由负责为每条网关请求生成候选（**供应商 × 密钥**）、选择出站协议与地址，并在提交边界之前执行有界重试、回退与冷却。核心实现见 `backend/src/routing/router.cpp`、`backend/src/execution/executor.cpp`、`backend/src/provider/config.cpp`。

## 1. 候选生成与协议选择

选择流程：

1. **策略解析**：按用户 `routing_policies` 匹配，作用域优先级 `user_model` > `user` > `model` > `global`（同作用域精确模型优先于通配、较新的 `updated_at` 优先）；无匹配策略时使用缺省策略（`strategy=priority_weighted`、`max_attempts=gateway.default_max_attempts`）。策略 `config` 可携带 `allowed_protocols`、`allowed_accounts`、`exclude_accounts` 约束候选集。
2. **生效配置物化**：从供应商目录缓存读取每个 `供应商 × 密钥` 的生效配置（全局 < 有序模板 < 供应商 < 密钥，对象深度合并、数组/标量替换）；`base_urls`、`protocols`、`models`、`auth_style` 按各自继承链解析。
3. **过滤**：仅保留 `active` 供应商、`active` 且未冷却（`cooldown_until` 已过或为空）的密钥；要求生效 `base_urls` 非空；按生效 `models` 列表与 `model_mapping`/`models[].upstream` 过滤模型（空列表不限制）；协议级故障 TTL 内跳过该 `(密钥, 协议)`。`capabilities` 中的旧功能开关（`streaming`/`tools`/`json_mode`/`vision` 等）为惰性兼容键，**不参与过滤**，`max_context_tokens` 仅作参考。
4. **出站协议选择**：对候选内每个可用协议按声明顺序检查协议表达能力（`protocolSupportsRequirements`）；**若入站协议可用则优先直连（direct）**，否则使用声明顺序中第一个兼容协议。协议顺序为：密钥 `protocols` 非空 → 密钥列表；否则供应商 `protocols` 非空 → 供应商列表；否则全局默认 `chat, responses, messages`。兼容插件注册的协议 id。
5. **候选排序**（一个候选始终为一个 `供应商 × 密钥`，不按协议拆分）：
   1. 供应商 `priority` 升序（数值越小越优先）——协议偏好不得跨越优先级；
   2. 同优先级内直连候选（`outbound == inbound`）优先于转换协议候选；
   3. 同直连状态内密钥 `consecutive_failures` 较小者优先；
   4. 同健康状态组内按 `account.weight × key.weight` 加权随机洗牌。
6. **插件钩子**：`on_upstream_select` 可修改候选选择（需 `GW_CAP_CANDIDATE_SELECT`，索引须有效，且不能扩大候选集/绕过策略）。

候选携带生效配置、有序 `base_urls`、有序协议选项（首项为选中的出站协议，其余为回退协议）与鉴权方式；候选本身不含明文密钥，执行时才解密。

## 2. 回退与重试

网关仅在**提交边界之前**切换候选、地址或协议重试；一旦上游返回 2xx 或 WebSocket 升级成功即提交，不再切换供应商。

| 场景 | 处理 |
|---|---|
| 连接建立失败/TLS/网络/超时（请求体尚未发送） | 可重试；先尝试同一候选的下一个 `base_url`，再尝试下一个兼容协议选项（重置地址索引）；受最大尝试次数与请求总截止时间约束 |
| HTTP 408 / 429 / 5xx | 对密钥累计失败并按 `gateway.cooldown_seconds` 冷却（429 尊重 `Retry-After`，上限 `gateway.cooldown_max_seconds`），在尝试预算内切换下一候选/回退项 |
| HTTP 401 / 403 | 对密钥做密钥级处理（标记 `invalid`），在尝试预算内切换下一候选；不污染其他密钥 |
| HTTP 404 / 405 | 无功能特征时为**协议级故障**：仅将 `(key, protocol)` 标记为该协议不可用 TTL（`gateway.protocol_failure_ttl_seconds`，默认 60s），不把密钥标记无效/冷却；在预算内尝试同一候选的下一协议选项，再切换下一候选；若响应明确指明某功能不支持则按能力拒绝处理 |
| HTTP 400 / 409 / 413 / 422 | 按 `classifyUpstreamError` 分类：客户端非法请求（结构/字段非法、上下文超长等）直接透传，不逐个候选尝试；能力拒绝（参数/模型不支持某功能）走对应 fallback 或换候选，全部拒绝时透传上游原始状态码与文案；不确定的 4xx 最多换候选试一次且不写标记 |
| 流式能力拒绝（上游明确拒绝 `stream=true`） | 同一候选自动改 `stream=false` 重试一次（同类 fallback 每请求最多一次、受 `max_attempts` 约束），记录 `streaming` 标记；客户端流式时合成合法 SSE，非流式时聚合 JSON |
| Responses WS 上游握手被拒 | 记录 `websocket` 标记；`gateway.allow_ws_http_fallback=true` 时同候选回退 HTTP/SSE，后续请求直接 HTTP/SSE |
| 原生压缩 trigger 被拒 | 记录 `native_compaction` 标记并跳过 a 级降级到 `/responses/compact`（详见 `docs/features/sessions.md`） |
| 请求体已发送后连接中断且未收到响应 | 不重试（可能已在上游执行） |
| 已向客户端输出任何内容后的故障 | 不重试 |

### 2.1 学习标记与自适应降级

- **学习标记**（表 `capability_markers`，迁移 `0009_capability_markers.sql`）粒度固定为 `provider_account + key + model + protocol + feature`；仅 `streaming`、`websocket`、`native_compaction` 可学习。tools/json_schema/vision/reasoning 等无 fallback 的功能不写标记、不剔除候选，仅记录拒绝分类日志并在预算内换候选。
- **TTL 与探测**：`gateway.capability_marker_ttl_seconds` 默认 `86400`（1..2592000）。标记到期后允许一次真实请求探测（`probe_until` 默认 60s 防止并发重复探测）：成功清除标记；失败续期 TTL。命中 Active 标记时直接使用 fallback 路径，不消耗额外上游尝试。
- **配置指纹失效**：标记记录 `base_urls` + 协议选项 + 密钥密文 + `auth_style` 的 SHA-256 指纹；地址/协议/密钥/鉴权变更时旧标记懒删除并视为无标记。
- **防滥用**：单请求同类 fallback 最多触发一次；总尝试次数上限仍由 `max_attempts` 控制；探测复用真实请求，不额外放大流量。
- **可观测与管理**：日志记录 `upstream_error class=...`、`fallback_trigger ...`、`capability_marker_*`、`request_path transport=... streaming_mode=...`（不记录请求正文与密钥）；管理 API `GET /api/capability-markers` 与 `DELETE /api/capability-markers/{id}`，后台 **系统设置 → 已学习不可用** 展示 provider/脱敏密钥前缀/model/protocol/feature/标记与到期时间并可手动清除。
- **ResponseComplete 快照**：插件快照保留 `capabilities` 键名，值改为实际路径信息 `{"outbound_transport":"ws|http","streaming_mode":"native|synthesized|aggregated"}`。

- **地址回退**：候选按生效 `base_urls` 顺序依次尝试（密钥 `base_url` 覆盖时只有该项）；地址回退仅发生在未发送请求体的连接类失败。
- **协议回退**：候选内按有序协议选项逐个尝试；协议级 404/405 只影响当前 `(key, protocol)` 并推进到下一个协议选项。
- **总尝试次数**：由策略 `max_attempts` 决定；无显式策略时若生效配置 `retry.max_attempts`（1..20）存在则覆盖缺省 `gateway.default_max_attempts`。显式策略的 `max_attempts` 作为上限生效。
- **退避**：重试间隔取生效配置 `retry.backoff_ms`（基值）、`retry.backoff_multiplier`（倍率，1..10）、`retry.max_backoff_ms`（上限），按尝试序号指数增长；全局缺省来自 `gateway.retry_backoff_ms` / `retry_backoff_multiplier` / `retry_max_backoff_ms`（默认 0 / 2.0 / 5000ms，即默认不等待）。退避总受请求总截止时间约束。
- 候选耗尽后返回最后一个错误的协议化 HTTP 错误；所有失败 attempt 写入 `request_attempts`（含 HTTP 状态、错误类别、`committed` 标记）。

## 3. 冷却、失效与协议健康

- 401/403：密钥标记 `invalid`（管理员可手动恢复状态）。
- 429/5xx/408：密钥累计连续失败并设置 `cooldown_until`；429 尊重 `Retry-After`，上限 `gateway.cooldown_max_seconds`（默认 300s），缺省 `gateway.cooldown_seconds`（默认 30s）；连续失败达到 `gateway.key_max_consecutive_failures`（默认 10）标记 `invalid`。
- 404/405：只写 `provider_key_protocol_health`（`(key, protocol)` TTL 不可用），不改变密钥 `status`/冷却/连续失败；TTL 到期自动恢复，成功使用该协议时清除记录。
- 一次成功请求清除该密钥的冷却与连续失败计数；密钥级健康与协议级健康相互独立。
- 冷却中的密钥不参与候选选择；协议不可用的密钥仍可通过其他协议服务；管理员可通过 `PATCH /api/provider-keys/{id}` 手动改状态或调整覆盖配置。

## 4. 生效超时与压缩配置

- 每个候选的连接/TTFT/空闲/总超时取分层合并后的 `timeouts.{connect_ms,ttft_ms,idle_ms,total_ms}`；`0` 表示沿用上层，`total_ms` 只能收紧当前请求的全局截止时间，不能延长。
- 自动压缩配置取生效配置的 `compaction`（全局 `session.*` + 运行时设置 < 模板 < 供应商 < 密钥；为兼容旧配置仍读取 `capabilities.compaction` / `capabilities.max_items` / `capabilities.compaction_max_items`，功能开关键本身仍被忽略），详见 `docs/features/sessions.md`。

## 5. 并发与限流

- 全局并发上限 `gateway.max_concurrent_global`（默认 128）；超出返回 429 `concurrency_limit_exceeded`。
- 每用户并发上限：配额策略 `quota_policies.max_concurrent`，缺省 `gateway.max_concurrent_per_user`（默认 8）。
- 每用户每分钟请求数：配额策略 `quota_policies.max_requests_per_minute`，缺省 `admin.api_rate_limit_per_minute`（默认 600）；超出返回 429 `rate_limit_exceeded` 并附 `Retry-After: 60`。

## 6. 路由策略配置字段

`POST/PATCH /api/routing-policies` 的 Body：

| 字段 | 说明 |
|---|---|
| `name` | 策略名称 |
| `scope` | `global`、`user`、`model` 或 `user_model` |
| `user_id` | `scope=user` / `user_model` 时必填 |
| `model_pattern` | 模型匹配（`scope=model` / `user_model` 时生效），缺省 `*` |
| `strategy` | 选择策略，默认 `priority_weighted` |
| `max_attempts` | 最大尝试次数（1..20），缺省 `gateway.default_max_attempts` |
| `config` | 扩展配置 JSON（`allowed_protocols`、`allowed_accounts`、`exclude_accounts` 等） |
| `enabled` | 是否启用，默认 true |

具体候选排序与回退逻辑以 `backend/src/routing/router.cpp`、`backend/src/execution/executor.cpp` 为准。
