# 教程 8：配置并运行 QuickJS 签到插件

目标：用 QuickJS 插件（已替代原 Node sidecar）为供应商账户执行签到/余额任务。

## 1. 启用插件并加入签到示例

在 `config.json` 设置：

```json
{
  "plugins": {
    "enabled": true,
    "js_timeout_ms": 3000,
    "allow": [
      {
        "id": "checkin-demo",
        "path": "plugins/examples/checkin-demo",
        "granted_capabilities": [
          "log", "metrics", "request_kv", "outbound_fetch", "persistent_kv",
          "timers", "provider_context", "secrets", "config_schema",
          "route_register", "frontend_assets"
        ]
      }
    ]
  }
}
```

示例目录自带 `manifest.json` 与 `index.js`，脚本逻辑对齐旧 `sidecar.mjs`：认证头由宿主注入 `auth_value` 引用，自动补 `Idempotency-Key`，按 `response_path`/`scale` 解析余额。

## 2. 配置账户签到/余额参数

在供应商 `task_config` 写入（旧 `nonsecret_config` 作为兼容回退仍可读取）：

```json
{
  "sidecar": {
    "checkin": { "enabled": true, "interval_minutes": 1440, "url": "https://provider.example.com/checkin", "method": "POST", "body": { "action": "checkin" } },
    "balance": { "enabled": true, "interval_minutes": 60, "url": "https://provider.example.com/balance", "method": "GET", "response_path": "data.balance", "scale": 1000000 }
  }
}
```

## 3. 启动与观察

启动网关后插件即被加载。管理后台 **Plugins** 页面可看到 `checkin-demo`（`kind=quickjs`）、能力、钩子、熔断与任务列表；如需手动触发：

```powershell
POST /api/provider-accounts/{id}/tasks  { "type": "checkin" }
```

任务结果（`plugin_task`）与账户 `balance_micros / balance_currency / last_checkin_at / last_balance_at` 会自动更新；插件路由 `GET /p-checkin-demo/api/last-checkin` 返回最近一次结果，前端入口 `/plugins/checkin-demo/index.html` 以 iframe 挂载。

详见 [`docs/features/plugins-quickjs.md`](../features/plugins-quickjs.md)。
