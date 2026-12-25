# 部署与运维手册

## 1. 交付物与目录边界

“单二进制”指一个 C++ 网关可执行文件 `matrixrouter(.exe)`；Vue 管理前端构建产物已嵌入该二进制（入口 `/dashboard`）。以下内容独立交付：

| 组件 | 位置 | 说明 |
|---|---|---|
| 网关二进制 | `matrixrouter.exe` + 同目录运行库 DLL | Drogon/Trantor/OpenSSL/JsonCpp/SQLite/libcurl/zlib/brotli/c-ares |
| 插件目录 | `plugins/`（示例：`gw_example_c.dll`、`gw_example_cpp.dll`） | 原生动态库，按配置 allowlist 加载 |
| 数据目录 | 默认 `data/` | `matrixrouter.db`（SQLite）与 `master.key`（首次启动生成） |
| 配置 | `config.json`（参考 `config.example.json`） | 可用 `--config <path>` 或 `MR_CONFIG` 指定 |
| 文档/SDK | `docs/`、`plugin-sdk/` | 协议矩阵、状态机、传输、性能、ABI 头文件与示例 |

## 2. 构建（Windows x64）

前置：Visual Studio Build Tools（含 MSVC 工具链与 Windows SDK）、CMake ≥ 3.21、Ninja、Python 3、Node.js 20+，以及 vcpkg（`VCPKG_ROOT` 或 `C:\vcpkg`，依赖 `drogon`、`openssl`、`sqlite3`、`boost-beast`、`curl`；`curl` 显式启用 `openssl` 后端并关闭默认特性，避免 Windows 下回退到 Schannel）。QuickJS 运行时使用 `third_party/quickjs-ng`（git submodule，`.gitmodules` 指向 `https://github.com/quickjs-ng/quickjs.git`，固定 v0.18.0）：首次检出先执行 `git submodule update --init --recursive`；若目录不存在，CMake 配置阶段通过 FetchContent 联网克隆同一 tag（构建需要网络，离线构建请提前初始化 submodule 或放置该目录源码）。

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
3. 打开 `http://127.0.0.1:8080/dashboard`，用 `admin` 与上述密码登录。
4. 在 **Users & Wallet** 创建普通用户，复制一次性邀请链接；用户在 `/invite?token=...` 设置密码后登录 `/account` 创建网关 API key。也可在 **系统设置** 配置 SMTP、发送测试邮件并开启 `/register` 邮箱验证码注册（默认关闭）。
5. 在 **Providers & Keys** 创建供应商模板/账户，并录入供应商密钥（加密存储，界面只显示短前缀）。
6. 在 **Pricing** 配置价格版本（模型匹配 `*` 或精确模型名），在 **Routing** 配置路由策略；未配置有效价格时请求会被 400 `price_not_configured` 拒绝。

启动日志会输出监听地址、迁移结果、插件加载结果（不输出任何密钥）。

## 4. 配置参考

完整示例见 `config.example.json`。关键项：

