# 供应商模板、账户与密钥池

供应商配置采用分层模型：**全局 < 模板 < 供应商 < 密钥**。上游地址、鉴权方式、默认协议与模型列表由供应商/密钥层描述，模板只保存可复用的公共配置（请求头、能力、模型映射、超时、重试与压缩）。实现见 `backend/src/provider/`、`backend/src/transport/`。

## 1. 层次与合并规则

```text
Global（配置 + 运行时压缩设置）
  └─ ProviderTemplate[]（按顺序深度合并公共配置）
       └─ ProviderAccount（模板列表、base_urls、auth_style、protocols、models、task_config、层级覆盖）
            └─ ProviderKey[]（加密密钥 + 可选 protocols/models/base_url/auth_style/config 覆盖）
```

- **配置层级**：`headers`、`capabilities`、`model_mapping`、`timeouts`、`retry`、`compaction` 自全局层开始，依次叠加有序 `template_ids`、供应商 `config`、密钥 `config`。
- **合并语义**：对象递归深度合并，数组与标量整体替换（后者覆盖前者）。
- **全局层**：由 `config.json` 生成——`timeouts` 取 `gateway.connect_timeout_ms`/`ttft_timeout_ms`/`idle_timeout_ms`/`request_timeout_ms`，`retry` 取 `gateway.default_max_attempts` 与重试退避配置，`compaction` 取 `session.compaction` 及 `/api/compaction-config` 运行时配置；默认协议顺序为 `chat`、`responses`、`messages`。
- **生效优先级**：`protocols`：密钥列表 > 供应商列表 > 全局默认顺序；`base_urls`：密钥 `base_url` > 供应商 `base_urls`；`auth_style`：密钥 > 供应商 > `bearer`；`models`：密钥非空列表 > 供应商列表；`config` 始终按键值深度合并。
- **物化缓存**：每个候选在选路时物化生效配置并缓存（按数据库实例 + 全局变更代数/签名）；模板、供应商、密钥或运行时设置变更会立即使缓存失效。
- 一个候选 = 一个 `供应商 × 密钥`；候选携带生效配置、有序 `base_urls`、有序协议选项与鉴权方式，不会按协议把一个候选拆成多个候选。

## 2. 模板字段

模板只包含公共配置；新模型下不再写入协议、地址、鉴权方式与模型列表。

| 字段 | 说明 |
|---|---|
| `name` | 模板名称 |
| `headers`（兼容 `nonsecret_headers`） | 非敏感固定请求头 `{header: value}` |
| `capabilities` | 仅 `models` 白名单与参考性 `max_context_tokens`（见下）；旧功能开关为惰性键，不报错、不生效 |
| `model_mapping` | `{"client-model":"upstream-model"}`，未命中原样透传 |
| `timeouts` | `{connect_ms, ttft_ms, idle_ms, total_ms}`，`0` 表示沿用上层 |
| `retry` | `{max_attempts, backoff_ms, backoff_multiplier, max_backoff_ms}`；`max_attempts` 范围 1..20 |
| `compaction` | 上下文压缩覆盖项，如 `max_items`、`keep_recent_items`、`summary_model`、`summary_provider`、`cache_ttl_hours` 等（详见 `docs/features/sessions.md`） |

- `capabilities` 仅保留可选模型白名单 `models` 与参考性的 `max_context_tokens`（如 `{"models":["m1"],"max_context_tokens":128000}`）；`max_context_tokens` 不参与路由门控。历史 `capabilities.models` 已在迁移时复制到引用该模板的供应商 `models`；模板层不再承载模型过滤。旧功能开关（`stream`/`streaming`/`tools`/`json_mode`/`json_schema`/`reasoning`/`vision`/`websocket`/`native_compaction`）双读兼容、不报错但不生效；已应用迁移 `0002` 中保留的旧键无害，无需手工清理。
- 旧字段 `protocol`、`base_url`、`auth_style` 仅作为只读兼容字段保留（旧管理 API 请求仍可传入并创建/读取，迁移后运行时不再从模板差异字段取协议/地址/鉴权）；`models` 属于供应商/密钥层。

