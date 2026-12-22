# MatrixRouter 决策记录（M0 关闭开放项）

本文件把 `spec.md` 第 9 节与 `plan.md` 第 6 节的 12 个开放项冻结为首发实现基线。后续变更须新增决策记录并保留历史。

| # | 开放项 | 首发决策 |
|---|---|---|
| 1 | 性能验收目标 | 见 `docs/performance.md`：128 并发 SSE 流、非流式本地 mock 500 rps、P95 网关额外延迟 < 100 ms、单连接缓冲硬上限 256 KiB、目标负载下进程 RSS < 512 MiB、请求体上限 4 MiB。均可在配置中调整。 |
| 2 | 预付余额预留规则 | 按请求发生时绑定的 `price_version` 估算：`prompt_est = 请求文本/JSON 字节数/4 + 消息开销`，`completion_est = max_tokens`（缺省 1024），预留额 = 输入估算费用 + 输出估算费用 + `reserve_floor_micros`。余额不足在调用上游前以 HTTP 402 `insufficient_balance` 拒绝。供应商返回 usage 时按实际 usage 结算；缺失时使用网关估算并在 `usage_records.usage_source` 标记 `gateway_estimate`（部分供应商字段 + 部分估算标记 `mixed`）。实际费用超过预留时按实际金额扣款，允许可用余额变为负数，后续请求被 402 拒绝；不截断账单。金额统一使用整数微单位（1e-6 货币单位），费率按“每百万 token 微单位”存储，费用向上取整到微单位。 |
| 3 | 用户身份 | 登录标识为唯一 `username` + 密码（PBKDF2-HMAC-SHA256，210000 次迭代，随机盐）。角色 `admin` / `user`。首发不启用 MFA。邀请制：管理员创建用户生成一次性邀请 token（仅存 hash，默认 7 天过期），用户在 `POST /admin/api/auth/accept-invite` 设置密码。管理员会话为随机 256-bit token（仅存 hash），HttpOnly + SameSite=Strict Cookie（同时支持 `Authorization: Bearer` 便于自动化）；可登出、按用户撤销全部会话、停用用户。网关调用使用独立的 client API key（仅存 SHA-256 hash，明文只在创建时返回一次）。 |
| 4 | 会话数据 | 会话内容以明文存储在 SQLite 数据目录（依赖操作系统文件权限，不承诺静态加密）；默认 TTL 24 小时，后台清理只删除 `sessions` 与级联 `session_messages`，不删除 usage/billing/audit。提供管理员/所有者删除会话接口。备份使用 SQLite 在线备份或停服复制，备份介质按敏感数据管理；到期数据在恢复后由清理任务继续删除。 |
| 5 | 多协议矩阵 | 见 `docs/protocol-matrix.md`。首发支持：文本、函数工具调用（`tools`/`tool_choice`）、JSON mode（`json_object`）、JSON schema（需能力位）、用户消息图片输入（需 `vision` 能力位）、流式与非流式。reasoning 参数仅在客户端与上游协议相同且能力允许时透传；跨协议不静默丢弃，返回 400 `unsupported_capability` 或过滤候选。语义性不支持字段（`n>1`、内置工具、`background`、`previous_response_id` 等）显式拒绝；未知非语义字段忽略并记录。 |
| 6 | WebSocket | 客户端路径 `/v1/ws/chat/completions`、`/v1/ws/responses`、`/v1/ws/messages`。帧格式与各协议 SSE 事件 JSON 一致（详见 `docs/protocol-matrix.md`）。上游支持 HTTP/SSE，并在模板 `capabilities.websocket=true` 且配置 `gateway.allow_ws_http_fallback=false` 时使用上游 WS（否则回退 HTTP/SSE，默认允许回退）。连接建立即视为传输提交；每个请求在输出第一帧后不得切换供应商。客户端关闭连接或发送协议对应取消帧会取消当前上游并完成一次终态结算。未知事件类型返回协议错误帧并忽略该帧；不支持重连恢复。 |
| 7 | 供应商重试 | 仅在上游响应尚未对客户端可见（未提交）时重试。可重试：连接建立失败（请求体尚未发送）、上游 HTTP 408/429/500/502/503/504、401/403（标记 key 失效或冷却并尝试下一候选）、404（模型/端点不可用）。不可重试：400/409/413/422 等请求错误、内容策略错误、请求体发送完成后连接中断且未收到响应（可能已在上游执行，避免重复计费）、已提交输出后的任何故障。429/5xx 对 key 设置冷却（尊重 `Retry-After`，上限 300 秒）。 |
| 8 | Drogon/Trantor 验证 | 固定 Drogon 1.9.14（vcpkg baseline `0cd8f102740ded67d1f23db399054666f3b95c90`）。验证结论见 `docs/transport.md`：Drogon 用于 HTTP/SSE/WS 服务端；上游增量读取/暂停/取消由独立可替换的上游传输适配层实现（OpenSSL + 阻塞 socket 工作线程 + 有界队列），不依赖 Drogon `HttpClient` 的整包回调，也不使用无界队列。 |
| 9 | 主密钥 | 32 字节主密钥来自环境变量 `MATRIXROUTER_MASTER_KEY`（base64 或 hex）或受保护文件 `master_key_file`（不存在时自动生成并以 0600/当前用户 ACL 写入）。供应商 key 使用 AES-256-GCM 加密，密文信封带 key id：`mr1:<keyid>:<base64(nonce|tag|ciphertext)>`。支持配置 `previous_master_keys` 做读取回退；提供 `matrixrouter rekey` 命令把全部上游 key 重加密到当前主密钥。主密钥不得与数据库备份放在同一可读位置。 |
| 10 | sidecar IPC | 仅 loopback HTTP：主进程 `127.0.0.1:8080` 上的 `/internal/sidecar/*` 端点，要求 `X-Sidecar-Token` 常量时间校验，非 loopback 对端默认拒绝。sidecar 主动轮询 claim/heartbeat 并回写结果；任务表在 SQLite，租约 60 秒，幂等键唯一。sidecar 本地状态文件持久化已完成结果，主进程不可用时结果队列有界（最多 256 条）并停止 claim 新任务。 |
| 11 | 插件发布信任 | 仅加载配置 `plugins.allow[]` 白名单中的动态库；每项可指定 `sha256`、`factory_id`、`granted_capabilities`、插件配置 JSON 与失败策略。hash 不匹配或请求 capability 超出授权则拒绝加载并写审计事件。只在启动/受控重启加载，不提供热卸载；禁用通过配置后重启完成并审计。 |
| 12 | 24 小时图表 | 指标：请求数（总数/成功/失败）、prompt/completion/total tokens、用户收入（billing 金额）、供应商成本（usage 成本）、错误数。粒度 15 分钟（96 桶），时间范围 24 小时；时间戳以 UTC 存储与返回，UI 按浏览器本地时区或管理员选择的时区偏移展示；前端每 30 秒轮询刷新。数据从明细表按时间桶聚合，后续如成为瓶颈再增加可重算聚合表。 |

## 额外实现约定

- 数据库默认 `data/matrixrouter.db`（SQLite WAL，`foreign_keys=ON`，`busy_timeout=5000`）。
- 时间戳统一 UTC ISO-8601 毫秒精度 `YYYY-MM-DDTHH:MM:SS.sssZ`。
- ID 使用随机 UUIDv4；trace ID 为 32 位十六进制随机串。
- 网关 API key 格式 `mr_<12 hex>_<40 hex>`，存储 SHA-256 hash 与前 12 位展示 prefix。
- 会话跨请求使用请求头 `X-MatrixRouter-Session-Id`（可选）；响应头返回 `X-MatrixRouter-Session-Id`。首次请求可不带，成功后响应头给出服务端生成的 session ID；后续请求带上即可续接历史。请求失败不创建/更新会话消息。
- 管理 API 位于 `/admin/api/*`，网关 API 位于 `/v1/*`，管理 UI 位于 `/admin/`。
