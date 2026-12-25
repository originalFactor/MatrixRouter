# 教程 2：配置供应商与定价

目标：配置一个上游供应商（模板、账户、密钥）并设置价格，使网关能接受请求。可以全部在管理后台操作，下面给出等价的 curl 步骤，便于理解字段。管理 API 完整字段见 [`docs/features/admin-api.md`](../features/admin-api.md)。

## 1. 登录获取会话

```bash
BASE=http://127.0.0.1:8080
TOKEN=$(curl -s $BASE/api/auth/login \
  -H 'Content-Type: application/json' \
  -d '{"username":"admin","password":"ChangeMe-Strong-Password!"}' | jq -r .token)
AUTH="Authorization: Bearer $TOKEN"
```

（管理后台页面 `/providers`、`/pricing` 可完成同样操作。）

## 2. 创建供应商模板

模板只保存公共配置（请求头、能力、模型映射、超时、重试、压缩）。以 OpenAI 上游为例：

```bash
curl -s $BASE/api/provider-templates -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "name": "OpenAI common",
  "model_mapping": {"gpt-4o": "gpt-4o-2024-08-06"},
  "capabilities": {
    "streaming": true, "tools": true, "json_mode": true,
    "json_schema": true, "reasoning": false, "vision": false,
    "max_context_tokens": 128000
  },
  "timeouts": {"connect_ms": 5000},
  "retry": {"backoff_ms": 100, "backoff_multiplier": 2.0, "max_backoff_ms": 2000}
}'
```

记录返回的 `id`。`capabilities` 缺省为 `streaming/tools/json_mode=true`，其余 false；能力位与超时/重试/压缩按「全局 < 模板 < 供应商 < 密钥」深度合并，详见 [`docs/features/providers.md`](../features/providers.md)。

## 3. 创建供应商并录入密钥

协议、基地址、鉴权方式与模型都在供应商层级配置（可同时引用多个模板并覆盖配置）：

```bash
TPL_ID=<上一步返回的模板 id>

curl -s $BASE/api/provider-accounts -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "name": "openai-main",
  "template_ids": ["'$TPL_ID'"],
  "base_urls": ["https://api.openai.com/v1"],
  "auth_style": "bearer",
  "protocols": ["chat", "responses"],
  "models": ["gpt-4o", "gpt-4o-mini"],
  "priority": 100,
  "weight": 1
}'
```

Anthropic 供应商示例：`base_urls: ["https://api.anthropic.com/v1"]`、`auth_style: "x-api-key"`、`protocols: ["messages"]`、`models: ["claude-sonnet-4"]`。`models` 支持字符串或 `{"name":"alias","upstream":"upstream-model"}`，空数组表示不限制；`base_urls` 按顺序回退。旧形态 `template_id`/`endpoint` 仍被管理 API 兼容转换为新字段。

记录供应商 `id`，然后录入密钥（明文仅提交一次，响应只返回前缀）；密钥可覆盖 `protocols`/`models`/`base_url`/`auth_style`/`config`，留空继承供应商：

```bash
ACC_ID=<供应商 id>

curl -s $BASE/api/provider-accounts/$ACC_ID/keys -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "secret": "sk-proj-...",
  "name": "key-1",
  "weight": 1
}'
```

密钥以主密钥 AES-256-GCM 加密存储，状态初始 `active`。轮换、多 key 与按密钥协议/模型覆盖见 [`docs/features/providers.md`](../features/providers.md)。

## 4. 创建价格版本

价格按「每百万 token 微单位」表示（1 USD = 1,000,000 微单位）。例如客户价输入 $2/M、输出 $8/M：

```bash
curl -s $BASE/api/price-versions -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "model_pattern": "gpt-4o*",
  "effective_crons": ["0 0 * * *"],
  "input_per_million_micros": 2000000,
  "output_per_million_micros": 8000000
}'
```

- `model_pattern` 支持精确名或 `*` 通配；请求模型取最长匹配（如同时存在 `*gpt-4o-mini*` 与 `*gpt-4*`，`gpt-4o-mini` 命中前者）。
- `effective_crons` 为 5 段 UTC CRON 表达式数组，准入分钟任一命中即生效；留空表示长期有效。
- 货币固定为 USD；已移除供应商匹配、生效/失效时间与供应商成本字段。
- 请求开始时绑定命中的价格版本；没有生效价格时请求被 400 `price_not_configured` 拒绝。

## 5. 验证

管理后台 `/providers` 应显示账户与密钥（前缀），`/pricing` 显示价格版本。下一步：[教程 3：用户与 API key](03-users-and-keys.md)。
