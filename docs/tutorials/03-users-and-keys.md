# 教程 3：用户、钱包与 API 密钥

目标：创建一个终端用户、接受邀请设密码、充值钱包并发放网关 API key。

## 1. 创建用户（管理员）

```bash
BASE=http://127.0.0.1:8080
TOKEN=$(curl -s $BASE/admin/api/auth/login -H 'Content-Type: application/json' \
  -d '{"username":"admin","password":"ChangeMe-Strong-Password!"}' | jq -r .token)
AUTH="Authorization: Bearer $TOKEN"

curl -s $BASE/admin/api/users -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "username": "alice",
  "role": "user"
}'
```

响应包含 `user` 与一次性 `invite_token`（仅此次返回；`invite_expires_at` 为过期时间）。也可在后台 `/admin/users` 创建并复制邀请链接。

## 2. 用户接受邀请并设置密码

```bash
curl -s $BASE/admin/api/auth/accept-invite -H 'Content-Type: application/json' -d '{
  "token": "<invite_token>",
  "password": "Alice-Strong-Password!"
}'
```

用户之后可在 `http://127.0.0.1:8080/admin/invite?token=...` 或直接调用该端点。获得管理会话（返回 `token`，可作 `Authorization: Bearer`）后，用 `/admin/api/me/*` 管理个人资源。

## 3. 钱包充值（管理员）

金额单位为微单位（1 货币单位 = 1,000,000 微单位），正数充值、负数扣减：

```bash
USER_ID=<alice 的用户 id>

curl -s $BASE/admin/api/users/$USER_ID/wallet/adjust -H "$AUTH" \
  -H 'Content-Type: application/json' -d '{
    "amount_micros": 10000000,
    "note": "initial credit ($10)"
  }'
```

用户可通过 `GET /admin/api/me/wallet` 查看余额；`/admin/api/me/ledger` 查看只追加账本。

## 4. 创建网关 API key

用户自己登录后（或在后台 `/admin/account`）创建：

```bash
USER_TOKEN=<alice 登录返回的 token>

curl -s $BASE/admin/api/me/api-keys -H "Authorization: Bearer $USER_TOKEN" \
  -H 'Content-Type: application/json' -d '{"label": "macbook"}'
```

响应中的 `key`（形如 `mr_<12hex>_<40hex>`）**只显示一次**，请立即保存。服务端只存 SHA-256 哈希与前缀。

管理员也可代为创建：`POST /admin/api/users/{user_id}/api-keys`。

## 5. 配额（可选）

```bash
curl -s $BASE/admin/api/users/$USER_ID/quota -H "$AUTH" \
  -H 'Content-Type: application/json' -d '{
    "max_concurrent": 8,
    "max_requests_per_minute": 120
  }'
```

## 6. 验证

用该 key 调用 `GET /v1/models`：

```bash
curl $BASE/v1/models -H "Authorization: Bearer mr_<12hex>_<40hex>"
```

下一步：[教程 4：第一次请求](04-first-request.md)。
