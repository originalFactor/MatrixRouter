# 部署与运维手册

## 1. 交付物与目录边界

“单二进制”指一个 C++ 网关可执行文件 `matrixrouter(.exe)`；Vue 管理前端构建产物已嵌入该二进制（`/admin/`）。以下内容独立交付：

| 组件 | 位置 | 说明 |
|---|---|---|
| 网关二进制 | `matrixrouter.exe` + 同目录运行库 DLL | Drogon/Trantor/OpenSSL/JsonCpp/SQLite/zlib/brotli/c-ares |
| Node sidecar | `sidecar/` | 仅使用 Node 内置模块（Node ≥ 20），无需 `npm install` 即可运行 |
| 插件目录 | `plugins/`（示例：`gw_example_c.dll`、`gw_example_cpp.dll`） | 原生动态库，按配置 allowlist 加载 |
| 数据目录 | 默认 `data/` | `matrixrouter.db`（SQLite）与 `master.key`（首次启动生成） |
| 配置 | `config.json`（参考 `config.example.json`） | 可用 `--config <path>` 或 `MR_CONFIG` 指定 |
| 文档/SDK | `docs/`、`plugin-sdk/` | 协议矩阵、状态机、传输、性能、ABI 头文件与示例 |

## 2. 构建（Windows x64）

前置：Visual Studio Build Tools（含 MSVC 工具链与 Windows SDK）、CMake ≥ 3.21、Ninja、Python 3、Node.js 20+，以及 vcpkg（`VCPKG_ROOT` 或 `C:\vcpkg`，依赖 `drogon`、`openssl`、`sqlite3`）。

```powershell
# 校验工具链并安装 vcpkg / npm 依赖
powershell -ExecutionPolicy Bypass -File .\manage.ps1 setup

# 构建前端与管理后端（内嵌前端资源）
powershell -ExecutionPolicy Bypass -File .\manage.ps1 build
```

构建内部等价于执行 `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=<repo>\vcpkg_installed\x64-windows`，再 `cmake --build build`；CMake 配置阶段会把 `frontend/dist` 与 `migrations/*.sql` 重新嵌入。

构建同时产出：

- `build/matrixrouter.exe`
- `build/backend_tests.exe`（CTest）
- `build/gw_example_c.dll`、`build/gw_example_cpp.dll`（插件示例）

前端源码变更后重新执行 `manage.ps1 build` 即可同时重建前端并重新嵌入；仅重建后端可加 `-SkipFrontend`。

发布包：`powershell -ExecutionPolicy Bypass -File .\manage.ps1 publish`（构建前端/后端、运行测试与 e2e、在 `dist/` 生成 zip）。

## 3. 首次启动与管理员引导

1. 设置首次管理员密码环境变量（仅当 `users` 表为空时生效）：
   ```powershell
   $env:MATRIXROUTER_ADMIN_PASSWORD = "<strong-password>"
   ```
2. 启动网关：
   ```powershell
   .\matrixrouter.exe --config config.json
   ```
3. 打开 `http://127.0.0.1:8080/admin/`，用 `admin` 与上述密码登录。
4. 在 **Users & Wallet** 创建普通用户，复制一次性邀请链接；用户在 `/admin/invite?token=...` 设置密码后登录 `/admin/account` 创建网关 API key。
5. 在 **Providers & Keys** 创建供应商模板/账户，并录入供应商密钥（加密存储，界面只显示短前缀）。
6. 在 **Pricing** 配置价格版本（模型匹配 `*` 或精确模型名），在 **Routing** 配置路由策略；未配置有效价格时请求会被 400 `price_not_configured` 拒绝。

启动日志会输出监听地址、迁移结果、插件加载结果（不输出任何密钥）。

## 4. 配置参考

完整示例见 `config.example.json`。关键项：

