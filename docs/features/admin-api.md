# 管理 API 参考

管理 API 位于 `/api/*`，由内嵌 Vue 3 管理后台与自动化脚本共同使用。除登录/接受邀请等匿名端点外，均需要管理会话鉴权（HttpOnly Cookie 或 `Authorization: Bearer <token>`）。管理员端点要求角色 `admin`；`/api/me/*` 对任意已登录用户开放。

**通用约定**

- 请求/响应体为 JSON（`Content-Type: application/json`）。
- 错误响应：`{"error": {"code": "...", "message": "...", "details": {...}}}`，HTTP 状态码与错误 `code` 成对出现（如 400 `invalid_json`、402 `insufficient_balance`、404 `not_found`）。
- 时间戳为 UTC ISO-8601 毫秒字符串（`2026-12-23T08:00:00.000Z`）。
- 分页参数：`limit`、`offset`（多数列表端点支持，缺省返回最近记录）。
- 金额单位：整数微单位（1e-6 货币单位）；token 费率按「每百万 token 微单位」。
- 所有管理员写操作会写入审计日志并生成 `config_version` 快照（见 `docs/features/audit.md`）。

## 1. 认证与账号

| 方法 | 路径 | 鉴权 | 说明 |
|---|---|---|---|
| POST | `/api/auth/login` | 匿名 | 登录，Body `{username, password}`；成功设置 HttpOnly Cookie 并返回用户信息与 token |
| POST | `/api/auth/logout` | 会话 | 注销当前会话 |
| POST | `/api/auth/accept-invite` | 匿名 | 接受邀请，Body `{token, password}`；设置密码后返回用户信息 |
| GET | `/api/auth/me` | 会话 | 当前登录用户与角色 |

登录受 `admin.login_rate_limit_per_minute`（默认 20 次/分钟/IP）限流；普通 API 受 `admin.api_rate_limit_per_minute` 限流。

## 2. 当前用户资源（`/api/me/*`）

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/me` | 当前用户资料 |
| GET | `/api/me/wallet` | 钱包余额（`available_micros`、`reserved_micros`） |
| GET | `/api/me/ledger` | 钱包分录（只追加账本，支持 `limit`/`offset`） |
| GET | `/api/me/billing` | 个人扣费记录 |
| GET | `/api/me/usage` | 个人用量记录（含 `usage_source`、`price_version_id`） |
| GET/POST | `/api/me/api-keys` | 列出/创建网关 API key；创建 Body `{label}`，明文仅响应返回一次 |
| DELETE | `/api/me/api-keys/{key_id}` | 吊销 API key |
| GET | `/api/me/requests` | 个人请求记录 |
| GET | `/api/me/sessions` | 个人会话列表 |
| GET/DELETE | `/api/me/sessions/{session_id}` | 查看/删除个人会话（级联删除消息，不动账务） |

API key 格式 `mr_<12 hex>_<40 hex>`，服务端仅存 SHA-256 与展示前缀。

## 3. 用户管理（管理员）

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/users` | 用户列表 |
| POST | `/api/users` | 创建用户，Body `{username, role?, invite_ttl_hours?}`；返回一次性邀请 token（仅此次） |
| GET/PATCH/DELETE | `/api/users/{user_id}` | 查看/更新（`role`、`status`）/删除用户 |
| POST | `/api/users/{user_id}/invites` | 重新生成邀请，Body `{invite_ttl_hours?}` |
| POST | `/api/users/{user_id}/wallet/adjust` | 钱包调整，Body `{amount_micros, note?}`；正数充值、负数扣减 |
| GET | `/api/users/{user_id}/ledger` | 用户钱包分录 |
| GET | `/api/users/{user_id}/billing` | 用户扣费记录 |
| GET/POST | `/api/users/{user_id}/api-keys` | 列出/创建该用户的网关 API key，Body `{label?}` |
| DELETE | `/api/users/{user_id}/api-keys/{key_id}` | 吊销 API key |
| GET/POST | `/api/users/{user_id}/quota` | 查看/设置配额，Body `{max_concurrent?, max_requests_per_minute?}` |
| GET/DELETE | `/api/users/{user_id}/sessions` | 列出/删除该用户全部会话 |
| POST | `/api/users/{user_id}/sessions/revoke` | 撤销该用户所有管理会话 |

## 4. 供应商模板、账户与密钥

配置按 **全局 < 模板 < 供应商 < 密钥** 分层：对象递归深度合并，数组与标量整体替换；`base_urls`/`protocols`/`models`/`auth_style` 按各自继承链解析。完整规则见 `docs/features/providers.md`。

