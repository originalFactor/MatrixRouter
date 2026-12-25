# 会话与上下文压缩

会话用于在多次网关请求之间持久化对话历史，并在 IR context input item 数量超过阈值时自动压缩。实现见 `backend/src/session/`、`backend/src/execution/executor.cpp`。

## 1. 会话识别与请求流程

- **有状态会话**：客户端在请求头携带 `X-MatrixRouter-Session-Id` 续接既有会话。会话按用户隔离，ID 不属于当前用户时返回 404 `session_not_found`。
- **无状态请求也会记录会话**：未携带 `X-MatrixRouter-Session-Id` 时，网关为请求派生稳定的会话 ID 并在响应头 `X-MatrixRouter-Session-Id` 返回：
  - 优先使用客户端标识头，按顺序检查：`x-session-id`、`session-id`、`x-thread-id`、`thread-id`、`x-conversation-id`、`conversation-id`；
  - 否则使用 `user_id + model + 首条消息` 的规范化 IR JSON 计算 SHA-256；
  - 结果形如 `st_<sha256>`，输入包含 `user_id`，避免跨用户碰撞。
- 有状态请求会把该用户活跃会话历史（`active=1`，按 `seq` 升序）与本次输入合并后发往上游；无状态请求由客户端在每次请求中自行携带完整上下文。
- **只有终态 `succeeded` 的请求**才提交会话轮次与压缩结果；失败、取消、部分失败不提交会话状态（但准入阶段已创建的会话行仍保留，以便后续请求使用）。
- 会话提交在 SQLite SAVEPOINT 中执行，因此会话写入失败不会丢失计费。
- 会话消息以 `_ir_item` 无损保存完整 IR item（包括 Responses `compaction` item 的 `raw` / `encrypted_content`）；读取旧格式行时回退到 legacy `Message` 转换。

## 2. 压缩触发口径

触发条件**只看 IR context input item 数量**，完全不使用 token 估算：

- `countContextItems` 对发往上游的 IR input item 逐项计数：message、reasoning、function_call、function_call_output、builtin tool call/output、compaction、unknown 均计为 1 条，与字节大小、角色、类型无关；instructions 与工具定义不计入 input item。
- 超过 `max_items` 后，按 `max(1, floor(max_items × target_ratio))` 计算目标总条目数，压缩结果占一条。优先在完整用户轮次处切分，工具调用与结果一起处理。
- 设置 `max_ratio` 后，如果预计保留条目数仍超过 `max(1, floor(max_items × max_ratio))`，就压缩全部可压缩历史，并保留末尾的当前用户指令。两个比例均大于 0 且不超过 1。
- 切割边界不会拆散工具调用/结果对（`function_call` ↔ `function_call_output`、内建工具调用 ↔ 输出）；若边界落在配对中间会向更晚位置扩展。
- 全局 `session` 和运行时设置依次由有序模板、供应商、密钥的 `compaction` 覆盖。留空继承上层。
- 旧配置键 `session.compaction_threshold_tokens`、`session.keep_recent_tokens`、`session.summary_snippet_chars` 已移除：加载时忽略并在启动日志输出警告（`config.deprecated_keys`），不再影响压缩行为。

## 3. 四级压缩链

每轮压缩按固定顺序尝试，每一级都可独立开关；前一级失败（网络失败、非 2xx、响应无法解析、空内容等）自动降级到下一级：

1. **a. Responses 原生 compaction trigger**
   - 仅当当前上游协议为 `openai_responses` 且 `native_trigger_enabled` 开启时启用；非 Responses 上游跳过 a/b 两级。是否尝试由压缩配置与学习标记决定，不再依赖模板 `capabilities.native_compaction` 开关。
   - 向当前 Responses 上游发送独立的非流式 `/responses` 辅助请求，在待压缩 segment 末尾追加 `{"type":"compaction_trigger"}`，要求响应 `output` 中包含 `type=compaction` item，并保留其 `id` / `encrypted_content`。
   - 上游以 400/404/405/422 拒绝且分类非认证/限流/客户端非法时，记录 `native_compaction` 学习标记（粒度 `provider + key + model + protocol + feature`）并降级到 b 级；后续请求命中 Active 标记时直接跳过 trigger。500/429/认证失败不写标记。
   - 标记 TTL 由 `gateway.capability_marker_ttl_seconds` 控制（默认 24h）；到期后允许一次真实请求探测，成功清除标记、失败续期；`base_urls`/协议选项/密钥/鉴权变化时配置指纹失效。
   - 生成的 compaction item 在 Responses 上游编码时原样保留；跨协议（Chat/Anthropic）或需要文本摘要时，将 compaction item 降级为摘要文本 item。
