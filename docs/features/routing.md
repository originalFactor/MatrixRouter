# 路由与重试

路由负责为每条网关请求选择上游账户/密钥候选，并按提交边界执行重试与冷却。核心实现见 `backend/src/routing/router.cpp`、`backend/src/execution/executor.cpp`。

## 1. 候选选择

选择流程：

1. **作用域解析**：按用户 `routing_policies` 匹配，作用域最具体优先（`user` 优先于 `global`）；无用户策略时回退全局策略；均无则使用缺省策略（`strategy=priority_weighted`、`max_attempts=gateway.default_max_attempts`）。
2. **模型匹配**：`model_pattern` 支持 `*` 通配，仅匹配模型的策略参与。
3. **能力过滤**：按模板 `capabilities` 过滤（见 `docs/protocol-matrix.md`）；必要时按 `protocolSupportsRequirements` 做协议表达能力过滤。
4. **账户排序**：按账户 `priority` 升序（数值越小越优先），同优先级按 `weight` 加权随机。
5. **密钥池**：账户内选择 `status=active` 且未冷却（`cooldown_until` 已过或为空）的 key，按 `weight` 加权随机。
6. **插件钩子**：`on_upstream_select` 可修改候选选择（需 `GW_CAP_CANDIDATE_SELECT`，索引须有效，且不能扩大候选集/绕过策略）。

候选只包含账户/模板/key 的 ID，不含明文 key；执行时才解密。

## 2. 重试

网关在**提交边界之前**允许切换候选重试。

| 可重试 | 不可重试 |
|---|---|
| 连接建立失败（请求体尚未发送） | 400 / 409 / 413 / 422 等请求错误 |
| HTTP 408 / 429 / 500 / 502 / 503 / 504 | 内容策略错误 |
| HTTP 401 / 403（标记 key 无效或冷却） | 请求体已完整发送后连接中断且未收到响应（可能已在上游执行） |
| HTTP 404（模型/端点不可用） | 已向客户端输出任何内容之后的故障 |

- 每个候选最多尝试一次；总尝试次数上限由策略 `max_attempts` 决定。
- 候选耗尽后返回最后一个错误的协议化 HTTP 错误。
- 所有失败 attempt 写入 `request_attempts`（含 HTTP 状态、错误类别、`committed` 标记）。

## 3. 冷却与失效

- 上游返回 429/5xx/401/403 时对上层密钥或账户设置冷却：`cooldown_until`，尊重 `Retry-After`，上限 `gateway.cooldown_max_seconds`（默认 300s），缺省 `gateway.cooldown_seconds`（默认 30s）。
- 连续失败达到 `gateway.key_max_consecutive_failures`（默认 10）将 key 标记为 `invalid`。
- 一次成功请求清除该 key 的冷却与连续失败计数。
- 冷却中的 key 不参与候选选择；管理员可通过 `PATCH /admin/api/provider-keys/{id}` 手动改状态。

## 4. 并发与限流

- 全局并发上限 `gateway.max_concurrent_global`（默认 128）；超出返回 429 `concurrency_limit_exceeded`。
- 每用户并发上限：配额策略 `quota_policies.max_concurrent`，缺省 `gateway.max_concurrent_per_user`（默认 8）。
- 每用户每分钟请求数：配额策略 `quota_policies.max_requests_per_minute`，缺省 `admin.api_rate_limit_per_minute`（默认 600）；超出返回 429 `rate_limit_exceeded` 并附 `Retry-After: 60`。

## 5. 路由策略配置字段

`POST/PATCH /admin/api/routing-policies` 的 Body：

| 字段 | 说明 |
|---|---|
| `name` | 策略名称 |
| `scope` | `global` 或 `user` |
| `user_id` | `scope=user` 时必填 |
| `model_pattern` | 模型匹配，缺省 `*` |
| `strategy` | 选择策略，默认 `priority_weighted` |
| `max_attempts` | 最大尝试次数，缺省 `gateway.default_max_attempts` |
| `config` | 扩展配置 JSON |
| `enabled` | 是否启用，默认 true |

具体候选排序逻辑以 `backend/src/routing/router.cpp` 为准。