| 配置 | 默认 | 说明 |
|---|---|---|
| `listen` / `port` / `threads` | `127.0.0.1` / `8080` / `4` | Drogon 监听地址、端口、IO 线程数；环境变量 `MR_LISTEN`、`MR_PORT`、`MR_THREADS` 可覆盖 |
| `database` | `data/matrixrouter.db` | SQLite 路径（`MR_DB` 可覆盖）；启动时自动执行内嵌迁移，存在待执行迁移时会先在同目录自动备份为 `<db>.bak-<毫秒时间戳>-<随机hex>` |
| `master_key_env` / `master_key_file` | `MATRIXROUTER_MASTER_KEY` / `data/master.key` | 主密钥来源：环境变量优先，其次文件，均不存在时自动生成密钥文件 |
| `previous_master_keys` | `[]` | 密钥轮换期间保留的旧密钥（环境变量 `MATRIXROUTER_PREVIOUS_MASTER_KEYS`，逗号分隔） |
| `ca_bundle_path` / `insecure_skip_tls_verify` | 空 / `false` | 上游 HTTPS CA 与校验开关（后者仅测试用）；Windows 未配置时自动载入系统 `ROOT`/`CA` 证书库 |
| `log_level` | `info` | `trace|debug|info|warn|error|fatal` |
| `gateway.*` | 见示例 | 请求体/缓冲/上游 chunk 上限、连接/TTFT/空闲/总超时、worker 线程、并发上限、默认重试次数与重试退避（`retry_backoff_ms` 默认 0、`retry_backoff_multiplier` 默认 2.0、`retry_max_backoff_ms` 默认 5000）、协议级故障隔离 TTL（`protocol_failure_ttl_seconds` 默认 60，404/405 仅隔离 `(key, protocol)`）、学习标记 TTL（`capability_marker_ttl_seconds` 默认 86400，范围 1..2592000，到期允许一次真实请求探测）、预留下限、key 冷却与失败阈值、WS 回退（`allow_ws_http_fallback` 默认 true）、SSE 队列上限 |
| `session.*` | `enabled=true, ttl_hours=24, max_items=80, keep_recent_items=20` | 会话开关、TTL、清理周期；压缩仅按 IR item 数量触发，含四级降级链、摘要/compact 供应商选择、pack 上限、缓存 TTL、超时与最大轮数（详见 `docs/features/sessions.md`） |
| `admin.*` | 见示例 | 管理会话 TTL、邀请 TTL、首次管理员用户名/密码环境变量名、登录与 API 限流 |
| `accounting.catalog_url` | `https://pi.dev/api/models` | 价格目录来源；`POST /api/price-versions/sync-catalog` 从此 URL 拉取并按最长匹配去重写入价格版本 |
| `plugins.*` | `enabled=false` | 插件总开关、超时/熔断/JS 运行时上限、KV 配额、路由限额、`allow[]` 白名单；详见 `docs/features/plugins-quickjs.md` |
| `plugins.*` | `enabled=false` | 插件总开关、超时、慢 hook 告警阈值、观察 hook 失败策略（`fail_open|fail_closed`）、`allow` 列表 |
| `retention.*` | `0`（永久保留） | `usage_days` / `billing_days` / `audit_days`，由清理定时器执行 |

配置校验失败会拒绝启动并输出明确错误。

### 运行时系统设置（SQLite `system_settings`）

- **学习标记（`capability_markers`）**：**系统设置 → 已学习不可用** 展示 SQLite `capability_markers` 表中的学习标记（TTL `gateway.capability_marker_ttl_seconds`），并可通过 `GET /api/capability-markers` / `DELETE /api/capability-markers/{id}` 查看与清除；标记随 provider/key/model/protocol/feature 隔离，配置指纹变化自动失效。