**模板 `provider-templates`**：只保存公共配置（请求头、能力、模型映射、超时、重试、压缩）。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET/POST | `/api/provider-templates` | 列表/创建，Body `{name, headers?\|nonsecret_headers?, capabilities?, model_mapping?, timeouts?, retry?, compaction?, config?}` |
| GET/PATCH/DELETE | `/api/provider-templates/{id}` | 查看/更新/删除 |

- 新形态模板不再需要 `protocol`/`base_url`/`auth_style`；旧请求 Body 中仍可传入这些字段（以及旧 `capabilities.models`）用于双读兼容，响应中同名字段保留为只读兼容字段；运行时不再从模板差异字段选择协议/地址/鉴权。
- `capabilities` 仅保留可选模型白名单 `models` 与参考性的 `max_context_tokens`，形如 `{"models":["m1"],"max_context_tokens":128000}`；`max_context_tokens` 不参与路由门控。旧功能开关（`stream`/`streaming`/`tools`/`json_mode`/`json_schema`/`reasoning`/`vision`/`websocket`/`native_compaction`）双读兼容、不报错但不生效。语义见 `docs/protocol-matrix.md`。模型列表不再放在模板能力中（历史 `capabilities.models` 在迁移时复制到供应商 `models`）。
- `model_mapping`：`{"client-model":"upstream-model"}`，未命中原样透传。
- `timeouts`：`{connect_ms?, ttft_ms?, idle_ms?, total_ms?}`（非负整数，0 表示沿用上层）；`retry`：`{max_attempts?, backoff_ms?, backoff_multiplier?, max_backoff_ms?}`（`max_attempts` 1..20，倍率 1..10）；`compaction`：压缩覆盖项（`max_items`、`keep_recent_items`、`summary_model`、`summary_provider`、`cache_ttl_hours` 等，见 `docs/features/sessions.md`）。
- 也可直接传 `config` 对象（上述键的集合），与单字段参数合并后保存。

