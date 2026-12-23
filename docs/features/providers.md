# 供应商模板与密钥池

供应商管理用于描述上游协议、地址、能力、模型映射，以及加密存储上游密钥并追踪健康状态。实现见 `backend/src/provider/`、`backend/src/transport/`。

## 1. 层次结构

```text
ProviderTemplate (协议/地址/能力/映射)
  └─ ProviderAccount (实例：endpoint/priority/weight/status)
       └─ ProviderKey[] (加密密钥：status/weight/prefix)
```

- **模板**描述一类上游（如「OpenAI Chat」「Anthropic Messages」），被多个账户共享。
- **账户**是模板下的具体实例（如同一供应商的不同端点），带路由权重与优先级。
- **密钥**属于账户，加密存储，支持多 key 负载均衡与健康追踪。

## 2. 模板字段

| 字段 | 说明 |
|---|---|
| `name` | 名称 |
| `protocol` | `openai_chat` / `openai_responses` / `anthropic_messages` |
| `base_url` | 上游基地址（如 `https://api.openai.com`） |
| `auth_style` | 鉴权头风格，默认 `bearer`；Anthropic 类上游使用 `x-api-key` |
| `model_mapping` | `{"client-model":"upstream-model"}`，未命中原样透传 |
| `capabilities` | 能力位 JSON（见 `docs/protocol-matrix.md`） |
| `nonsecret_headers` | 非敏感固定请求头 `{header: value}` |

`capabilities` 缺省 `streaming=true, tools=true, json_mode=true`，其余（`json_schema`、`reasoning`、`vision`、`websocket`、`native_compaction`）为 `false`；`models` 为空表示接受任意模型，非空时仅匹配列表内模型（在映射后匹配）。

## 3. 账户字段

| 字段 | 说明 |
|---|---|
| `template_id` | 所属模板 |
| `name` | 账户名 |
| `endpoint` | 上游端点路径/URL 覆盖（可选） |
| `priority` | 优先级，数值越小越优先，默认 100 |
| `weight` | 同优先级权重，默认 1 |
| `status` | `active` / `disabled`，默认 `active` |
| `nonsecret_config` | 账户非敏感配置 JSON（含插件签到/余额任务 URL/方法/headers/body/`response_path`/`scale`，见 `plugins-quickjs.md`） |

## 4. 密钥存储与安全

- 明文仅创建时提交（`POST /admin/api/provider-accounts/{id}/keys`，Body `{secret, name?, weight?}`），响应只返回 `prefix`（前 6 位 + `...`）。
- 加密：AES-256-GCM，信封 `mr1:<keyid>:<base64(nonce|tag|ciphertext)>`，绑定上下文 `provider_key`，主密钥来自环境变量或 `master_key_file`。详见 `docs/features/security.md`。
- 状态：`active`、`cooldown`、`invalid`、`disabled`。`invalid` 由连续失败阈值自动标记；冷却见 `docs/features/routing.md`。
- `weight` 控制同账户内 key 的随机权重。
- 密钥轮换：把旧主密钥放入 `previous_master_keys`，新写入用新密钥；随后在后台重新录入密钥完成迁移（详见 `docs/deployment.md` 第 5 节）。

## 5. 健康追踪

- 每次上游尝试记录结果到 `request_attempts`。
- 成功清除该 key 的冷却与连续失败计数；429/5xx/401/403 设置冷却，尊重 `Retry-After`。
- 达到 `gateway.key_max_consecutive_failures`（默认 10）标记 `invalid`。
- 管理员可通过 `PATCH /admin/api/provider-keys/{key_id}` 修改 `status`/`weight`，`DELETE` 删除密钥。

## 6. 上游传输

- 出站使用独立传输层 `backend/src/transport/upstream.cpp`：OpenSSL + 阻塞 socket + `WorkerPool` + 有界队列，不使用 Drogon HttpClient 整包回调。
- 出口始终以流式调用上游（SSE 或 Responses WebSocket）；非流式入口由 IR 事件聚合后序列化。
- TLS 校验系统 CA 或 `ca_bundle_path`；`insecure_skip_tls_verify=true` 仅测试使用。
- 超时：`connect_timeout_ms`、`request_timeout_ms`、`ttft_timeout_ms`、`idle_timeout_ms`。
- 缓冲上限：`max_buffer_bytes`、`max_upstream_chunk_bytes`、`max_upstream_response_bytes`、`max_sse_queue_chunks`。详见 `docs/transport.md`。
