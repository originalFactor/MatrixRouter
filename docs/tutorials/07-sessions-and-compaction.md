# 教程 7：多轮会话与自动压缩

目标：通过 `X-MatrixRouter-Session-Id` 在多次请求间续接上下文，并触发自动压缩。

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

响应头会返回服务端生成的 `X-MatrixRouter-Session-Id`（首次请求可不带）。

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

- 会话按用户隔离；会话 ID 不属于当前用户会被忽略/拒绝。
- 只有终态 `succeeded` 的请求才提交会话；失败/取消不写入历史。

## 3. 触发自动压缩

当活跃会话估算 token 超过 `session.compaction_threshold_tokens`（默认 6000）时，网关自动：

- 保留最近约 `session.keep_recent_tokens`（默认 2000）token；
- 不拆散 `tool_use` 与紧随的 `tool_result` 对；
- 含图片/thinking 的消息整体保留；
- 以 `source=gateway_summary` 的 user 消息写回摘要，并把被摘要的旧消息置 `active=0` 且清空内容。

多轮长对话后可在后台 `/admin/sessions` 或 `GET /admin/api/sessions` 查看压缩效果。

## 4. 清理与会话删除

- 会话 TTL `session.ttl_hours`（默认 24h），由清理定时器处理；删除会话只删 `sessions`/`session_messages`，不动账务、用量与审计。
- 用户：`DELETE /admin/api/me/sessions/{id}`；管理员：`DELETE /admin/api/sessions/{id}` 或 `DELETE /admin/api/users/{id}/sessions`（全部）。

规则细节与 `previous_response_id` 见 [`docs/features/sessions.md`](../features/sessions.md)。
