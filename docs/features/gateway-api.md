# 网关调用与 API 密钥

网关 API 位于 `/v1/*`，面向使用方（终端用户或其程序）调用。与管理 API 分离鉴权。

## 1. 端点

| 方法与路径 | 协议 | 说明 |
|---|---|---|
| `POST /v1/chat/completions` | OpenAI Chat Completions | 非流式 / SSE |
| `POST /v1/responses` | OpenAI Responses HTTP | 非流式 / SSE |
| `GET /v1/responses` + `Upgrade: websocket` | OpenAI Responses WebSocket | 同一路径的 WebSocket 握手 |
| `POST /v1/messages` | Anthropic Messages | 非流式 / SSE |
| `GET /v1/models` | 通用 | 模型列表 |

`/v1/ws/*` 已移除。Responses WebSocket 使用官方路径 `GET /v1/responses`。

## 2. 认证

网关 API key 由用户在 `/account`（或管理员在 `users/{id}/api-keys`）创建，格式 `mr_<12 hex>_<40 hex>`，明文只在创建时返回一次，服务端仅存 SHA-256。

- OpenAI/Responses 协议：`Authorization: Bearer mr_...`
- Anthropic 协议：`x-api-key: mr_...`（也接受 `Authorization: Bearer`）
- WebSocket：在 Upgrade 请求上携带上述任一鉴权头。

非法/停用 key 返回 401。用户停用或 key 吊销后立即失效。

## 3. 请求头与响应头

| 头 | 方向 | 说明 |
|---|---|---|
| `X-MatrixRouter-Session-Id` | 请求/响应 | 可选。请求携带即续接该会话；首次可不带，成功后响应头返回生成的会话 ID |
| `X-MatrixRouter-Request-Id` | 响应 | 网关请求 ID，与 `request_records.id` 对应 |
| `X-MatrixRouter-Trace-Id` | 响应 | 32 位十六进制 trace ID |

请求失败（未成功终态）不会创建或更新会话消息。

## 4. 能力透传、自适应降级与限制

请求在进入执行前经过三层检查：

1. **语义字段校验**：显式拒绝无法等价表达的参数（如 Chat `n>1`、Responses `background`、`conversation` 等），不会静默丢弃。完整拒绝规则见 `docs/protocol-matrix.md`。
2. **模型与协议表达能力**：按生效 `models` 列表（供应商/密钥层）与 `model_mapping` 过滤候选，并按 `protocolSupportsRequirements` 过滤无法表达请求参数的协议；`capabilities` 只保留可选 `models` 白名单与参考性 `max_context_tokens`，旧功能开关（`streaming`/`tools`/`json_mode`/`json_schema`/`vision`/`reasoning`/`websocket`/`native_compaction`）为惰性兼容键，不参与门控或排序。
3. **自适应执行**：请求默认透传，不再预判上游能力。上游明确拒绝流式时同候选自动改 `stream=false` 重试一次并合成 SSE；上游 WS 升级被拒时回退 HTTP/SSE；原生压缩 trigger 被拒时降级到 `/responses/compact` → 摘要 → pack。流式/WS/原生压缩拒绝会按 `provider + key + model + protocol + feature` 学习 SQLite 标记（TTL 默认 24h，到期探测，配置变更失效）；tools/json_schema/vision/reasoning 等无降级功能不写标记，全部候选拒绝时透传上游原始状态码与错误文案。

无可用候选时：存在 `active` 供应商则返回 400 `unsupported_capability`（模型白名单或协议表达能力过滤无匹配），否则返回 503 `no_candidate`。完整 fallback 表与标记机制见 `docs/protocol-matrix.md` 第 1 节。

`GET /v1/models` 聚合所有 `active` 供应商下 `active` 密钥的生效模型列表（密钥 `models` 非空时覆盖供应商 `models`，包含可解析的别名），去重排序；空模型列表表示不限制路由但不额外枚举任意模型名。

## 5. 流式响应

- Chat SSE：`data: {chunk}`，以 `data: [DONE]` 结束。
- Responses SSE：具名事件（`response.created` 等）。
- Anthropic SSE：具名事件 `message_start` … `message_stop`。
- Responses WebSocket：`response.create` 帧，支持 `stream_id` 多 lane（命名 lane 上限 32、in-flight 上限 16、同 lane FIFO）、per-response `sequence_number`、`error` 事件；`response.cancel` 取消当前响应。

网关默认以流式方式调用上游（SSE 或上游 WebSocket），非流式入口只是将 IR 事件聚合后一次性序列化。上游明确拒绝流式时，网关自动以非流式重试并（客户端流式时）合成合法 SSE（含 usage/finish_reason 与工具调用分片）；后续请求根据学习标记直接走非流式。完整降级规则见 `docs/protocol-matrix.md`。

## 6. 错误响应

错误格式随协议：

- OpenAI：`{"error": {"message", "type", "param", "code"}}`
- Anthropic：`{"type": "error", "error": {"type", "message"}}`

常见网关错误码：

| HTTP | `code` | 触发 |
|---|---|---|
| 400 | `invalid_request` / `invalid_json` | 请求体非法或被拒绝的语义字段 |
| 400 | `unsupported_capability` | 存在 active 供应商但没有匹配模型白名单/协议表达能力的候选 |
| 400 | `price_not_configured` | 模型没有生效的价格版本 |
| 404 | `model_unavailable` | 上游返回 404 且无其他可用协议/候选 |
| 401 | `invalid_api_key` | key 无效/停用/用户停用 |
| 402 | `insufficient_balance` | 可用余额不足预留额 |
| 403 | `user_disabled` | 用户已停用 |
| 400 | `previous_response_not_found` | `previous_response_id` 无法解析（缺失或已过期） |
| 429 | `rate_limit_exceeded` / `concurrency_limit_exceeded` | 超过用户每分钟配额或并发上限 |
| 503 | `no_candidate` | 无可用候选（没有任何 active 供应商） |
| 502/504 | 上游相关 | 候选耗尽，返回最后一个错误的协议化映射；能力拒绝且全部候选拒绝时透传上游原始 4xx 状态码/文案 |

错误码全集见 `docs/state-machine.md`。失败 attempt 仍记录在 `request_attempts`。

## 7. 示例

```bash
# OpenAI Chat（流式）
curl -N http://127.0.0.1:8080/v1/chat/completions \
  -H "Authorization: Bearer mr_xxx_yyy" \
  -H "Content-Type: application/json" \
  -d '{"model":"gpt-4o","stream":true,"messages":[{"role":"user","content":"hello"}]}'

# Anthropic Messages（跨协议转换到 Chat 上游）
curl http://127.0.0.1:8080/v1/messages \
  -H "x-api-key: mr_xxx_yyy" \
  -H "Content-Type: application/json" \
  -H "anthropic-version: 2026-10-21" \
  -d '{"model":"claude-sonnet","max_tokens":256,"messages":[{"role":"user","content":"hi"}]}'

# 列出模型
curl http://127.0.0.1:8080/v1/models -H "Authorization: Bearer mr_xxx_yyy"
```

更多协议字段与跨协议映射见 `docs/protocol-matrix.md` 与 `docs/API规范-ChatCompletions-Responses-Messages.md`。
