# Sidecar：签到与余额任务

Sidecar 是一个零依赖的 Node.js（≥ 20，ESM，内置模块）worker，主动轮询网关完成任务型任务（供应商签到、余额查询）。网关不主动连接外部；sidecar 通过回环 HTTP 调用 `/internal/sidecar/*`。实现见 `backend/src/sidecar/`、`sidecar/src/`。

## 1. 架构

```text
gateway (127.0.0.1)                sidecar (node)
  /internal/sidecar/tasks/claim  ◀── 轮询领取任务（X-Sidecar-Token）
  /internal/sidecar/heartbeat   ◀── 心跳
  /internal/sidecar/tasks/{id}/result ◀── 回写结果（幂等）
  /admin/api/sidecar/tasks       ◀── 管理查询/取消
```

- 任务持久化在 SQLite；租约 `sidecar.lease_seconds`（默认 60s），超时未完成可被重新领取。
- 幂等键唯一；sidecar 本地状态文件（`MR_SIDECAR_STATE`，默认 `data/sidecar-state.json`）以原子写（临时文件+rename）持久化已完成结果；网关不可用时结果队列有界（最多 256 条）并停止领取新任务。
- sidecar 仅使用 Node 内置模块，无需 `npm install`。

## 2. 配置

**网关 `sidecar` 配置段**：

| 配置 | 默认 | 说明 |
|---|---|---|
| `sidecar.enabled` | `false` | sidecar 内部 API 开关 |
| `sidecar.token_env` | `MATRIXROUTER_SIDECAR_TOKEN` | 共享 token 环境变量名 |
| `sidecar.lease_seconds` | `60` | 任务租约 |
| `sidecar.allow_non_loopback` | `false` | 是否允许非回环对端 |
| `sidecar.scheduler_interval_seconds` | `30` | 调度周期 |
| `sidecar.max_attempts` | `5` | 任务最大重试次数 |

**任务触发**：管理员调用 `POST /admin/api/provider-accounts/{id}/tasks`，Body `{type:"checkin"|"balance", idempotency_key?}`，为账户的第一个 active key 入队任务。

**任务请求快照**来自账户 `nonsecret_config.sidecar.<type>`：

```json
{
  "sidecar": {
    "checkin": {
      "url": "https://provider.example.com/checkin",
      "method": "POST",
      "headers": {"X-Client": "matrixrouter"},
      "body": {"action": "checkin"},
      "response_path": "data.checkin",
      "scale": 1
    },
    "balance": {
      "enabled": true,
      "interval_minutes": 60,
      "url": "https://provider.example.com/balance",
      "method": "GET",
      "response_path": "data.balance",
      "scale": 1000000
    }
  }
}
```

- `url` 必填（`http://` 或 `https://`）；`method` 缺省签到 POST、余额 GET。
- `headers` 为 `{header: value}`；`body` 可为对象或字符串。
- `response_path` 指定从响应 JSON 中提取数值的路径（点分）；`scale` 为数值缩放因子。
- 上游鉴权头由网关按模板 `auth_style` 与供应商密钥自动附加，不写入快照明文。
- **自动调度**（`scheduler_interval_seconds`，默认 30s）：对 `status=active` 的账户，若 `sidecar.<type>` 中 `enabled=true`，则按 `interval_minutes`（默认 360）分桶自动入队；同一桶已有任务或存在 pending/running 任务时跳过，幂等键包含分桶号。
- `enabled=false` 时不会自动调度，只能通过 `POST /admin/api/provider-accounts/{id}/tasks` 手动入队。

## 3. 运行

```powershell
$env:MR_GATEWAY_URL = "http://127.0.0.1:8080"
$env:MATRIXROUTER_SIDECAR_TOKEN = "<same-token>"
$env:MR_SIDECAR_STATE = "data/sidecar-state.json"
node sidecar\src\index.mjs

# 单次执行（测试/定时任务）
node sidecar\src\index.mjs --once
# 或 MR_SIDECAR_ONCE=1
```

- `MR_GATEWAY_URL` 默认 `http://127.0.0.1:8080`；`MATRIXROUTER_SIDECAR_TOKEN`（或 `MR_SIDECAR_TOKEN`）必填，建议 ≥ 32 字节随机串；网关侧配置同一值。
- sidecar 仅调用 `claim` / `heartbeat` / `result` 端点，不监听端口。

## 4. 内部管理 API

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/admin/api/sidecar/tasks` | 任务列表 |
| POST | `/admin/api/sidecar/tasks/{id}/cancel` | 取消 pending 任务 |

任务状态与失败重试由 `sidecar.max_attempts` 控制；达到上限后任务标记失败。

## 5. 模式与错误

- 致命 `SidecarError`（版本不兼容、配置缺失）与可重试错误区分对待；退出码 2 表示致命错误，便于进程管理器发现。
- 心跳校验网关主版本兼容性。
- SIGINT/SIGTERM 干净退出。
- 测试：`cd sidecar; node --test test/`。
