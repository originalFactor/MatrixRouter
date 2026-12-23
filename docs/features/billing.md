# 计费、钱包与账本

MatrixRouter 使用预付钱包与只追加账本，金额统一为整数微单位（1e-6 货币单位）。费率按「每百万 token 微单位」存储。实现见 `backend/src/accounting/`、`docs/state-machine.md`。

## 1. 钱包与账本

- 每个用户有一个钱包账户；`wallets` 记录 `available_micros`、`reserved_micros`、`currency`。
- 所有变动写入 `wallet_ledger`（只追加；数据库触发器拒绝 UPDATE/DELETE）。
- 分录幂等键固定为：`reserve:<request_id>`、`release:<request_id>`、`charge:<request_id>`；重放同一幂等键返回既有分录，不重复变更余额。
- 管理员充值/扣减通过 `POST /admin/api/users/{id}/wallet/adjust`（`{amount_micros, note?}`），写入单独分录。

## 2. 请求计费流程

1. **绑定价格版本**：请求开始时按模型（及可选供应商）匹配生效中的 `price_versions`；未命中返回 400 `price_not_configured`。该请求后续一律按绑定的 `price_version_id` 结算。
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
- **用户扣费**（`billing_records.amount_micros`）：按价格版本客户单价计算，输入/输出/cache 读/cache 写分别计费。
- **供应商成本**（`usage_records.provider_cost_micros`）：按 `provider_*` 单价计算，独立于用户扣费。
- 失败/取消/部分请求按已累计 usage 结算；未产生任何 usage 的请求释放全部预留。

## 4. 价格版本字段

`POST /admin/api/price-versions` Body 见 `docs/features/admin-api.md` 第 6 节。要点：

- `model_pattern` 精确模型名或 `*` 通配；`provider` 为空表示任意供应商。
- `effective_from` / `effective_to` 限定生效区间（UTC ISO-8601）。
- 客户价：`input_per_million_micros`、`output_per_million_micros`、`cache_read_per_million_micros`、`cache_write_per_million_micros`。
- 供应商价：`provider_input_per_million_micros`、`provider_output_per_million_micros`、`provider_cache_read_per_million_micros`、`provider_cache_write_per_million_micros`。

## 5. 数据保留

`retention.billing_days` / `retention.usage_days` 控制 `billing_records`、`usage_records` 的保留天数，`0` 表示永久；由清理定时器按天执行。见 `docs/deployment.md`。

## 6. 查询

- 用户：`GET /admin/api/me/wallet`、`/me/ledger`、`/me/billing`、`/me/usage`。
- 管理员：`GET /admin/api/users/{id}/ledger`、`/billing`、`/admin/api/usage`、`/admin/api/stats/*`。