- **SMTP**：`enabled`、`host`、`port`、`security`（`none|starttls|ssl`，默认 `starttls`）、`username`、`password`、`from_address`、`from_display_name`、`reply_to`、`connect_timeout_ms`、`send_timeout_ms`、`ca_certificate_pem`（可选自定义 CA 证书，保持证书校验开启）、`insecure_tls_skip_verify`（默认 `false`，仅管理员显式开启并在界面警示）。密码使用主密钥 AES-256-GCM 加密（上下文 `smtp_password`），API 与审计只返回 `password_configured` 布尔值；遇到 `self-signed certificate in certificate chain` 时请粘贴对应 CA 证书到 `ca_certificate_pem`，不建议跳过校验。AUTH 由 libcurl 自动协商 PLAIN/LOGIN。发件走独立有界队列与工作线程（满时拒绝并告警，失败指数退避重试最多 3 次，退出时限额排空/中止），不阻塞请求线程。
- **开放注册**：`enabled`（默认 `false`）、`allowed_email_domains`（空=不限）、`code_ttl_seconds`（默认 `600`）、`resend_cooldown_seconds`（默认 `60`）、`email_hourly_limit`、`ip_hourly_limit`、`max_code_attempts`、`product_name`。验证码为 6 位数字（OpenSSL `RAND_bytes`），数据库只存主密钥 HMAC-SHA256 哈希；一次性、过期/尝试超限失效、新码覆盖旧码；发送限流与登录限流复用现有设施，已注册邮箱与未注册邮箱的发送接口响应一致。
- **审计**：`smtp_config_updated`、`smtp_test_sent`、`registration_config_updated`、`compaction_config_updated`、`register_code_sent`、`register_code_failed`、`register_code_rate_limited`、`user_registered` 等事件写入现有审计表，不记录验证码明文与 SMTP 密码。
- **自动压缩**：`max_items`（触发 item 上限）、`keep_recent_items`、`native_trigger_enabled`、`compact_endpoint_enabled`/`compact_endpoint_path`/`compact_endpoint_provider`、`summary_enabled`/`summary_model`/`summary_provider`/`summary_prompt`/`summary_max_chars`、`pack_enabled`/`pack_item_max_chars`/`pack_total_max_chars`、`cache_ttl_hours`、`summary_timeout_ms`、`compact_timeout_ms`、`max_rounds`。旧键 `compaction_threshold_tokens`、`keep_recent_tokens`、`summary_snippet_chars` 会被忽略并告警。

## 5. 主密钥管理、轮换与备份恢复

- 主密钥用于加密供应商密钥（AES-GCM 信封，绑定上下文 `provider_key`）。API key 只存 SHA-256 哈希，不存明文。
- **生成**：未设置 `MATRIXROUTER_MASTER_KEY` 且 `master_key_file` 不存在时，网关生成 32 字节随机密钥写入 `data/master.key`（权限应限制为服务账户可读）。
- **轮换**：
  1. 生成新密钥：设置 `MATRIXROUTER_MASTER_KEY=<new-base64>`（或替换 `master.key`）。
  2. 把旧密钥放入 `previous_master_keys`（或 `MATRIXROUTER_PREVIOUS_MASTER_KEYS`），重启网关；旧密文仍可解密，新写入使用新密钥。
  3. 本版本没有在线批量重加密接口；要完成全量迁移，请在 **Providers & Keys** 重新录入密钥，随后从 `previous_master_keys` 移除旧密钥并重启。
- **备份**：建议先停止网关（或使用 `sqlite3 data/matrixrouter.db ".backup backup.db"` 做一致性备份），同时备份数据库与主密钥（文件或环境变量值）。数据库中的供应商密钥密文离开主密钥不可用；审计、账务与 usage 记录不包含明文密钥。升级时若存在待执行迁移，网关会在同目录自动生成 `<database>.bak-<毫秒时间戳>-<随机hex>` 备份（内存库除外）。
- **恢复**：停止网关，恢复数据库文件与对应主密钥（若使用环境变量则设置相同值），启动后检查 `/health` 与管理员登录。旧备份中的会话可能已过期，清理定时器会自动删除过期会话，不影响 billing/usage/audit。
- **会话数据保留**：默认 24 小时 TTL；删除会话只删除 `sessions` 与 `session_messages`，不删除账务、usage 与审计记录。需要保留更久时调整 `session.ttl_hours` 并自行制定备份策略。

## 6. QuickJS 插件（替代 Sidecar）

Node sidecar 进程、`/internal/sidecar/*` 端点与 `sidecar` 配置段已删除。签到/余额逻辑由 QuickJS 插件承载（示例 `plugins/examples/checkin-demo/`）。

