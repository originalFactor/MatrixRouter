# 教程 6：多账户、路由与重试

目标：配置多个账户/密钥与路由策略，理解候选选择、冷却与重试。

前提：已有模板。管理会话见教程 2。

```bash
BASE=http://127.0.0.1:8080
TOKEN=$(curl -s $BASE/api/auth/login -H 'Content-Type: application/json' \
  -d '{"username":"admin","password":"ChangeMe-Strong-Password!"}' | jq -r .token)
AUTH="Authorization: Bearer $TOKEN"
TPL_ID=<模板 id>
```

## 1. 添加第二个供应商与多个密钥

供应商拥有 `base_urls`、鉴权方式、默认 `protocols`/`models`，并可按顺序引用多个模板：

```bash
curl -s $BASE/api/provider-accounts -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "name": "openai-backup",
  "template_ids": ["'$TPL_ID'"],
  "base_urls": ["https://api.openai.com/v1"],
  "auth_style": "bearer",
  "protocols": ["chat", "responses"],
  "models": ["gpt-4o", "gpt-4o-mini"],
  "priority": 200,
  "weight": 1
}'
```

为每个供应商录入多个密钥（同账户内按 `weight` 加权随机）；密钥可覆盖 `protocols`/`models`/`base_url`/`auth_style`，用于同一供应商下按协议或模型分流到不同密钥：

```bash
curl -s $BASE/api/provider-accounts/<供应商 id>/keys -H "$AUTH" \
  -H 'Content-Type: application/json' \
  -d '{"secret":"sk-2","name":"key-2","weight":2,"protocols":["responses"],"models":["gpt-4o"]}'
```

优先级数值越小越优先；同优先级内直连协议优先、连续失败更少优先，再按 `account.weight × key.weight` 加权随机。只有高优先级候选不可用（冷却/协议故障 TTL/模型或协议表达能力不匹配）时才会用到低优先级；`capabilities` 旧功能开关不再剔除候选。

## 2. 创建路由策略

全局策略，限制每次请求最多尝试 4 次：

```bash
curl -s $BASE/api/routing-policies -H "$AUTH" -H 'Content-Type: application/json' -d '{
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
curl -s $BASE/api/routing-policies -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "name": "openai-only-for-bob",
  "scope": "user",
  "user_id": "<用户 id>",
  "model_pattern": "gpt-4o*",
  "max_attempts": 2,
  "enabled": true
}'
```

## 3. 理解冷却与重试

- 未提交前可切换候选重试：连接失败（未发送请求体，按 `base_urls` 顺序回退并尝试下一协议）、HTTP 408/429/5xx（密钥级冷却/失败计数）、401/403（密钥标记 `invalid`）、404/405（仅 `(key, protocol)` 协议级故障 TTL，不标记密钥，继续尝试同候选下一协议/下一候选）。
- 不可重试：客户端非法请求（400/409/413/422 中的结构/字段/上下文错误直接透传）、内容策略、请求体已发送后连接中断、以及已向客户端输出内容后的任何故障。
- 能力拒绝（参数/模型不支持某功能）：不重试同一路径；流式/WS/原生压缩走自适应降级并学习标记，tools 等无降级功能换候选或透传上游原始错误，不写标记；不确定的 4xx 最多换候选试一次。学习标记 TTL 由 `gateway.capability_marker_ttl_seconds`（默认 24h）控制，可在 **系统设置 → 已学习不可用** 清除。
- 429/5xx 将密钥冷却（尊重 `Retry-After`，上限 `gateway.cooldown_max_seconds`，默认 300s）；连续失败达到 `gateway.key_max_consecutive_failures`（默认 10）或 401/403 标记 `invalid`；协议级 TTL 由 `gateway.protocol_failure_ttl_seconds`（默认 60s）控制。
- 成功请求清除密钥冷却与失败计数（并清除所用协议的故障记录）。

## 4. 模拟验证

1. 停用高优先级账户的全部 key（或在密钥上指向一个会返回 429 的 mock 上游）。
2. 发一个请求，`/requests/{id}` 的 attempts 应显示第一个候选失败、第二个候选成功。
3. 检查第一账户密钥的状态变为 `cooldown`（冷却时间见 `cooldown_until`）。
4. 把 `max_attempts` 设为 1 再试，应返回协议化错误且不发往第二个候选。

路由策略字段与限流见 [`docs/features/routing.md`](../features/routing.md)，状态机见 [`docs/state-machine.md`](../state-machine.md)。
