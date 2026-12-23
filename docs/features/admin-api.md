# 管理 API 参考

管理 API 位于 `/admin/api/*`，由内嵌 Vue 3 管理后台与自动化脚本共同使用。除登录/接受邀请等匿名端点外，均需要管理会话鉴权（HttpOnly Cookie 或 `Authorization: Bearer <token>`）。管理员端点要求角色 `admin`；`/admin/api/me/*` 对任意已登录用户开放。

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
| POST | `/admin/api/auth/login` | 匿名 | 登录，Body `{username, password}`；成功设置 HttpOnly Cookie 并返回用户信息与 token |
| POST | `/admin/api/auth/logout` | 会话 | 注销当前会话 |
| POST | `/admin/api/auth/accept-invite` | 匿名 | 接受邀请，Body `{token, password}`；设置密码后返回用户信息 |
| GET | `/admin/api/auth/me` | 会话 | 当前登录用户与角色 |

登录受 `admin.login_rate_limit_per_minute`（默认 20 次/分钟/IP）限流；普通 API 受 `admin.api_rate_limit_per_minute` 限流。

## 2. 当前用户资源（`/admin/api/me/*`）

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/admin/api/me` | 当前用户资料 |
| GET | `/admin/api/me/wallet` | 钱包余额（`available_micros`、`reserved_micros`） |
| GET | `/admin/api/me/ledger` | 钱包分录（只追加账本，支持 `limit`/`offset`） |
| GET | `/admin/api/me/billing` | 个人扣费记录 |
| GET | `/admin/api/me/usage` | 个人用量记录（含 `usage_source`、`provider_cost_micros`） |
| GET/POST | `/admin/api/me/api-keys` | 列出/创建网关 API key；创建 Body `{label}`，明文仅响应返回一次 |
| DELETE | `/admin/api/me/api-keys/{key_id}` | 吊销 API key |
| GET | `/admin/api/me/requests` | 个人请求记录 |
| GET | `/admin/api/me/sessions` | 个人会话列表 |
| GET/DELETE | `/admin/api/me/sessions/{session_id}` | 查看/删除个人会话（级联删除消息，不动账务） |

API key 格式 `mr_<12 hex>_<40 hex>`，服务端仅存 SHA-256 与展示前缀。

## 3. 用户管理（管理员）

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/admin/api/users` | 用户列表 |
| POST | `/admin/api/users` | 创建用户，Body `{username, role?, invite_ttl_hours?}`；返回一次性邀请 token（仅此次） |
| GET/PATCH/DELETE | `/admin/api/users/{user_id}` | 查看/更新（`role`、`status`）/删除用户 |
| POST | `/admin/api/users/{user_id}/invites` | 重新生成邀请，Body `{invite_ttl_hours?}` |
| POST | `/admin/api/users/{user_id}/wallet/adjust` | 钱包调整，Body `{amount_micros, note?}`；正数充值、负数扣减 |
| GET | `/admin/api/users/{user_id}/ledger` | 用户钱包分录 |
| GET | `/admin/api/users/{user_id}/billing` | 用户扣费记录 |
| GET/POST | `/admin/api/users/{user_id}/api-keys` | 列出/创建该用户的网关 API key，Body `{label?}` |
| DELETE | `/admin/api/users/{user_id}/api-keys/{key_id}` | 吊销 API key |
| GET/POST | `/admin/api/users/{user_id}/quota` | 查看/设置配额，Body `{max_concurrent?, max_requests_per_minute?}` |
| GET/DELETE | `/admin/api/users/{user_id}/sessions` | 列出/删除该用户全部会话 |
| POST | `/admin/api/users/{user_id}/sessions/revoke` | 撤销该用户所有管理会话 |

## 4. 供应商模板、账户与密钥

**模板 `provider-templates`**：描述上游协议、地址、鉴权方式、模型映射与能力位。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET/POST | `/admin/api/provider-templates` | 列表/创建，Body `{name, protocol, base_url, auth_style?, model_mapping?, capabilities?, nonsecret_headers?}` |
| GET/PATCH/DELETE | `/admin/api/provider-templates/{id}` | 查看/更新/删除 |

