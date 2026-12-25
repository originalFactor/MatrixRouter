# Request / Attempt 状态机与提交边界

## 1. 状态

```mermaid
stateDiagram-v2
    [*] --> Admitted: 认证 + 参数校验
    Admitted --> Reserved: 原子预留余额 + 并发槽位 + 创建 request_record
    Reserved --> Rejected: on_request 插件拒绝 / 无候选 / 价格缺失
    Reserved --> Attempting: 生成候选 + on_upstream_select
    Attempting --> Attempting: 可重试错误且未提交 → 下一候选
    Attempting --> Committed: 上游 2xx 响应头/首个响应开始交付
    Attempting --> Failed: 不可重试错误 / 候选耗尽
    Committed --> Succeeded: 正常终止事件 + 完整 usage
    Committed --> Partial: 已输出部分内容后上游中断/超时
    Committed --> Cancelled: 客户端断连 / 取消 / 服务关停
    Succeeded --> Settled: 统一幂等结算
    Partial --> Settled
    Cancelled --> Settled
    Failed --> Settled
    Rejected --> Settled
```

- `request_records.status`：`reserved`（预留完成、尚未调用上游）、`in_progress`（已发起 attempt 或已提交）、`succeeded`、`partial`、`failed`、`cancelled`。终态写入与账务结算在同一数据库事务中完成。
- `request_attempts.status`：`started`、`http_error`、`network_error`、`retryable_error`、`succeeded`、`failed`、`cancelled`、`committed_error`。`committed=1` 标记该 attempt 是否已向客户端交付过内容。
- 预留/扣费/释放均写 `wallet_ledger`（不可变，UPDATE/DELETE 触发器拒绝），幂等键：
  - `reserve:<request_id>`
  - `release:<request_id>`
  - `charge:<request_id>`
  重放同一幂等键返回既有分录，不重复变更余额。

## 2. 请求执行顺序

1. 校验网关 API key（hash 查找、active、用户 active）、请求体大小、JSON、协议与模型；按协议解析为统一请求（不支持的字段在此拒绝）。
2. 生成 `request_id`、`trace_id`；解析价格版本（按模型最长匹配并校验生效 CRON，请求开始时绑定 `price_version_id`，后续费率变更不影响该请求）；估算预留额；检查用户并发配额与全局并发上限；在单个事务内：扣减可用余额（reserve 分录）、写 `request_records(status=reserved)`。
3. 同步 `on_request` 插件 hooks（在 worker 线程执行，不在 Drogon event loop）；鉴权/策略类插件失败 fail-closed。插件可通过 `GW_CAP_REQUEST_HEADER_MODIFY` 追加/删除上游请求头，宿主拒绝修改 `authorization`、`x-api-key`、`host`、`content-length`、`cookie`。
4. 生成候选。匹配作用域最具体的策略，过滤不可用密钥、模型和协议。按供应商权重降序、协议直连优先、连续失败次数升序排列，同组按密钥权重加权随机。两级模型列表为空时在工作线程获取并缓存该密钥的上游模型。
5. 同步 `on_upstream_select`（仅 `GW_CAP_CANDIDATE_SELECT` 可修改选择；索引必须 `< candidate_count`，否则按插件错误处理）。宿主验证插件不能扩大候选集或绕过策略。
6. 自动压缩（按 IR context input item 数量 > `max_items` 触发，按 `target_ratio` 与可选 `max_ratio` 选取历史前缀）：读取持久化压缩缓存，命中时复用 `[compressedItem] + 后缀`；未命中/仍超限时按安全边界执行四级降级链（a Responses `compaction_trigger` → b `/responses/compact` → c 摘要模型（内部走正常 executor 计费/限流/记录，禁止递归压缩）→ d 本地 pack），全部失败 fail-open 发送原始上下文。a 级被上游明确拒绝时记录 `native_compaction` 学习标记并跳过后续探测；压缩结果覆盖写 `session_compaction_cache` 并记录级别/前后 item 数/命中或重建日志（不含明文）。
7. 达到 `max_requests` 上限后，在下一次模型调用前轮换上游会话 ID。当前供应商的压缩和摘要调用共享计数。解密 key（AES-256-GCM），编码上游请求，创建 attempt；上游传输在 worker 线程执行。
8. 上游返回 2xx 响应头：
   - 非流式：读取完整响应体（有上限），解析 usage，转换为客户端协议响应；记录 committed。
   - 流式：开始向客户端交付响应（提交边界），增量解码事件 → 归一化事件 → 客户端协议事件 → 有界队列；队列满时暂停读取上游（背压）。
