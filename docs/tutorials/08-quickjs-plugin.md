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
        "net_allowlist": ["provider.example.com"],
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

将 `net_allowlist` 中的主机替换为实际供应商主机，启动网关后打开供应商账户页面。

## 2. 选择插件并填写凭据

1. 选择供应商账户，确认首个基础地址。示例插件会在该地址后追加 `/checkin` 和 `/balance`。
2. 在签到任务中选择 `checkin-demo`，填写完整的 Authorization 请求头值（如 `Bearer …`），按需填写 Cookie。
3. 在余额任务中选择插件并独立填写凭据。示例插件从响应的 `data.balance` 读取余额，按每单位一百万微单位换算。
4. 按需打开定时任务并填写分钟间隔。保存账户后可在对应任务下手动入队。再次编辑时留空会保留已保存的凭据。更换插件需要重新填写，移除插件并保存会清除该任务的凭据。

旧版 URL 任务可以继续运行。选择插件并保存后，该任务改用插件表单。

## 3. 启动与观察

启动网关后插件即被加载。管理后台 **Plugins** 页面可看到 `checkin-demo`（`kind=quickjs`）、能力、钩子、熔断与任务列表；如需手动触发：

```powershell
POST /api/provider-accounts/{id}/tasks  { "type": "checkin" }
```

任务结果（`plugin_task`）与账户 `balance_micros / balance_currency / last_checkin_at / last_balance_at` 会自动更新；插件路由 `GET /p-checkin-demo/api/last-checkin` 返回最近一次结果，前端入口 `/plugins/checkin-demo/index.html` 以 iframe 挂载。

详见 [`docs/features/plugins-quickjs.md`](../features/plugins-quickjs.md)。
