# 教程 7：多轮会话与自动压缩

目标：通过 `X-MatrixRouter-Session-Id` 在多次请求间续接上下文，并了解按 item 数量触发的四级自动压缩、无状态会话缓存与手动压缩入口。

前提：`session.enabled=true`（默认），用户有余额与 key。

```bash
BASE=http://127.0.0.1:8080
KEY=mr_<12hex>_<40hex>
```

## 1. 首轮请求

```bash
curl -s -D headers.txt $BASE/v1/chat/completions \
  -H "Authorization: Bearer $KEY" \
  -H 'Content-Type: application/json' \
  -d '{"model":"gpt-4o","messages":[{"role":"user","content":"我叫 Alice，记住我的名字"}]}'

grep -i x-matrixrouter-session-id headers.txt
```

响应头会返回会话 ID（首次不带请求头时服务端生成）：

- 有状态会话由客户端传入 `X-MatrixRouter-Session-Id` 续接；
- 无状态请求也会记录会话：优先使用 `x-session-id`、`session-id`、`x-thread-id`、`thread-id`、`x-conversation-id`、`conversation-id` 请求头，否则基于 `user_id + model + 首条消息` 派生 `st_<sha256>`。

## 2. 续接会话

后续请求带上该头；网关会读取该用户活跃会话消息作为历史，与本次输入合并后发往上游：

```bash
SID=<上一步得到的会话 id>

curl -s $BASE/v1/chat/completions \
  -H "Authorization: Bearer $KEY" \
  -H 'Content-Type: application/json' \
  -H "X-MatrixRouter-Session-Id: $SID" \
  -d '{"model":"gpt-4o","messages":[{"role":"user","content":"我叫什么名字？"}]}'
```

- 会话按用户隔离；会话 ID 不属于当前用户会被拒绝（404 `session_not_found`）。
- 只有终态 `succeeded` 的请求才提交会话；失败/取消不写入历史。

## 3. 触发自动压缩

触发条件**仅**为 IR context input item 数量超过 `session.max_items`（默认 80，可按模板/账号覆盖），保留最近 `session.keep_recent_items`（默认 20）条不压缩。旧 token 阈值配置键已废弃并被忽略。

每次压缩按固定顺序尝试四级降级链，前一级失败自动进入下一级：

1. **Responses 原生 trigger**：上游协议为 OpenAI Responses 且 `native_trigger_enabled` 开启时尝试；在待压缩片段末尾注入 `compaction_trigger` 并取回 compaction item。被上游明确拒绝时记录 `native_compaction` 学习标记，后续请求直接跳过该级。
2. **`/responses/compact` 端点**：同样要求 Responses 上游且 `compact_endpoint_enabled` 开启；可通过 `compact_endpoint_provider` 独立指定供应商。
3. **摘要模型**：配置 `summary_model` 后，经正常 executor 计费/限流/请求记录路径调用（`summary_provider` 可跨供应商，超时 `summary_timeout_ms`），不会递归触发压缩。
4. **本地 Pack 降级**：保留角色结构，不拆散工具调用/结果配对，按 `pack_item_max_chars` 与 `pack_total_max_chars` 截断并复检。

若全部级别失败且 pack 不可用，则 fail-open 发送原始上下文并记录警告。非 Responses 上游会跳过第 1/2 级，把 compaction item 降级为摘要文本。

无状态多轮请求会复用持久化压缩缓存（`session_compaction_cache`，TTL 由 `session.cache_ttl_hours` 控制）：

- 命中条件：新 item 数 `> replaced_count` 且前缀 hash 一致；
- 前缀改写会触发未命中并通过滑动窗口重建，覆盖旧缓存；
- 缓存按 `(user_id, session_id)` 隔离，每会话仅保留一条。

配置方式：修改 `config.example.json` 的 `session.*`，或管理员在 **系统设置 → 自动压缩**（`GET/PUT /api/compaction-config`）中运行时调整。

## 4. 查看与手动压缩

- 多轮长对话后可在后台 `/sessions` 或 `GET /api/sessions` 查看压缩效果；会话详情包含活跃/已压缩消息与 `compaction_cache` 元数据。
- `/sessions` 详情页的 **立即压缩** 按钮对应 `POST /api/sessions/{id}/compact`，立即压缩当前会话前缀并返回级别与前后 item 数（写审计 `session_compacted`）。
- 压缩日志只记录级别、压缩前后 item 数与缓存命中/重建，不记录消息明文。

## 5. 清理与会话删除

- 会话 TTL `session.ttl_hours`（默认 24h），由清理定时器处理；删除会话会级联删除 `session_messages` 与 `session_compaction_cache`，不动账务、用量与审计。
- 用户：`DELETE /api/me/sessions/{id}`；管理员：`DELETE /api/sessions/{id}` 或 `DELETE /api/users/{id}/sessions`（全部）。

规则细节与 `previous_response_id` 见 [`docs/features/sessions.md`](../features/sessions.md)。
