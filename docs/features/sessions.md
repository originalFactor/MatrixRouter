# 会话与上下文压缩

会话用于在多次网关请求之间持久化对话历史，并在超过阈值时自动压缩。实现见 `backend/src/session/`、`backend/src/execution/executor.cpp`。

## 1. 请求流程

- 客户端可在请求头携带 `X-MatrixRouter-Session-Id` 续接既有会话；首次请求可不带，成功后响应头返回服务端生成的会话 ID。
- 会话按用户隔离：`X-MatrixRouter-Session-Id` 必须属于当前鉴权用户，否则忽略/拒绝。
- 请求开始读取该用户活跃会话消息作为历史，与本次请求输入合并后发往上游。
- **只有终态 `succeeded` 的请求**才追加会话消息并提交压缩结果；失败、取消、部分失败不提交任何会话状态。
- 会话提交在 SQLite SAVEPOINT 中执行，因此会话失败不会丢失计费。

## 2. 压缩规则

当活跃会话估算 token 超过 `session.compaction_threshold_tokens`（默认 6000）时触发压缩，保留最近约 `session.keep_recent_tokens`（默认 2000）token：

- 不拆散 assistant `tool_use` 与紧随其后的 `tool_result` 对（边界向前扩展）。
- 含图片/thinking 等不透明内容的消息不进入摘要，整体保留在近期窗口。
- 摘要以 `source=gateway_summary` 的 user 消息写回；被摘要的旧消息置 `active=0` 并清空内容，减少敏感数据面。
- 摘要片段长度由 `session.summary_snippet_chars`（默认 400）控制。

## 3. 配置

| 配置 | 默认 | 说明 |
|---|---|---|
| `session.enabled` | `true` | 会话开关 |
| `session.ttl_hours` | `24` | 会话 TTL |
| `session.cleanup_interval_seconds` | `300` | 清理周期 |
| `session.compaction_threshold_tokens` | `6000` | 压缩阈值 |
| `session.keep_recent_tokens` | `2000` | 压缩后保留的近期 token |
| `session.summary_snippet_chars` | `400` | 摘要片段字符数 |

## 4. 存储与删除

- 会话内容以**明文**存储在 SQLite 数据目录（`sessions`、`session_messages`），依赖操作系统文件权限，不承诺静态加密。备份介质按敏感数据管理。
- 过期清理与手动删除只删除 `sessions` 及级联的 `session_messages`，**不**级联删除 `usage` / `billing` / `audit`。
- 删除入口：用户 `DELETE /admin/api/me/sessions/{id}`、管理员 `DELETE /admin/api/sessions/{id}` 或 `DELETE /admin/api/users/{id}/sessions`（全部）。

## 5. Responses `previous_response_id`

Responses 协议的 `previous_response_id` 由网关进程内响应状态缓存展开为完整 `input`（见 `docs/decisions.md` #14、`docs/features/protocol.md`）：

- `store=true` 的响应可跨连接续接；`store=false` 仅同连接可用。
- 缓存 TTL 24h、上限 4096 条；未命中返回 400 `previous_response_not_found`。
- 出口不再携带 `previousResponseId`，始终以完整上下文调用上游。

## 6. 查询与运维

- 用户：`GET /admin/api/me/sessions`、`GET/DELETE /admin/api/me/sessions/{id}`。
- 管理员：`GET /admin/api/sessions`、`GET/DELETE /admin/api/sessions/{id}`。
- 管理后台页面：`/admin/sessions`。