**账户 `provider-accounts`**：供应商层级，拥有有序模板列表、上游地址列表、默认协议/模型、任务配置与路由属性。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/provider-accounts?template_id=` | 账户列表（含 `template_ids`/`template_names`/`base_urls`/`protocols`/`models`/`task_config`/`config` 等） |
| POST | `/api/provider-accounts` | 创建，新 Body `{name, template_ids?, base_urls, auth_style?, protocols?, models?, task_config?, config?, priority?, weight?, status?}`；兼容旧 Body `{template_id, name, endpoint?, priority?, weight?, status?, nonsecret_config?}` |
| GET/PATCH/DELETE | `/api/provider-accounts/{id}` | 查看（含 `keys`、`templates`、`template`）/更新/删除 |
| POST | `/api/provider-accounts/{id}/tasks` | 入队插件任务，Body `{type:"checkin"|"balance", plugin_id?, idempotency_key?}`；无可用插件返回 404 `plugin_task_unavailable` |

- `template_ids` 按顺序深度合并（后者覆盖前者），可为空；`base_urls` 为有序回退地址列表（至少一项，如 `["https://api.example.com/v1","https://backup.example.com/v1"]`）；`auth_style` 为 `bearer`（默认）或 `x-api-key`。
- `protocols` 为默认协议顺序（`chat`/`responses`/`messages`，兼容旧名 `openai_chat`/`openai_responses`/`anthropic_messages`），空数组时继承全局默认 `chat,responses,messages`。
- `models` 为模型过滤数组：字符串或 `{"name":"alias","upstream":"upstream-model"}`；空数组表示不限制；非空时限制路由并参与 `/v1/models` 聚合（按生效密钥/供应商模型去重排序）。
- `config` 为层级覆盖对象（`headers`/`capabilities`/`model_mapping`/`timeouts`/`retry`/`compaction`），深度合并到模板层之上；其中 `capabilities` 仅承载 `models` 白名单与参考性 `max_context_tokens`，旧功能开关忽略。
- `GET /api/provider-accounts` 同时返回 `task_forms[任务类型][插件 ID]`。含 `fields` 的插件支持表单绑定，字段定义见 [QuickJS 插件说明](plugins-quickjs.md)。
- 账户创建和更新时可传 `"task_config":{"checkin":{"plugin_id":"checkin-demo","credentials":{"authorization":"Bearer …"},"enabled":true,"interval_minutes":1440}}`。余额任务使用 `balance`。同一绑定下，空字符串或省略字段会保留已保存值，传 `null` 可删除可选凭据。响应中的 `configured_credentials` 仅列出已保存字段名。提交 `task_config` 会整体替换任务配置，省略某项任务即可解除该项绑定。
- 手动执行只需提交 `type`，指定冲突的 `plugin_id` 返回 400。定时任务使用相同的绑定，默认间隔为 360 分钟。旧版 URL 任务仍支持平铺和 `sidecar` 结构。
- `priority` 缺省 100（数值越小优先级越高），`weight` 缺省 1，`status` 缺省 `active`（另有 `disabled`）。
- 旧形态转换：`template_id` → `template_ids` 单项；`endpoint` → 单元素 `base_urls`（`endpoint` 优先于模板旧 `base_url`）；旧模板的 `protocol`/`base_url`/`auth_style`/`model_mapping`/`capabilities.models` 会复制到供应商字段。PATCH 使用旧 `template_id` 切换模板时同样转换差异字段与模型列表。

**密钥 `provider-keys`**：明文仅在创建时提交，服务端以主密钥 AES-256-GCM 加密，界面仅显示短前缀。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET/POST | `/api/provider-accounts/{account_id}/keys` | 列出（含每 key `protocols`/`models`/`base_url`/`auth_style`/`config`/`protocol_health`）/创建，Body `{secret, name?, weight?, protocols?, models?, base_url?, auth_style?, config?}` |
| PATCH/DELETE | `/api/provider-keys/{key_id}` | 更新 `{name?, status?, weight?, protocols?, models?, base_url?, auth_style?, config?}`/删除 |

- 密钥覆盖字段：`protocols`（空数组继承供应商默认顺序）、`models`（空数组继承供应商列表，非空时完全覆盖）、`base_url`（空/null 继承供应商 `base_urls`）、`auth_style`（空/null 继承供应商）、`config`（深度合并到供应商生效配置之上）。
- PATCH 传入 `base_url: null` 或 `auth_style: null` 清除覆盖；未提供的字段保持不变。
- 密钥覆盖的模型过滤在路由阶段强制执行；`/v1/models` 仅聚合生效模型的并集。
- 密钥 `status`：`active`、`cooldown`、`invalid`、`disabled`。`protocol_health` 为当前 TTL 内不可用的协议映射 `{protocol: unavailable_until}`（404/405 协议级故障隔离，不表示密钥失效）。

## 5. 路由策略

| 方法 | 路径 | 说明 |
|---|---|---|
| GET/POST | `/api/routing-policies` | 列表/创建，Body `{name, scope?, user_id?, model_pattern?, strategy?, max_attempts?, config?, enabled?}` |
| GET/PATCH/DELETE | `/api/routing-policies/{id}` | 查看/更新/删除 |

- `scope`：`global`、`user`、`model` 或 `user_model`（作用域优先级 `user_model` > `user` > `model` > `global`）。
- `model_pattern`：模型匹配（`*` 通配；`model`/`user_model` 作用域生效），缺省 `*`。
- `strategy`：`priority_weighted`（默认；按优先级、直连协议偏好、连续失败次数与 `account.weight × key.weight` 加权随机选择候选）。
- `max_attempts`：单请求最大上游尝试次数（缺省取 `gateway.default_max_attempts`，默认 3；无显式策略时可由生效模板 `retry.max_attempts` 覆盖）。
- `config`：策略扩展 JSON（如 `allowed_protocols`、`allowed_accounts`、`exclude_accounts`），随策略保存并在路由时读取。

候选选择顺序：作用域最具体的策略 → 模型/协议表达能力过滤 → 供应商优先级升序 → 同优先级直连协议优先 → 连续失败次数更少优先 → 同组内按 `account.weight × key.weight` 加权随机。具体规则见 `docs/features/routing.md`。

## 6. 计费定价

| 方法 | 路径 | 说明 |
|---|---|---|
| GET/POST | `/api/price-versions` | 列表/创建价格版本 |
| GET/PATCH/DELETE | `/api/price-versions/{id}` | 查看/更新/删除 |
| POST | `/api/price-versions/sync-catalog` | 从 pi.dev 价格目录同步（拉取、去重、upsert） |

创建 Body：`{model_pattern, effective_crons?, input_per_million_micros?, output_per_million_micros?, cache_read_per_million_micros?, cache_write_per_million_micros?}`。

`GET /api/price-versions` 支持 `limit`（默认 20，最大 500）与 `offset`（默认 0），返回 `{price_versions, total, limit, offset}`；按 `created_at` 倒序。管理后台价格表按默认每页 20 条分页，单价以普通小数 USD/百万 token 展示与录入。

- `model_pattern`：精确模型名或 `*` 通配；请求模型取最长匹配。
- `effective_crons`：5 段 UTC CRON 表达式数组；准入分钟至少命中一条即生效，缺省/空数组表示长期有效；非法表达式返回 400 `invalid_argument`。
- 货币固定为 USD；`provider`、`currency`、`effective_from`、`effective_to`、`provider_*` 字段已移除，传入会返回 400。
- 请求开始时绑定命中的价格版本；未配置有效价格时请求被 400 `price_not_configured` 拒绝。
- 费用按绑定的价格版本单价计算（仅用户扣费，无供应商成本）。计量与结算规则见 `docs/features/billing.md`。

**目录同步**：`POST /api/price-versions/sync-catalog`，Body 可为 `{}` 或 `{"url": "..."}`（缺省取 `accounting.catalog_url`，默认 `https://pi.dev/api/models`）。流程：拉取目录 JSON（provider → `{model_id: {cost:{input,output,cacheRead,cacheWrite}}}`，单位为 USD/百万 token）→ 归一化模型 ID（去掉 bedrock 的 `*.`、区域/厂商前缀如 `us.anthropic.`，去掉 openrouter 的 `*/`、`vendor/`、`~` 前缀）→ 按归一化后的模型名去重（重复价格以排序后首个 provider 为准，其余计入 `duplicates`）→ 按 `model_pattern` 精确匹配 upsert 价格版本（已存在且费率变化则原地更新并递增 `config_version`）。返回 `{ok, source, total_models, created, updated, unchanged, skipped, changes[]}`；抓取/解析失败返回 502 `catalog_fetch_failed`/`catalog_invalid`。该接口在 worker 线程执行阻塞 HTTP，结束后经 Drogon loop 回复。

