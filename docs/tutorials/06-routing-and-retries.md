# 教程 6：多账户、路由与重试

目标：配置多个账户/密钥与路由策略，理解候选选择、冷却与重试。

前提：已有模板。管理会话见教程 2。

```bash
BASE=http://127.0.0.1:8080
TOKEN=$(curl -s $BASE/admin/api/auth/login -H 'Content-Type: application/json' \
  -d '{"username":"admin","password":"ChangeMe-Strong-Password!"}' | jq -r .token)
AUTH="Authorization: Bearer $TOKEN"
TPL_ID=<模板 id>
```

## 1. 添加第二个账户与多个密钥

```bash
curl -s $BASE/admin/api/provider-accounts -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "template_id": "'$TPL_ID'",
  "name": "openai-backup",
  "priority": 200,
  "weight": 1
}'
```

为每个账户录入多个密钥（同账户内按 `weight` 加权随机）：

```bash
curl -s $BASE/admin/api/provider-accounts/<账户 id>/keys -H "$AUTH" \
  -H 'Content-Type: application/json' -d '{"secret":"sk-2","name":"key-2","weight":2}'
```

优先级数值越小越优先；只有高优先级账户不可用（冷却/无可用 key/能力不匹配）时才会用到低优先级。

## 2. 创建路由策略

全局策略，限制每次请求最多尝试 4 次：

```bash
curl -s $BASE/admin/api/routing-policies -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "name": "default-all",
  "scope": "global",
  "model_pattern": "*",
  "strategy": "priority_weighted",
  "max_attempts": 4,
  "enabled": true
}'
```

按用户覆盖（作用域最具体优先）：

```bash
curl -s $BASE/admin/api/routing-policies -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "name": "openai-only-for-bob",
  "scope": "user",
  "user_id": "<用户 id>",
  "model_pattern": "gpt-4o*",
  "max_attempts": 2,
  "enabled": true
}'
```

## 3. 理解冷却与重试

- 未提交前可切换候选重试：连接失败（未发送请求体）、HTTP 408/429/500/502/503/504、401/403（key 失效或冷却）、404（模型/端点不可用）。
- 不可重试：400/409/413/422、内容策略、请求体已发送后连接中断、以及已向客户端输出内容后的任何故障。
- 429/5xx/401/403 将 key 冷却（尊重 `Retry-After`，上限 `gateway.cooldown_max_seconds`，默认 300s）；连续失败达到 `gateway.key_max_consecutive_failures`（默认 10）标记 `invalid`。
- 成功请求清除冷却与失败计数。

## 4. 模拟验证

1. 停用高优先级账户的全部 key（或在密钥上指向一个会返回 429 的 mock 上游）。
2. 发一个请求，`/admin/requests/{id}` 的 attempts 应显示第一个候选失败、第二个候选成功。
3. 检查第一账户密钥的状态变为 `cooldown`（冷却时间见 `cooldown_until`）。
4. 把 `max_attempts` 设为 1 再试，应返回协议化错误且不发往第二个候选。

路由策略字段与限流见 [`docs/features/routing.md`](../features/routing.md)，状态机见 [`docs/state-machine.md`](../state-machine.md)。
