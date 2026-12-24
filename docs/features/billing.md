# 计费、钱包与账本

MatrixRouter 使用预付钱包与只追加账本，金额统一为整数微单位（1e-6 货币单位）。费率按「每百万 token 微单位」存储。实现见 `backend/src/accounting/`、`docs/state-machine.md`。

## 1. 钱包与账本

- 每个用户有一个钱包账户；`wallets` 记录 `available_micros`、`reserved_micros`、`currency`。
- 所有变动写入 `wallet_ledger`（只追加；数据库触发器拒绝 UPDATE/DELETE）。
- 分录幂等键固定为：`reserve:<request_id>`、`release:<request_id>`、`charge:<request_id>`；重放同一幂等键返回既有分录，不重复变更余额。
- 管理员充值/扣减通过 `POST /api/users/{id}/wallet/adjust`（`{amount_micros, note?}`），写入单独分录。

## 2. 请求计费流程

1. **绑定价格版本**：请求开始时按模型匹配生效中的 `price_versions`（模型取最长字面量匹配，如记录 `*gpt-4o-mini*` 与 `*gpt-4*` 时，`gpt-4o-mini` 命中前者、`gpt-4-turbo` 命中后者；生效 CRON 为 5 段 UTC 表达式列表，准入分钟至少命中一条即生效，空列表表示长期有效）；未命中返回 400 `price_not_configured`。该请求后续一律按绑定的 `price_version_id` 结算。
2. **估算预留额**：
   - `prompt_est`：请求文本/JSON 字节数 / 4 + 消息开销；
   - `completion_est`：`max_tokens`（缺省 `gateway.default_output_tokens`，默认 1024）；
   - 预留额 = 输入估算费用 + 输出估算费用 + `gateway.reserve_floor_micros`。
3. **原子预留**：余额不足在调用上游前以 402 `insufficient_balance` 拒绝；通过则在单个事务内扣减可用余额并写 `reserve` 分录、创建 `request_records(status=reserved)`。
4. **终态结算**：`AccountingStore::settle` 幂等执行（同一请求只结算一次）：
   - 释放预留（`release` + 反向 `reserve`）并按实际费用写 `charge`；
   - 写 `usage_records`；
   - 写 `billing_records`；
   - 更新 `request_records` 终态。

实际费用大于预留时按实际金额扣款，允许可用余额变为负数；余额为负或不足时后续请求被 402 拒绝。不会截断账单。

## 3. 用量与费用

- **usage**：优先采用供应商返回的 usage；缺失时使用网关估算，并在 `usage_records.usage_source` 标记 `gateway_estimate`（部分字段+部分估算标记 `mixed`，供应商返回标记 `provider`）。
- **用户扣费**（`billing_records.amount_micros`）：按价格版本单价计算，输入/输出/cache 读/cache 写分别计费。
- 已移除供应商成本与货币字段：所有费率均以 USD 计价，只计算用户扣费。
- 失败/取消/部分请求按已累计 usage 结算；未产生任何 usage 的请求释放全部预留。

## 4. 价格版本字段

`POST /api/price-versions` Body 见 `docs/features/admin-api.md` 第 6 节。要点：

- `model_pattern` 精确模型名或 `*` 通配；请求模型取最长匹配（字面量字符最多者），同长度时取先命中者。
- `effective_crons`：5 段 UTC CRON 表达式数组（分 时 日 月 周），支持 `*`、列表、区间与 `/step`；准入分钟至少命中一条即生效，空数组表示长期有效。
- 货币固定为 USD，不再有 `currency`、`provider`（供应商匹配）、`effective_from`/`effective_to`、`provider_*`（供应商成本）字段；旧客户端传入这些字段会被 400 拒绝。
- 费率：`input_per_million_micros`、`output_per_million_micros`、`cache_read_per_million_micros`、`cache_write_per_million_micros`。
- 目录同步：`POST /api/price-versions/sync-catalog` 从 `accounting.catalog_url`（默认 `https://pi.dev/api/models`）拉取 pi.dev 目录，归一化模型名（去除 bedrock 风格 `*.model` / `us.anthropic.` 前缀与 openrouter 风格 `*/model` / `vendor/` 前缀）、去重后按模型名 upsert 价格版本；详见 `docs/features/admin-api.md` 第 6 节。

## 5. 数据保留

`retention.billing_days` / `retention.usage_days` 控制 `billing_records`、`usage_records` 的保留天数，`0` 表示永久；由清理定时器按天执行。见 `docs/deployment.md`。

## 6. 查询

- 用户：`GET /api/me/wallet`、`/me/ledger`、`/me/billing`、`/me/usage`。
- 管理员：`GET /api/users/{id}/ledger`、`/billing`、`/api/usage`、`/api/stats/*`。