2. **b. `/responses/compact` 端点**
   - 仅在 Responses 上游且 `compact_endpoint_enabled` 开启时启用；请求路径由 `compact_endpoint_path` 配置（默认 `/responses/compact`，自动处理 base 以 `/v1` 结尾与路径重复拼接）。
   - 请求使用 Responses 格式（不带 trigger），响应 `output` 解析为 compaction item 或文本摘要。
   - 使用当前供应商、密钥和基础地址，`compact_endpoint_path` 必须是以单个 `/` 开头的相对路径。
3. **c. Summary 摘要模型**
   - 配置 `summary_model` 后启用；`summary_provider` 可独立指定其他供应商/账号。
   - 摘要走正常请求计价、钱包预留与结算、限流和请求记录流程。内部请求跳过递归压缩与会话消息写入。
   - 摘要提示词支持 `{conversation}` 和 `{transcript}`。输入 transcript 与返回摘要按完整文本处理。
   - `summary_model` 为空时跳过该级。
4. **d. 本地 Pack 降级**
   - 按顺序保留全部条目的角色与完整文本，工具调用与结果成对保留。
5. **Fail-open**：所有级别失败且 pack 不可用（或全部关闭）时，记录包含 `fail-open`、压缩前后 item 数与警告的日志，并发送原始未压缩上下文，请求继续由上游处理。

## 4. 持久化压缩缓存

- 表：`session_compaction_cache`（迁移 `0007_session_compaction_cache.sql`），主键 `(user_id, session_id)`，每个会话最多保留一条最后压缩缓存；`session_id` 外键 `ON DELETE CASCADE`。
- 字段：`user_id`、`session_id`、`replaced_count`、`prefix_hash`、`compressed_item_json`、`level`、`created_at`、`updated_at`、`expires_at`。
- 缓存键包含 `user_id`：跨用户读取或写入同一 `session_id` 均被隔离/拒绝；缓存查找会校验 `expires_at`，清理任务删除过期行。
- **命中条件**：`original_items.size() > replaced_count` 且 `hashItemPrefix(original_items, replaced_count)` 与 `prefix_hash` 一致。
  - 命中后使用 `[compressedItem] + original_items[replaced_count..]`。若仍超限，按目标比例重新选择安全前缀，更新原始条目覆盖数与哈希。
  - 未命中且超限时，直接选择一个安全前缀进行压缩。无法安全切分或所有级别失败时放行原始上下文。
- **Prefix hash**：对 IR item 做规范化 JSON 序列化（键排序、省略 `id`、`call_id`、`item_id`、`response_id`、时间戳、`signature`、`cache_control` 等易变字段）后拼接并计算 SHA-256。
- 缓存写入仅在会话存在且属于当前用户时成功；Stateless 请求在准入阶段即创建会话行，因此首次压缩即可写入缓存。

## 5. 写回顺序（seq 修复）

- 会话提交新增 `SessionStore::commitTurnItemsInTx`：
  - `replaceActive=true`（无状态请求恒为 true；有状态请求在缓存命中或重建时为 true）时，将旧 `active=1` 行置为 `active=0`，按新 `seq` 顺序重写：**压缩/摘要 item 必须在最前**，随后是保留的近期消息，最后是本次 assistant 输出。
  - `replaceActive=false` 时追加本次输入 items 与 assistant 输出。
- 压缩/摘要 item 以 `source=gateway_summary` 标记；单元测试与 e2e 均断言活跃消息 `seq` 严格递增且摘要 item 位于保留消息之前。
- 被替换的旧活跃行 `active=0` 且内容置空，减少敏感数据面；会话历史仍可通过 `listAllMessages` 审计其存在性。

## 6. 配置

全局配置位于 `session.*`（见 `config.example.json`），也可在管理员 **系统设置** 或 `GET/PUT /api/compaction-config` 做运行时覆盖（保存在 `system_settings.compaction_config`）：

