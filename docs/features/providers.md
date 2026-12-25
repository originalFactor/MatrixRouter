# 供应商模板、账户与密钥池

模板共享请求头、超时、重试与上下文压缩设置。供应商管理地址、权重、模型列表与映射，每个密钥独立配置协议与认证。实现见 `backend/src/provider/`、`backend/src/transport/`。

## 1. 层次与合并规则

```text
Global（配置 + 运行时压缩设置）
  └─ ProviderTemplate[]（按顺序深度合并公共配置）
       └─ ProviderAccount（模板列表、base_urls、weight、models、model_mapping、task_config、层级覆盖）
            └─ ProviderKey[]（加密密钥、protocols、models、auth_style、weight、config）
```

- **配置层级**：`headers`、`timeouts`、`retry`、`compaction` 自全局层开始，依次叠加有序 `template_ids`、供应商 `config`、密钥 `config`。
- **合并语义**：对象递归深度合并，数组与标量整体替换（后者覆盖前者）。
- **全局层**：由 `config.json` 生成——`timeouts` 取 `gateway.connect_timeout_ms`/`ttft_timeout_ms`/`idle_timeout_ms`/`request_timeout_ms`，`retry` 取 `gateway.default_max_attempts` 与重试退避配置，`compaction` 取 `session.compaction` 及 `/api/compaction-config` 运行时配置；默认协议顺序为 `chat`、`responses`、`messages`。
- 全池共用供应商的 `base_urls`，协议和认证方式取自密钥。模型选择规则见第 5 节。
- **物化缓存**：每个候选在选路时物化生效配置并缓存（按数据库实例 + 全局变更代数/签名）；模板、供应商、密钥或运行时设置变更会立即使缓存失效。
- 一个候选 = 一个 `供应商 × 密钥`；候选携带生效配置、有序 `base_urls`、有序协议选项与鉴权方式，不会按协议把一个候选拆成多个候选。

## 2. 模板字段

模板只包含公共配置；新模型下不再写入协议、地址、鉴权方式与模型列表。

| 字段 | 说明 |
|---|---|
| `name` | 模板名称 |
| `headers`（兼容 `nonsecret_headers`） | 非敏感固定请求头 `{header: value}` |
| `timeouts` | `{connect_ms, ttft_ms, idle_ms, total_ms}`，`0` 表示沿用上层 |
| `retry` | `{max_attempts, backoff_ms, backoff_multiplier, max_backoff_ms}`；`max_attempts` 范围 1..20 |
| `compaction` | 上下文压缩覆盖项，如 `max_items`、`target_ratio`、`max_ratio`、`max_requests`、`timeout_ms`、`summary_model`、`summary_provider`、`cache_ttl_hours` 等（详见 `docs/features/sessions.md`） |


## 3. 供应商字段

| 字段 | 说明 |
|---|---|
| `name` | 供应商名称 |
| `template_ids` | 有序模板 ID 列表（可选）；按顺序深度合并，后者覆盖前者 |
| `base_urls` | 有序 HTTP(S) 上游基地址列表（至少一个），按顺序回退；如 `["https://api.example.com/v1", "https://backup.example.com/v1"]` |
| `models` | 上游模型 ID 字符串数组，非空时统一应用到全池 |
| `model_mapping` | 客户端名称到上游名称的映射，支持替换和别名 |
| `task_config` | 签到和余额任务分别绑定 `plugin_id`，按插件表单填写 `credentials`，可设置定时执行；Telegram 任务使用 `account`、`bot`、`command`、可选 `buttonText` 和 `interval`；兼容旧 `nonsecret_config` |
| `config` | 层级覆盖配置 JSON（`headers`、`timeouts`、`retry`、`compaction`），深度合并到模板层之上 |
| `weight` | 默认 1，数值越大越先尝试 |
| `status` | `active` / `disabled`，默认 `active` |

兼容字段 `template_id`、`endpoint`、`nonsecret_config` 分别对应单模板、单地址和任务配置。

## 4. 密钥字段与安全

| 字段 | 说明 |
|---|---|
| `secret` | 明文仅在创建时提交（`POST /api/provider-accounts/{id}/keys`），响应只返回 `prefix`（前 6 位 + `...`） |
| `name` | 密钥名称，默认 `default` |
| `weight` | 供应商权重、协议匹配与健康状态相同时的随机权重，默认 1 |
| `protocols` | 按顺序填写协议 ID，支持插件协议。留空采用 `chat, responses, messages` |
| `models` | 上游模型 ID 字符串数组，供应商列表为空时生效 |
| `auth_style` | `bearer`（默认）或 `x-api-key` |
| `config` | 可选层级覆盖配置（深度合并到供应商生效配置之上） |
| `status` | `active` / `cooldown` / `invalid` / `disabled` |