- `protocol`：`openai_chat`、`openai_responses`、`anthropic_messages`。
- `auth_style`：`bearer`（默认）、`x-api-key` 风格等；`nonsecret_headers` 为 `{header: value}`。
- `capabilities` 形如 `{"streaming":true,"tools":true,"json_mode":true,"json_schema":false,"reasoning":false,"vision":false,"websocket":false,"native_compaction":false,"max_context_tokens":128000,"models":["gpt-4o"]}`，缺省 `streaming/tools/json_mode=true`，其余 false。语义见 `docs/protocol-matrix.md`。
- `model_mapping`：`{"client-model":"upstream-model"}`，未命中原样透传。

**账户 `provider-accounts`**：模板下的具体上游实例，带优先级/权重与状态。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/admin/api/provider-accounts?template_id=` | 账户列表（可带 `template_name`/`protocol`） |
| POST | `/admin/api/provider-accounts` | 创建，Body `{template_id, name, endpoint?, priority?, weight?, status?, nonsecret_config?}` |
| GET/PATCH/DELETE | `/admin/api/provider-accounts/{id}` | 查看/更新/删除 |
| POST | `/admin/api/provider-accounts/{id}/tasks` | 入队插件任务，Body `{type:"checkin"|"balance", plugin_id?, idempotency_key?}`；无可用插件返回 404 `plugin_task_unavailable` |

- `priority` 缺省 100（数值越小优先级越高），`weight` 缺省 1，`status` 缺省 `active`（另有 `disabled`）。
- `nonsecret_config` 用于插件（签到/余额）任务配置，形如 `{"sidecar":{"checkin":{"enabled":true,"interval_minutes":1440,"url":"https://...","method":"POST","headers":{},"body":{},"response_path":"data.checkin","scale":1}}}`（`balance` 同构，也兼容平铺 `nonsecret_config.checkin`）。`enabled=true` 时由插件任务调度器按 `interval_minutes` 自动入队，否则仅能手动 `POST .../tasks`。字段见 `docs/features/plugins-quickjs.md`。

**密钥 `provider-keys`**：明文仅在创建时提交，服务端以主密钥 AES-256-GCM 加密，界面仅显示短前缀。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET/POST | `/admin/api/provider-accounts/{account_id}/keys` | 列出/创建密钥，Body `{secret, name?, weight?}` |
| PATCH/DELETE | `/admin/api/provider-keys/{key_id}` | 更新 `{status?, weight?}`/删除 |

密钥 `status`：`active`、`cooldown`、`invalid`、`disabled`。

## 5. 路由策略

| 方法 | 路径 | 说明 |
|---|---|---|
| GET/POST | `/admin/api/routing-policies` | 列表/创建，Body `{name, scope?, user_id?, model_pattern?, strategy?, max_attempts?, config?, enabled?}` |
| GET/PATCH/DELETE | `/admin/api/routing-policies/{id}` | 查看/更新/删除 |

- `scope`：`global`（默认）或 `user`（指定 `user_id`，作用域最具体优先）。
- `model_pattern`：模型匹配（`*` 通配），缺省 `*`。
- `strategy`：`priority_weighted`（默认，按账户优先级与权重选候选）。
- `max_attempts`：单请求最大上游尝试次数（缺省取 `gateway.default_max_attempts`，默认 3）。
- `config`：策略扩展 JSON（如候选过滤开关、重试参数），随策略保存并在路由时读取。

候选选择顺序：作用域最具体的策略 → 能力/模型过滤 → 账户优先级 → 同优先级权重随机 → key 池（active、未冷却）内权重随机。规则细节见 `docs/features/routing.md`。

## 6. 计费定价

| 方法 | 路径 | 说明 |
|---|---|---|
| GET/POST | `/admin/api/price-versions` | 列表/创建价格版本 |
| GET/PATCH/DELETE | `/admin/api/price-versions/{id}` | 查看/更新/删除 |

创建 Body：`{model_pattern, provider?, currency?, effective_from?, effective_to?, input_per_million_micros?, output_per_million_micros?, cache_read_per_million_micros?, cache_write_per_million_micros?, provider_input_per_million_micros?, provider_output_per_million_micros?, provider_cache_read_per_million_micros?, provider_cache_write_per_million_micros?}`。

- `model_pattern`：精确模型名或 `*` 通配。
- `provider`：可选，空表示任意供应商；限定时仅匹配该供应商。
- `effective_from`/`effective_to`：生效区间（UTC ISO-8601），缺省 `effective_from` 为当前时间。
- 请求开始时绑定命中的价格版本；未配置有效价格时请求被 400 `price_not_configured` 拒绝。
- 费用按同一 price version 的客户价（用户扣费）与供应商价（`provider_*`，上游成本）分别计算。计量与结算规则见 `docs/features/billing.md`。

## 7. 请求、审计与统计

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/admin/api/requests` | 请求记录（支持用户/状态/时间过滤与分页） |
| GET | `/admin/api/requests/{id}` | 请求详情（含 attempts） |
| GET | `/admin/api/usage` | 全局用量明细 |
| GET | `/admin/api/audit` | 审计日志（支持 `action`/`actor`/`entity`/时间过滤） |
| GET | `/admin/api/config-versions` | 配置版本快照 |
| GET | `/admin/api/stats/summary` | 24 小时汇总（见下） |
| GET | `/admin/api/stats/timeseries` | 24 小时 15 分钟分桶时序 |

