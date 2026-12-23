# 教程 2：配置供应商与定价

目标：配置一个上游供应商（模板、账户、密钥）并设置价格，使网关能接受请求。可以全部在管理后台操作，下面给出等价的 curl 步骤，便于理解字段。管理 API 完整字段见 [`docs/features/admin-api.md`](../features/admin-api.md)。

## 1. 登录获取会话

```bash
BASE=http://127.0.0.1:8080
TOKEN=$(curl -s $BASE/admin/api/auth/login \
  -H 'Content-Type: application/json' \
  -d '{"username":"admin","password":"ChangeMe-Strong-Password!"}' | jq -r .token)
AUTH="Authorization: Bearer $TOKEN"
```

（管理后台页面 `/admin/providers`、`/admin/pricing` 可完成同样操作。）

## 2. 创建供应商模板

以 OpenAI Chat 上游为例：

```bash
curl -s $BASE/admin/api/provider-templates -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "name": "OpenAI Chat",
  "protocol": "openai_chat",
  "base_url": "https://api.openai.com",
  "auth_style": "bearer",
  "model_mapping": {"gpt-4o": "gpt-4o-2024-08-06"},
  "capabilities": {
    "streaming": true, "tools": true, "json_mode": true,
    "json_schema": true, "reasoning": false, "vision": false,
    "max_context_tokens": 128000
  }
}'
```

记录返回的 `id`。`capabilities` 缺省为 `streaming/tools/json_mode=true`，其余 false；能力位决定路由阶段会过滤哪些候选，语义见 [`docs/features/providers.md`](../features/providers.md)。

Anthropic 上游模板示例：`protocol: "anthropic_messages"`、`base_url: "https://api.anthropic.com"`、`auth_style: "x-api-key"`。

## 3. 创建账户并录入密钥

```bash
TPL_ID=<上一步返回的模板 id>

curl -s $BASE/admin/api/provider-accounts -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "template_id": "'$TPL_ID'",
  "name": "openai-main",
  "priority": 100,
  "weight": 1
}'
```

记录账户 `id`，然后录入密钥（明文仅提交一次，响应只返回前缀）：

```bash
ACC_ID=<账户 id>

curl -s $BASE/admin/api/provider-accounts/$ACC_ID/keys -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "secret": "sk-proj-...",
  "name": "key-1",
  "weight": 1
}'
```

密钥以主密钥 AES-256-GCM 加密存储，状态初始 `active`。轮换与多 key 见 [`docs/features/providers.md`](../features/providers.md)。

## 4. 创建价格版本

价格按「每百万 token 微单位」表示（1 USD = 1,000,000 微单位）。例如客户价输入 $2/M、输出 $8/M：

```bash
curl -s $BASE/admin/api/price-versions -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "model_pattern": "gpt-4o*",
  "provider": "",
  "currency": "USD",
  "input_per_million_micros": 2000000,
  "output_per_million_micros": 8000000,
  "provider_input_per_million_micros": 1500000,
  "provider_output_per_million_micros": 6000000
}'
```

- `model_pattern` 支持精确名或 `*` 通配；`provider` 留空表示任意供应商。
- 请求开始时绑定命中的价格版本；没有生效价格时请求被 400 `price_not_configured` 拒绝。
- 客户价用于用户扣费（`billing_records`），`provider_*` 用于上游成本统计（`usage_records.provider_cost_micros`）。

## 5. 验证

管理后台 `/admin/providers` 应显示账户与密钥（前缀），`/admin/pricing` 显示价格版本。下一步：[教程 3：用户与 API key](03-users-and-keys.md)。
