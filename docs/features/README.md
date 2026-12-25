# MatrixRouter 功能索引

本目录按功能拆分的详细文档。指南类的分步教程见 [`docs/tutorials/`](../tutorials/README.md)。

| 文档 | 内容 |
|---|---|
| [`admin-api.md`](admin-api.md) | 管理 API `/api/*` 全端点参考（认证、用户、钱包、供应商、密钥、路由、定价、请求、审计、统计、会话、插件） |
| [`gateway-api.md`](gateway-api.md) | 网关调用 `/v1/*`、API 密钥鉴权、请求/响应头、错误码、流式与 WebSocket |
| [`protocol.md`](protocol.md) | 统一 IR、三协议入口/出口、跨协议转换、Responses WebSocket |
| [`routing.md`](routing.md) | 候选选择、重试与提交边界、冷却与失效、并发与限流 |
| [`billing.md`](billing.md) | 预付钱包、只追加账本、预留/结算、usage 来源、价格版本 |
| [`providers.md`](providers.md) | 分层供应商配置（全局 < 模板 < 供应商 < 密钥）、模板/供应商/密钥字段、模型聚合、加密存储、健康追踪、迁移与上游传输 |
| [`sessions.md`](sessions.md) | 会话续接、压缩规则、TTL 与删除、`previous_response_id` |
| [`plugins-quickjs.md`](plugins-quickjs.md) | QuickJS 插件运行时、包格式、能力清单、JS 宿主 API、线程模型与签到示例（取代原 sidecar） |
| [`plugins.md`](plugins.md) | 原生 C ABI v1 插件：能力位、加载校验、钩子、fail 策略 |
| [`security.md`](security.md) | 主密钥、供应商密钥加密、账号/API key 访问控制、审计 |
| [`admin-ui.md`](admin-ui.md) | 内嵌 Vue 3 管理后台页面、路由、构建与嵌入 |

其他基础文档：`docs/spec.md`（规格）、`docs/plan.md`（计划）、`docs/decisions.md`（决策记录）、`docs/protocol-matrix.md`（协议矩阵）、`docs/state-machine.md`（状态机）、`docs/transport.md`（传输）、`docs/performance.md`（性能）、`docs/deployment.md`（部署运维）。
