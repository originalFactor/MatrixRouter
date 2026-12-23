# 教程 8：配置并运行 Sidecar

目标：为供应商账户配置签到/余额任务，启用网关内部 API 并运行 Node sidecar。

## 1. 启用网关侧 sidecar

编辑 `config.json`（或 `config.example.json`）：

```json
{
  "sidecar": {
    "enabled": true,
    "token_env": "MATRIXROUTER_SIDECAR_TOKEN",
    "lease_seconds": 60,
    "allow_non_loopback": false,
    "scheduler_interval_seconds": 30,
    "max_attempts": 5
  }
}
```

设置共享 token（重启网关生效）：

```powershell
$env:MATRIXROUTER_SIDECAR_TOKEN = "<随机长 token，建议 >= 32 字节>"
```

## 2. 为账户配置任务 URL

在供应商账户 `nonsecret_config.sidecar` 中写入任务定义（`PATCH /admin/api/provider-accounts/{id}` 或管理后台）：

```json
{
  "sidecar": {
    "checkin": {
      "enabled": true,
      "interval_minutes": 1440,
      "url": "https://provider.example.com/api/checkin",
      "method": "POST",
      "headers": {"X-Client": "matrixrouter"},
      "body": {"type": "daily"},
      "response_path": "data.checkin",
      "scale": 1
    },
    "balance": {
      "url": "https://provider.example.com/api/balance",
      "method": "GET",
      "response_path": "data.balance",
      "scale": 1000000
    }
  }
}
```

- `url` 必填（http/https）；`method` 缺省签到 POST、余额 GET。
- `response_path` 为从响应 JSON 取数值的点分路径；`scale` 为数值缩放因子。
- 上游鉴权头由网关按模板 `auth_style` 与供应商密钥自动附加，不要写进快照明文。

## 3. 入队任务

```bash
BASE=http://127.0.0.1:8080
AUTH="Authorization: Bearer <管理员 token>"
ACC_ID=<账户 id>

curl -s $BASE/admin/api/provider-accounts/$ACC_ID/tasks -H "$AUTH" \
  -H 'Content-Type: application/json' -d '{
    "type": "checkin",
    "idempotency_key": "2026-12-23"
  }'
```

## 4. 启动 sidecar

```powershell
cd sidecar
$env:MR_GATEWAY_URL = "http://127.0.0.1:8080"
$env:MATRIXROUTER_SIDECAR_TOKEN = "<同一 token>"
$env:MR_SIDECAR_STATE = "data/sidecar-state.json"

# 单次执行（测试）
node src\index.mjs --once

# 常驻轮询
node src\index.mjs
```

## 5. 观察

- 后台 `/admin/sidecar` 查看任务状态；`POST /admin/api/sidecar/tasks/{id}/cancel` 取消 pending 任务。
- sidecar 本地状态文件持久化已完成结果（原子写）；网关不可用时结果队列有界（最多 256 条）并停止领取新任务。
- 失败会按 `sidecar.max_attempts` 重试；退出码 2 表示致命错误（版本不兼容/配置缺失）。

详见 [`docs/features/sidecar.md`](../features/sidecar.md)。