- 加密：AES-256-GCM，信封 `mr1:<keyid>:<base64(nonce|tag|ciphertext)>`，绑定上下文 `provider_key`，主密钥来自环境变量或 `master_key_file`。详见 `docs/features/security.md`。
- 密钥轮换：把旧主密钥放入 `previous_master_keys`，新写入用新密钥；随后在后台重新录入密钥完成迁移（详见 `docs/deployment.md` 第 5 节）。
- 管理员可通过 `PATCH /api/provider-keys/{key_id}` 更新 `status`/`weight`/`name` 以及 `protocols`/`models`/`auth_style`/`config`，`DELETE` 删除（存在历史请求记录时改为禁用）。

## 5. 模型过滤与 `/v1/models`

- 供应商列表非空时，全池密钥统一使用该列表。控制台禁用密钥模型编辑，清空供应商列表后恢复各密钥原有配置。
- 两级列表都为空时，首次列出模型或路由请求会使用该密钥的认证和有效请求头，按地址顺序向上游发送 `GET {base_url}/models`，读取 `data[].id`。成功结果缓存 5 分钟，失败后 15 秒内复用空结果。配置变更会清除缓存。获取失败或列表为空时，该密钥没有可匹配的内置协议模型。插件协议可使用自身声明的模型。
- `model_mapping` 单独配置在供应商上，例如 `{"fast":{"upstream":"m1","mode":"replace"},"pro":{"upstream":"m2","mode":"alias"}}`。路由将客户端名称转换为上游原名，再匹配生效列表。字符串简写 `{"pro":"m2"}` 等同于别名。
- `GET /v1/models` 聚合活跃账户和活跃密钥的模型并去重排序。上例中，若列表为 `["m1","m2"]`，则展示 `fast`、`m2` 和 `pro`。替换只影响该供应商的展示，客户端仍可直接请求列表内的上游原名。
- 密钥模型过滤在选路阶段强制执行：只有匹配生效列表的候选才能转发推理请求。

## 6. 健康追踪与协议级故障隔离

- 每次上游尝试记录结果到 `request_attempts`。
- **密钥级失败**：401/403 将密钥标记为 `invalid`；429/5xx 设置密钥冷却（尊重 `Retry-After`，上限 `gateway.cooldown_max_seconds`）并累计连续失败，达到 `gateway.key_max_consecutive_failures`（默认 10）标记 `invalid`；408 可重试。
- **协议级失败**：HTTP 404/405（无功能特征）视为端点/方法不可用，仅将 `(key, protocol)` 在 `gateway.protocol_failure_ttl_seconds`（默认 60s，范围 1..86400）内标记为不可用，**不会**把密钥标记为 `invalid` 或冷却；该密钥仍可通过其他协议使用，TTL 到期后自动恢复。
- **能力拒绝与学习标记**：上游明确拒绝流式、WebSocket 升级或原生压缩时，按 `provider_account + key + model + protocol + feature` 持久化学习标记（SQLite `capability_markers`，TTL `gateway.capability_marker_ttl_seconds` 默认 24h，到期允许一次真实请求探测，配置指纹变化自动失效）；tools/json_schema/vision/reasoning 等无降级功能不写标记、不剔除候选。详见 `docs/features/routing.md` 与 `docs/protocol-matrix.md`。
- 一次成功请求清除该密钥的冷却与连续失败计数（协议级故障记录在成功使用该协议时清除）。
- 管理 API 的账户详情/密钥列表返回 `protocol_health` 映射（协议 → 不可用截止时间），后台密钥池也展示当前不可用协议。
- 管理员可通过 `PATCH /api/provider-keys/{key_id}` 手动改状态或清除覆盖配置。

## 7. 升级已有配置

迁移 `0010` 将已有密钥继承的协议和认证写入密钥配置，将旧模板与内联映射合并到供应商，模型列表转换为上游名称。多个密钥对同一别名指定不同目标时，按创建时间、ID 升序合并，后者覆盖前者。请核对冲突别名、原密钥独立地址和供应商权重。旧 `priority` 退出选路，所有密钥使用供应商的地址列表。磁盘数据库在迁移前自动备份到同目录。

## 8. 上游传输

- 出站使用独立传输层 `backend/src/transport/upstream.cpp`：OpenSSL + 阻塞 socket + `WorkerPool` + 有界队列，不使用 Drogon HttpClient 整包回调。
- 默认以流式调用上游（SSE 或 Responses WebSocket），非流式入口由 IR 事件聚合后序列化；上游明确拒绝流式时自动改非流式重试一次（客户端流式则合成 SSE），上游拒绝 WS 升级时回退 HTTP/SSE，并记录学习标记。
- TLS 校验系统 CA 或 `ca_bundle_path`；`insecure_skip_tls_verify=true` 仅测试使用。
- 超时：全局 `gateway.*_timeout_ms` 开始，叠加分层 `timeouts`（`connect_ms`、`ttft_ms`、`idle_ms`、`total_ms`），单候选生效超时不会超过请求总截止时间。
- 缓冲上限：`max_buffer_bytes`、`max_upstream_chunk_bytes`、`max_upstream_response_bytes`、`max_sse_queue_chunks`。详见 `docs/transport.md`。
