# 教程 8：配置并运行 QuickJS 签到插件

目标：用 QuickJS 插件（已替代原 Node sidecar）为供应商账户执行签到/余额任务。

## 1. 启用插件并加入预设适配器

在 `config.json` 设置：

```json
{
  "plugins": {
    "enabled": true,
    "js_timeout_ms": 3000,
    "allow": [
      {
        "id": "magpie-presets",
        "path": "plugins/builtin/magpie-presets",
        "net_allowlist": ["provider.example.com"],
        "granted_capabilities": [
          "log", "outbound_fetch", "provider_context", "secrets"
        ]
      }
    ]
  }
}
```

将 `net_allowlist` 中的主机替换为实际供应商主机，启动网关后打开供应商账户页面。

## 2. 选择插件并填写凭据

1. 选择供应商账户，确认首个基础地址。
2. 在签到任务中选择 `magpie-presets`，填写 `preset` 为 `newapi`，再填写 access token。当前内置签到适配器支持 `newapi`，`generic`/`http` 可执行账户任务中配置的通用 URL。
3. 在余额任务中选择插件并填写 `preset`。支持 `openai`、`sub2api`、`newapi`、`anyrouter` 和 `generic`/`http`。NewAPI 和 AnyRouter 可选填写 `user_id`。
4. 按需打开定时任务并填写分钟间隔。保存账户后可在对应任务下手动入队。再次编辑时留空会保留已保存的凭据。更换插件需要重新填写，移除插件并保存会清除该任务的凭据。

旧版 URL 任务可以继续运行。选择插件并保存后，该任务改用插件表单。

## 3. 启动与观察

启动网关后插件即被加载。管理后台 **Plugins** 页面可看到 `magpie-presets`（`kind=quickjs`）、能力、熔断与任务列表；如需手动触发：

```powershell
POST /api/provider-accounts/{id}/tasks  { "type": "checkin" }
```

任务结果（`plugin_task`）与账户 `balance_micros / balance_currency / last_checkin_at / last_balance_at` 会自动更新。

`plugins/examples/magpie-presets/` 是同一任务接口的最小 example。它只实现 `generic`/`http`，适合复制后添加新的站点 API 流程。Magpie 原有依赖 Telegram、WAF 或浏览器会话的 preset 需要在 MatrixRouter 插件中按站点能力单独实现，不能直接加载 Magpie 的 TypeScript 入口。

详见 [`docs/features/plugins-quickjs.md`](../features/plugins-quickjs.md)。