## 7. 请求、审计与统计

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/requests` | 请求记录（支持用户/状态/时间过滤与分页） |
| GET | `/api/requests/{id}` | 请求详情（含 attempts） |
| GET | `/api/usage` | 全局用量明细 |
| GET | `/api/audit` | 审计日志（支持 `action`/`actor`/`entity`/时间过滤） |
| GET | `/api/config-versions` | 配置版本快照 |
| GET | `/api/stats/summary` | 24 小时汇总（见下） |
| GET | `/api/stats/timeseries` | 24 小时 15 分钟分桶时序 |

`stats/summary` 字段：`requests_total`、`requests_succeeded`、`requests_failed`、`prompt_tokens`、`completion_tokens`、`total_tokens`、`user_revenue_micros`、`error_count`。已移除 `provider_cost_micros`。
`stats/timeseries` 按 15 分钟（96 桶）聚合上列指标，时间戳 UTC；前端每 30 秒轮询。

## 8. 会话与插件任务运维

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/sessions` | 全局会话列表 |
| GET/DELETE | `/api/sessions/{id}` | 查看（含 `compaction_cache` 元数据）/删除会话（删除仅移除会话、消息与压缩缓存，不动账务） |
| POST | `/api/sessions/{id}/compact` | 立即压缩会话（worker 线程执行；返回级别与前后 item 数，写审计 `session_compacted`） |
| GET/PUT | `/api/compaction-config` | 获取/更新自动压缩运行时配置（写审计 `compaction_config_updated`） |
| GET | `/api/capability-markers` | 已学习不可用能力标记列表：`{markers:[{id, provider_account_id, provider_name, key_prefix, model, protocol, feature, marked_at, expires_at, probe_until, last_error, expired}]}`；`key_prefix` 已脱敏，不返回密钥或请求正文 |
| DELETE | `/api/capability-markers/{id}` | 手动清除一条学习标记（写审计 `capability_marker_cleared`，返回 `{deleted:true}`；不存在返回 404） |
| GET | `/api/plugin-tasks?status=&plugin_id=&limit=` | 插件任务列表 |
| POST | `/api/plugin-tasks/{id}/cancel` | 取消 pending/running 任务 |

## 9. 插件

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/plugins` | 插件加载状态、指标、`kind/priority/hooks_registered/routes/providers/circuit/frontend` |
| POST | `/api/plugins/{id}/reload` | 重载 QuickJS 插件（原生插件不支持，返回 400） |
| POST | `/api/plugins/{id}/unload` | 卸载 QuickJS 插件（原生插件不支持） |
| POST | `/api/plugins/{id}/reset-circuit` | 重置插件熔断 |
| POST | `/api/plugins/{id}/config` | 校验 `config_schema` 并保存插件配置 `{config:{...}}` |
| GET | `/api/plugin-frontends` | 插件前端导航清单 `[{plugin_id, navLabel, navKey, icon, entry_path}]` |

返回每个 allowlist 条目的加载结果（`loaded`、`error`、请求/授权能力位、hook 调用/错误/慢调用计数、熔断状态等）。原生插件仍只启动加载（不热卸载）；QuickJS 插件可 `reload/unload`。详见 `docs/features/plugins.md` 与 `docs/features/plugins-quickjs.md`。

## 10. 健康检查

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/health` | 存活探测，返回服务状态与版本信息 |

## 11. 前端路由

Spa 路径：`/login`、`/invite`、`/account`、`/users`、`/providers`、`/routing`、`/pricing`、`/requests`、`/sessions`、`/plugins`、`/audit`、`/playground`。这些路径需与 `backend/src/control/static_routes.cpp` 的 `spaPaths` 保持同步。