| 配置 | 默认 | 说明 |
|---|---|---|
| `listen` / `port` / `threads` | `127.0.0.1` / `8080` / `4` | Drogon 监听地址、端口、IO 线程数；环境变量 `MR_LISTEN`、`MR_PORT`、`MR_THREADS` 可覆盖 |
| `database` | `data/matrixrouter.db` | SQLite 路径（`MR_DB` 可覆盖）；启动时自动执行内嵌迁移 |
| `master_key_env` / `master_key_file` | `MATRIXROUTER_MASTER_KEY` / `data/master.key` | 主密钥来源：环境变量优先，其次文件，均不存在时自动生成密钥文件 |
| `previous_master_keys` | `[]` | 密钥轮换期间保留的旧密钥（环境变量 `MATRIXROUTER_PREVIOUS_MASTER_KEYS`，逗号分隔） |
| `ca_bundle_path` / `insecure_skip_tls_verify` | 空 / `false` | 上游 HTTPS CA 与校验开关（后者仅测试用） |
| `log_level` | `info` | `trace|debug|info|warn|error|fatal` |
| `gateway.*` | 见示例 | 请求体/缓冲/上游 chunk 上限、连接/TTFT/空闲/总超时、worker 线程、并发上限、默认重试次数、预留下限、key 冷却与失败阈值、WS 回退、SSE 队列上限 |
| `session.*` | `enabled=true, ttl_hours=24` | 会话开关、TTL、清理周期、压缩阈值与保留 token 数 |
| `admin.*` | 见示例 | 管理会话 TTL、邀请 TTL、首次管理员用户名/密码环境变量名、登录与 API 限流 |
| `sidecar.*` | `enabled=false` | sidecar 内部 API 开关、token 环境变量名、租约、是否允许非回环、调度周期、最大重试 |
| `plugins.*` | `enabled=false` | 插件总开关、超时、慢 hook 告警阈值、观察 hook 失败策略（`fail_open|fail_closed`）、`allow` 列表 |
| `retention.*` | `0`（永久保留） | `usage_days` / `billing_days` / `audit_days`，由清理定时器执行 |

配置校验失败会拒绝启动并输出明确错误。

## 5. 主密钥管理、轮换与备份恢复

- 主密钥用于加密供应商密钥（AES-GCM 信封，绑定上下文 `provider_key`）。API key 只存 SHA-256 哈希，不存明文。
- **生成**：未设置 `MATRIXROUTER_MASTER_KEY` 且 `master_key_file` 不存在时，网关生成 32 字节随机密钥写入 `data/master.key`（权限应限制为服务账户可读）。
- **轮换**：
  1. 生成新密钥：设置 `MATRIXROUTER_MASTER_KEY=<new-base64>`（或替换 `master.key`）。
  2. 把旧密钥放入 `previous_master_keys`（或 `MATRIXROUTER_PREVIOUS_MASTER_KEYS`），重启网关；旧密文仍可解密，新写入使用新密钥。
  3. 本版本没有在线批量重加密接口；要完成全量迁移，请在 **Providers & Keys** 重新录入密钥，随后从 `previous_master_keys` 移除旧密钥并重启。
- **备份**：建议先停止网关（或使用 `sqlite3 data/matrixrouter.db ".backup backup.db"` 做一致性备份），同时备份数据库与主密钥（文件或环境变量值）。数据库中的供应商密钥密文离开主密钥不可用；审计、账务与 usage 记录不包含明文密钥。
- **恢复**：停止网关，恢复数据库文件与对应主密钥（若使用环境变量则设置相同值），启动后检查 `/health` 与管理员登录。旧备份中的会话可能已过期，清理定时器会自动删除过期会话，不影响 billing/usage/audit。
- **会话数据保留**：默认 24 小时 TTL；删除会话只删除 `sessions` 与 `session_messages`，不删除账务、usage 与审计记录。需要保留更久时调整 `session.ttl_hours` 并自行制定备份策略。

## 6. Sidecar 部署

Sidecar 通过受限回环 HTTP 主动轮询网关，不监听外部端口。

1. 在网关配置启用 `sidecar.enabled=true`，设置 `MATRIXROUTER_SIDECAR_TOKEN=<random-token>`（与 sidecar 共享，长度建议 ≥ 32 字节）；保持 `allow_non_loopback=false`。
2. 在供应商账户的 `nonsecret_config.sidecar` 中配置 `checkin` / `balance` 的 URL、方法、headers、body、`response_path`、`scale`。
3. 先启动网关，再启动 sidecar：
   ```powershell
   $env:MR_GATEWAY_URL = "http://127.0.0.1:8080"
   $env:MATRIXROUTER_SIDECAR_TOKEN = "<same-token>"
   node sidecar\src\index.mjs
   ```
4. 其他 sidecar 环境变量：`MR_SIDECAR_STATE`（本地状态文件，默认 `data/sidecar-state.json`）、`MR_SIDECAR_POLL_MS`（默认 1000）、`MR_SIDECAR_WORKER_ID`、`MR_SIDECAR_LEASE_SECONDS`（默认 60）、`MR_SIDECAR_MAX_QUEUE`（默认 256，主进程不可用时本地结果队列上限）；`--once` 或 `MR_SIDECAR_ONCE=1` 执行一轮后退出。
5. 幂等与重启：已执行结果按 `idempotency_key` 持久化在本地状态文件，任务被重新投递时直接回放结果而不重复调用供应商；可重试的上游失败不缓存。结果队列满或主进程不可用时停止 claim 新任务。
6. 版本兼容：sidecar 在心跳中携带版本，主进程返回 `server_version`；主版本不一致时 sidecar 以非零码退出（`version_mismatch`）。token 错误（401/403）同样致命退出，需修复配置后重启。
7. 在管理后台 **Sidecar** 页面查看心跳（`stale` 表示超过 3 倍租约无心跳）、任务状态、取消任务与最后错误。