## 3. 供应商字段

| 字段 | 说明 |
|---|---|
| `name` | 供应商名称 |
| `template_ids` | 有序模板 ID 列表（可选）；按顺序深度合并，后者覆盖前者 |
| `base_urls` | 有序上游基地址列表（至少一个），按顺序回退；如 `["https://api.example.com/v1", "https://backup.example.com/v1"]` |
| `auth_style` | 鉴权头风格：`bearer`（默认）或 `x-api-key` |
| `protocols` | 默认协议顺序（`chat` / `responses` / `messages`，亦接受旧名 `openai_chat` 等）；空时继承全局默认 `chat,responses,messages` |
| `models` | 模型列表 JSON 数组：字符串或 `{"name":"alias","upstream":"upstream-model"}`；空数组表示不限制；非空时仅匹配列表（含别名映射）并参与 `/v1/models` 聚合 |
| `task_config` | 插件签到/余额任务配置（URL/方法/headers/body/`response_path`/`scale` 等，见 `plugins-quickjs.md`）；兼容旧 `nonsecret_config` |
| `config` | 层级覆盖配置 JSON（`headers`、`capabilities`、`model_mapping`、`timeouts`、`retry`、`compaction`），深度合并到模板层之上 |
| `priority` | 优先级，数值越小越优先，默认 100 |
| `weight` | 权重，默认 1；与密钥权重相乘作为加权随机权重 |
| `status` | `active` / `disabled`，默认 `active` |

兼容字段：`template_id`（单模板，映射为 `template_ids` 首项）、`endpoint`（映射为单元素 `base_urls`）、`nonsecret_config`（映射为 `task_config`）仍可传入并读取；新建/更新应使用新字段。旧模板创建时携带的协议/地址/鉴权/`capabilities.models` 会被引用它的旧形态供应商自动复制到供应商字段。

## 4. 密钥字段与安全

| 字段 | 说明 |
|---|---|
| `secret` | 明文仅在创建时提交（`POST /api/provider-accounts/{id}/keys`），响应只返回 `prefix`（前 6 位 + `...`） |
| `name` | 密钥名称，默认 `default` |
| `weight` | 同优先级候选的加权随机权重，默认 1 |
| `protocols` | 协议子集覆盖（空数组继承供应商默认顺序）；仅使用列表内协议 |
| `models` | 模型列表覆盖（空数组继承供应商列表；非空时完全替换供应商列表） |
| `base_url` | 可选基地址覆盖（空/null 继承供应商 `base_urls`） |
| `auth_style` | 可选鉴权风格覆盖（空/null 继承供应商） |
| `config` | 可选层级覆盖配置（深度合并到供应商生效配置之上） |
| `status` | `active` / `cooldown` / `invalid` / `disabled` |

- 加密：AES-256-GCM，信封 `mr1:<keyid>:<base64(nonce|tag|ciphertext)>`，绑定上下文 `provider_key`，主密钥来自环境变量或 `master_key_file`。详见 `docs/features/security.md`。
- 密钥轮换：把旧主密钥放入 `previous_master_keys`，新写入用新密钥；随后在后台重新录入密钥完成迁移（详见 `docs/deployment.md` 第 5 节）。
- 管理员可通过 `PATCH /api/provider-keys/{key_id}` 更新 `status`/`weight`/`name` 以及 `protocols`/`models`/`base_url`/`auth_style`/`config`，`DELETE` 删除（存在历史请求记录时改为禁用）。

## 5. 模型过滤与 `/v1/models`

- 生效模型列表 = 密钥 `models` 非空时取密钥列表，否则取供应商 `models`；两者皆空表示不限制模型（接受任意客户端模型名）。
- 非空列表按模型名或上游映射结果匹配（`model_mapping` 与 `models[].upstream` 均生效），并据此过滤路由候选。
- `GET /v1/models` 聚合所有 `active` 供应商下 `active` 密钥的生效模型（含可解析的别名键），去重并按名称排序；被所有密钥覆盖掉的供应商默认模型不会出现。
- 密钥模型过滤在选路阶段强制执行：模型不在生效列表内时不会产生候选，也不会访问上游。