`stats/summary` 字段：`requests_total`、`requests_succeeded`、`requests_failed`、`prompt_tokens`、`completion_tokens`、`total_tokens`、`user_revenue_micros`、`provider_cost_micros`、`error_count`。
`stats/timeseries` 按 15 分钟（96 桶）聚合上列指标，时间戳 UTC；前端每 30 秒轮询。

## 8. 会话与插件任务运维

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/admin/api/sessions` | 全局会话列表 |
| GET/DELETE | `/admin/api/sessions/{id}` | 查看/删除会话（删除仅移除会话与消息，不动账务） |
| GET | `/admin/api/plugin-tasks?status=&plugin_id=&limit=` | 插件任务列表 |
| POST | `/admin/api/plugin-tasks/{id}/cancel` | 取消 pending/running 任务 |

## 9. 插件

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/admin/api/plugins` | 插件加载状态、指标、`kind/priority/hooks_registered/routes/providers/circuit/frontend` |
| POST | `/admin/api/plugins/{id}/reload` | 重载 QuickJS 插件（原生插件不支持，返回 400） |
| POST | `/admin/api/plugins/{id}/unload` | 卸载 QuickJS 插件（原生插件不支持） |
| POST | `/admin/api/plugins/{id}/reset-circuit` | 重置插件熔断 |
| POST | `/admin/api/plugins/{id}/config` | 校验 `config_schema` 并保存插件配置 `{config:{...}}` |
| GET | `/admin/api/plugin-frontends` | 插件前端导航清单 `[{plugin_id, navLabel, navKey, icon, entry_path}]` |

返回每个 allowlist 条目的加载结果（`loaded`、`error`、请求/授权能力位、hook 调用/错误/慢调用计数、熔断状态等）。原生插件仍只启动加载（不热卸载）；QuickJS 插件可 `reload/unload`。详见 `docs/features/plugins.md` 与 `docs/features/plugins-quickjs.md`。

## 10. 健康检查

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/health` | 存活探测，返回服务状态与版本信息 |

## 11. 前端路由

Spa 路径：`/admin/login`、`/admin/invite`、`/admin/account`、`/admin/users`、`/admin/providers`、`/admin/routing`、`/admin/pricing`、`/admin/requests`、`/admin/sessions`、`/admin/plugins`、`/admin/audit`、`/admin/playground`。这些路径需与 `backend/src/control/static_routes.cpp` 的 `spaPaths` 保持同步。