9. 终态：`ExecutionFinalizer` 在互斥保护下只执行一次结算事务：
   - 释放预留（`release` +reserve）并按实际费用扣款（`charge` -actual，允许余额为负）；
   - 写 `usage_records`（供应商 usage JSON、网关估算 JSON、`usage_source`、绑定的 `price_version_id`）；
   - 写 `billing_records`（用户扣费）；
   - 成功时在同一事务提交会话状态：按 `replaceActive` 重写活跃消息（压缩/摘要 item 置前 + 保留消息 + assistant）或追加本轮输入 + assistant；
   - 更新 `request_records` 终态、释放并发槽位。

## 3. 重试与提交边界

- **未提交**：仅在上游响应头/事件尚未对客户端可见之前允许切换候选。
- 可重试错误：连接失败且请求体未发送、HTTP 408/429/500/502/503/504、401/403（key 标记 invalid/冷却）、无功能特征的 404/405（协议级隔离）。
- 能力拒绝（4xx 明确表示参数/模型不支持某功能）：不重试同一路径；流式/WS/原生压缩走自适应 fallback 并记录学习标记，tools/json_schema/vision/reasoning 等在预算内切换下一候选，全部拒绝时透传上游原始状态码与文案。
- 客户端非法请求（400/409/413/422 中结构/字段/上下文错误）：直接透传，不逐个候选尝试；不确定的 4xx 最多换候选试一次且不写标记。
- 不可重试：内容策略、请求体已完整发送后连接中断且未收到响应（避免重复执行/重复计费）、任何已提交后的故障。
- 每个候选默认尝试一次；流式/WS fallback 可在同一候选上追加一次受控重试（单请求同类 fallback 最多一次，且总尝试次数仍受 `max_attempts` 限制）；候选耗尽返回最后一个错误的协议化 HTTP 错误。
- 失败 attempt 也写入 `request_attempts`（含 HTTP 状态、错误类别、是否 committed）；错误类别：`auth`、`rate_limit`、`timeout`、`connect`、`upstream_5xx`、`upstream_4xx`、`capability_rejection`、`ambiguous_invalid`、`websocket_handshake`、`invalid_request`、`content_policy`、`model_unavailable`、`stream_interrupted`、`cancelled`、`plugin_error`、`no_candidate`、`insufficient_balance`、`quota_exceeded`、`price_not_configured`。
- 上游 429/5xx/401/403 设置 key 冷却（`cooldown_until`，尊重 `Retry-After`，上限 300 秒）；成功清除冷却与连续失败计数；连续失败达到阈值（默认 10）标记 `invalid`。

## 4. 取消、超时与关停

- 请求截止时间（默认 120 秒）、首事件超时（默认 30 秒）、空闲超时（默认 60 秒）任一触发 → 取消上游读取（关闭 socket/发送 WS close）→ 已提交则输出协议错误/结束事件，进入 `partial`/`cancelled` 终态。
- 客户端断连（SSE 写失败 / WS close 回调）→ 立即置取消标记并关闭上游连接 → 释放资源，按已累计 usage 估算结算一次。
- 服务关停：停止接受新请求，取消所有活动上游，等待 worker 退出（上限 10 秒），对所有未终态请求执行统一结算（释放未用预留）。启动时对残留 `reserved/in_progress` 记录执行恢复结算：释放预留、标记 `failed`（错误 `gateway_restarted`），不提交会话。
- 每个连接的上游读取缓冲、下游写队列、单 chunk 均有硬上限（默认 256 KiB / 256 KiB / 64 KiB），队列满时上游线程阻塞（背压），不允许无界堆积。

## 5. 会话提交边界

- 只有终态为 `succeeded` 的请求才能提交 `sessions`/`session_messages`；失败、取消、部分失败不提交任何会话消息（准入阶段仅创建空会话行）。压缩/缓存与请求执行交互见 `docs/features/sessions.md`。
- 无状态请求按客户端标识头或 `user_id + model + 首条消息` 派生 `st_<sha256>` 作为会话 ID，同样记录会话并可使用持久化压缩缓存。
- 压缩触发只看 IR context input item 数量（`item_count > max_items`），按 `target_ratio` 和可选 `max_ratio` 选择安全前缀；四级降级链为 a Responses 原生 trigger（仅 Responses 上游且配置开启、未被 `native_compaction` 学习标记跳过）→ b `/responses/compact`（同前提，配置开启）→ c 摘要模型 → d 本地 pack，全部失败 fail-open 发送原始上下文：
  - 切割边界不拆散工具调用/结果对（边界向后扩展），pack 也不拆散配对；
  - 摘要/压缩 item 以 `source=gateway_summary` 写回，且**必须位于保留消息之前**（按新 seq 顺序重写活跃消息）；
  - 旧活跃消息置 `active=0` 并清空内容（减少敏感数据面）；压缩缓存位于 `session_compaction_cache`（每用户每会话一条、带 TTL），会话过期/删除时级联清理。
- 会话过期清理只删 `sessions`（级联 `session_messages`、`session_compaction_cache`），不级联删除 usage/billing/audit（这些表不使用会话外键级联）。