## 6. 健康追踪与协议级故障隔离

- 每次上游尝试记录结果到 `request_attempts`。
- **密钥级失败**：401/403 将密钥标记为 `invalid`；429/5xx 设置密钥冷却（尊重 `Retry-After`，上限 `gateway.cooldown_max_seconds`）并累计连续失败，达到 `gateway.key_max_consecutive_failures`（默认 10）标记 `invalid`；408 可重试。
- **协议级失败**：HTTP 404/405（无功能特征）视为端点/方法不可用，仅将 `(key, protocol)` 在 `gateway.protocol_failure_ttl_seconds`（默认 60s，范围 1..86400）内标记为不可用，**不会**把密钥标记为 `invalid` 或冷却；该密钥仍可通过其他协议使用，TTL 到期后自动恢复。
- **能力拒绝与学习标记**：上游明确拒绝流式、WebSocket 升级或原生压缩时，按 `provider_account + key + model + protocol + feature` 持久化学习标记（SQLite `capability_markers`，TTL `gateway.capability_marker_ttl_seconds` 默认 24h，到期允许一次真实请求探测，配置指纹变化自动失效）；tools/json_schema/vision/reasoning 等无降级功能不写标记、不剔除候选。详见 `docs/features/routing.md` 与 `docs/protocol-matrix.md`。
- 一次成功请求清除该密钥的冷却与连续失败计数（协议级故障记录在成功使用该协议时清除）。
- 管理 API 的账户详情/密钥列表返回 `protocol_health` 映射（协议 → 不可用截止时间），后台密钥池也展示当前不可用协议。
- 管理员可通过 `PATCH /api/provider-keys/{key_id}` 手动改状态或清除覆盖配置。

## 7. 迁移与兼容（双读）

迁移 `0008_provider_layering.sql` 新建侧表并保留旧列：

- `provider_template_configs`：模板公共配置（`config_json`）。
- `provider_account_settings`：`template_ids`、`base_urls`、`auth_style`、`protocols`、`models`、`task_config`、`config`。
- `provider_key_settings`：密钥 `protocols`、`models`、`base_url`、`auth_style`、`config`。
- `provider_key_protocol_health`：`(key_id, protocol)` 不可用截止时间与最近错误。

迁移在 C++ 中幂等复制旧结构：每个引用旧模板的供应商获得模板的 `protocol` → `protocols`、`base_url` → `base_urls`（供应商 `endpoint` 覆盖优先作为首个 `base_url`）、`auth_style`、`model_mapping`（写入 `config.model_mapping`）与 `capabilities.models` → `models`。旧列保持只读兼容并可被双读回退。存在待执行迁移时，非内存数据库会在迁移前自动备份同目录文件为 `<database>.bak-<毫秒时间戳>-<随机hex>`；写入新配置一律使用新表/新字段。

## 8. 上游传输

- 出站使用独立传输层 `backend/src/transport/upstream.cpp`：OpenSSL + 阻塞 socket + `WorkerPool` + 有界队列，不使用 Drogon HttpClient 整包回调。
- 默认以流式调用上游（SSE 或 Responses WebSocket），非流式入口由 IR 事件聚合后序列化；上游明确拒绝流式时自动改非流式重试一次（客户端流式则合成 SSE），上游拒绝 WS 升级时回退 HTTP/SSE，并记录学习标记。
- TLS 校验系统 CA 或 `ca_bundle_path`；`insecure_skip_tls_verify=true` 仅测试使用。
- 超时：全局 `gateway.*_timeout_ms` 开始，叠加分层 `timeouts`（`connect_ms`、`ttft_ms`、`idle_ms`、`total_ms`），单候选生效超时不会超过请求总截止时间。
- 缓冲上限：`max_buffer_bytes`、`max_upstream_chunk_bytes`、`max_upstream_response_bytes`、`max_sse_queue_chunks`。详见 `docs/transport.md`。