1. `plugins.enabled=true`，在 `plugins.allow[]` 加入目录 `plugins/examples/checkin-demo` 并授予能力（`outbound_fetch, persistent_kv, timers, provider_context, secrets, log, config_schema, route_register, frontend_assets` 等）。
2. 供应商账户任务配置使用新字段 `task_config`（最新结构；旧 `nonsecret_config.sidecar.checkin/balance` 仍作为兼容回退读取）。
3. 任务由网关内置调度器（每 5s）执行并写回 `provider_accounts` 余额/签到时间；任务记录在 `plugin_task`，通过 `/api/plugin-tasks` 查看。
4. 旧表 `sidecar_tasks/sidecar_state` 保留只读不再写入，可按需 `DELETE FROM sidecar_tasks`。
5. 旧配置文件中的 `sidecar` 段会被记为未知 key 警告并忽略，不阻断启动；请删除该段。
6. 详见 `docs/features/plugins-quickjs.md`。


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

- `GET /health`：`status`、版本、`plugins_loaded`。
- 管理 API：`/api/stats/summary`、`/api/stats/timeseries`（24h 折线图数据源，按本地时区显示）、`/api/requests/{id}`（attempts/usage/billing）、`/api/capability-markers`（已学习不可用标记，支持 `DELETE /api/capability-markers/{id}` 清除）、`/api/plugin-tasks`、`/api/plugins`、`/api/audit`、`/api/config-versions`。
- 日志：标准输出/错误；请求错误信息经脱敏（上游密钥不会出现在错误或日志中）。能力透传/降级相关日志关键字：`upstream_error class=capability_rejection|client_invalid|ambiguous_invalid`、`fallback_trigger feature=streaming|websocket|native_compaction action=...`、`capability_marker_hit|marked|probe_start|probe_success|probe_failure|cleared|invalidated`、`request_path transport=ws|http streaming_mode=native|synthesized|aggregated`；不记录请求正文与密钥。
- 常见问题：
  - `price_not_configured`：未配置生效中的价格版本或模型不匹配 `model_pattern`。
  - `insufficient_balance`：钱包余额低于预留估算（`default_output_tokens` 与输出单价决定预留量），需在 **Users & Wallet** 充值。
  - `unsupported_capability` / `unsupported_parameter`：跨协议不支持的字段，或没有匹配生效模型白名单/协议表达能力的候选；能力开关不再参与门控，旧 `capabilities` 功能键会被忽略。检查供应商/密钥 `models`、`model_mapping` 与协议顺序。
  - 上游反复拒绝流式/WS/原生压缩：在 **系统设置 → 已学习不可用** 查看标记（provider/脱敏密钥前缀/model/protocol/feature/标记与到期时间），确认上游能力后清除标记可触发重新探测；tools/json_schema/vision/reasoning 拒绝不会生成标记，查看日志 `upstream_error class=capability_rejection` 与请求 attempts。
  - 插件任务失败：查看 `/api/plugin-tasks` 的 `last_error` 与插件加载日志。

## 10. 配置版本与回滚

每次创建/更新供应商模板、供应商账户、路由策略、价格版本与用户配额都会写入 `config_versions` 快照并记录审计事件。回滚流程：

1. 通过 `GET /api/config-versions?entity_type=<type>&entity_id=<id>`（或 **Audit & Config** 页面）查看历史快照。
2. 用对应 PATCH 管理 API（或页面编辑表单）把实体恢复为旧快照字段；系统会生成新的配置版本并留下审计记录。
3. 本版本不提供自动一键回滚接口，回滚需显式提交旧值。

## 11. 升级与回滚

1. 停止网关。
2. 备份数据库与主密钥。
3. 替换 `matrixrouter.exe` 与运行库 DLL、原生插件库（核对 sha256）与 QuickJS 插件目录。
4. 启动网关：自动执行新的 SQLite 迁移；检查 `/health`、管理员登录与 **Audit & Config**。
5. 启动网关；在 **Plugins** 页面观察插件与任务。
6. 回滚：恢复旧二进制与数据库备份（新迁移可能已修改库结构，需同时恢复备份）。

## 12. 验证命令

```powershell
# 后端单元/集成测试
ctest --test-dir build --output-on-failure


# 端到端（自启网关 + 本地 mock 上游，覆盖协议/SSE/WS/账务/会话/QuickJS 与原生插件）
node scripts\e2e_test.mjs
```