## 7. 插件部署

- 在 `plugins.allow` 中逐项声明：`id`、`path`、`factory_id`、`sha256`（强烈建议填写，大小写不敏感）、`granted_capabilities`（`log`、`metrics`、`request_kv`、`candidate_select`、`request_header_modify`、`response_observe`）、可选 `config` 与 `fail_policy`。
- 启动时加载并协商 ABI v1；请求能力超出授权、sha256 不匹配、ABI 不兼容、缺少必需 hook 等都会拒绝加载并记录审计（`plugin_load_failed` / `plugin_capability_denied`），失败原因持久化在 `plugin_state` 并在 **Plugins** 页面展示。
- 原生插件与网关同进程运行，**capability 不是安全沙箱**：只加载可信来源的库，并保持 allowlist 与 sha256 校验；插件崩溃/死锁会影响网关进程。
- 插件变更需要重启网关生效；热路径 hook 超时由 `plugins.timeout_ms` 控制。

## 8. 安全加固与限流

- 默认仅监听 `127.0.0.1`。对外提供服务时建议在前方放置 TLS 反向代理（Nginx/Caddy），不要直接暴露管理 API 或 sidecar 内部 API；`/internal/sidecar/*` 默认拒绝非回环对端并校验 `X-Sidecar-Token`（常量时间比较）。
- 管理登录按来源 IP 限流（`admin.login_rate_limit_per_minute`，默认 20/分钟）；用户网关请求受每用户配额策略（`max_concurrent`、`max_requests_per_minute`）与全局并发限制约束。
- 管理员会话使用 HttpOnly Cookie（`mr_admin_session`）或 Bearer token；禁用用户会撤销其 Web 会话，撤销 API key 立即生效。
- 审计记录登录、用户/钱包/API key、供应商模板/账户/密钥、路由、价格、配额、会话删除、sidecar 任务与插件加载事件；审计详情不写入明文密钥或完整 API key。
- 供应商密钥在 API 中只返回短前缀；前端的一次性邀请链接、完整 API key 仅在创建响应中显示一次。

## 9. 监控与排障

- `GET /health`：`status`、版本、sidecar 状态（enabled、last heartbeat、version）、`plugins_loaded`。
- 管理 API：`/admin/api/stats/summary`、`/admin/api/stats/timeseries`（24h 折线图数据源，按本地时区显示）、`/admin/api/requests/{id}`（attempts/usage/billing）、`/admin/api/sidecar/tasks`、`/admin/api/plugins`、`/admin/api/audit`、`/admin/api/config-versions`。
- 日志：标准输出/错误；请求错误信息经脱敏（上游密钥不会出现在错误或日志中）。
- 常见问题：
  - `price_not_configured`：未配置生效中的价格版本或模型不匹配 `model_pattern`。
  - `insufficient_balance`：钱包余额低于预留估算（`default_output_tokens` 与输出单价决定预留量），需在 **Users & Wallet** 充值。
  - `unsupported_capability` / `unsupported_parameter`：跨协议不支持的字段或模板缺少对应能力位（如 `vision`、`json_schema`、`tools`），检查模板 `capabilities`。
  - `sidecar` 页面 `stale=true`：检查 sidecar 进程、`MR_GATEWAY_URL` 与 token。

## 10. 配置版本与回滚

每次创建/更新供应商模板、供应商账户、路由策略、价格版本与用户配额都会写入 `config_versions` 快照并记录审计事件。回滚流程：

1. 通过 `GET /admin/api/config-versions?entity_type=<type>&entity_id=<id>`（或 **Audit & Config** 页面）查看历史快照。
2. 用对应 PATCH 管理 API（或页面编辑表单）把实体恢复为旧快照字段；系统会生成新的配置版本并留下审计记录。
3. 本版本不提供自动一键回滚接口，回滚需显式提交旧值。

## 11. 升级与回滚

1. 停止 sidecar，再停止网关（避免结果回写中断）。
2. 备份数据库与主密钥。
3. 替换 `matrixrouter.exe` 与运行库 DLL、插件库（核对 sha256）与 sidecar 源码。
4. 启动网关：自动执行新的 SQLite 迁移；检查 `/health`、管理员登录与 **Audit & Config**。
5. 启动 sidecar；观察 **Sidecar** 页面心跳与任务。
6. 回滚：恢复旧二进制与数据库备份（新迁移可能已修改库结构，需同时恢复备份）。

## 12. 验证命令

```powershell
# 后端单元/集成测试
ctest --test-dir build --output-on-failure

# sidecar 测试
cd sidecar; node --test test/

# 端到端（自启网关 + 本地 mock 上游，覆盖协议/SSE/WS/账务/会话/sidecar/插件）
node scripts\e2e_test.mjs
```