| 配置 | 默认 | 说明 |
|---|---|---|
| `session.enabled` | `true` | 会话与压缩总开关 |
| `session.ttl_hours` | `24` | 会话 TTL |
| `session.cleanup_interval_seconds` | `300` | 会话/缓存清理周期 |
| `session.max_items` | `80` | 触发压缩的 IR context input item 上限（必须 ≥ 2） |
| `session.target_ratio` | `0.5` | 压缩目标占条目上限的比例 |
| `session.max_ratio` | `null` | 强制压缩阈值比例，空值关闭 |
| `session.native_trigger_enabled` | `true` | 启用 a 级 Responses 原生 trigger |
| `session.compact_endpoint_enabled` | `true` | 启用 b 级 compact endpoint |
| `session.compact_endpoint_path` | `/responses/compact` | 当前供应商下的压缩端点路径，以单个 `/` 开头 |
| `session.summary_enabled` | `true` | 启用 c 级摘要模型 |
| `session.summary_model` | 空 | 摘要模型名；为空时跳过 c 级 |
| `session.summary_provider` | 空 | 摘要可选独立供应商选择器 |
| `session.summary_prompt` | 内置模板 | 摘要 prompt，支持 `{conversation}` |
| `session.timeout_ms` | `15000` | 原生压缩、压缩端点和摘要共享的单次请求超时，单位毫秒，范围 100–600000 |
| `session.pack_enabled` | `true` | 启用 d 级本地 pack 降级 |
| `session.cache_ttl_hours` | `24` | 压缩缓存 TTL（小时） |
| `session.max_requests` | `0` | 每个上游会话可使用的模型调用次数，0 关闭轮换 |

### 上游会话轮换

`max_requests` 独立于压缩触发条件。例如设为 2 时，前两次成功推理使用同一 ID，第三次调用前生成 UUID。当前供应商的原生压缩、压缩端点成功响应和同供应商摘要也消耗次数，外部摘要、本地打包和失败尝试不消耗。压缩用完次数时，主请求会立即使用新 ID。

计数按用户、供应商账户、上游模型和会话隔离。同一 `session-id` 下不同 thread 共用计数。轮换同步更新上游会话标头、已有线程标头和请求体中的 `session_id`、`conversation_id`、`metadata.session_id`、`prompt_cache_key`。客户端 `X-MatrixRouter-Session-Id` 继续关联原始历史。SQLite 表 `upstream_sessions` 保存成功调用后的计数与映射，过期时间随 `session.ttl_hours` 刷新。

## 7. 查询、手动压缩与运维

- 用户：`GET /api/me/sessions`、`GET/DELETE /api/me/sessions/{id}`。
- 管理员：`GET /api/sessions`、`GET/DELETE /api/sessions/{id}`；`GET /api/sessions/{id}` 返回消息列表，并在存在未过期缓存时返回 `compaction_cache`（`replaced_count`、`prefix_hash`、`level`、创建/更新/过期时间）。
- 管理员可在会话详情点击「立即压缩」调用 `POST /api/sessions/{id}/compact`，按同一比例与安全边界选择前缀，保存压缩缓存并更新活跃消息。
- 配置更新写入审计 `compaction_config_updated`。
- 压缩日志记录级别、压缩前后 item 数、缓存命中/重建，以及 `native_compaction` 标记命中/探测/降级（`capability_marker_*`、`fallback_trigger`），**不记录消息明文**。管理员可在 **系统设置 → 已学习不可用** 或 `GET /api/capability-markers` 查看并清除标记。
- 会话与压缩缓存内容以明文存储在 SQLite 数据目录（`sessions`、`session_messages`、`session_compaction_cache`），依赖操作系统文件权限，不承诺静态加密。备份介质按敏感数据管理。
- 过期清理与手动删除只删除 `sessions` 及级联的 `session_messages`、`session_compaction_cache`，**不**级联删除 `usage` / `billing` / `audit`。

## 8. Responses `previous_response_id`

Responses 协议的 `previous_response_id` 由网关进程内响应状态缓存展开为完整 `input`（见 `docs/decisions.md` #14、`docs/features/protocol.md`）：

- `store=true` 的响应可跨连接续接；`store=false` 仅同连接可用。
- 缓存 TTL 24h、上限 4096 条；未命中返回 400 `previous_response_not_found`。
- 出口不再携带 `previousResponseId`，始终以完整上下文调用上游。
