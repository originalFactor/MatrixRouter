# MatrixRouter 修复与重构计划

## Context

本计划针对审查中剩余的正确性、请求生命周期、管理界面契约、迁移、构建发布和 ABI/API 完整性问题。插件与主程序处于同等级信任模型，因此不恢复 capability 隔离、网络 allowlist 或 `allow_private` 限制。最终状态应保证请求、attempt、钱包结算和流式响应在异常、取消、超时、关闭路径下都有可恢复终态，并让最终发布包经过与源码一致的验证。

## Approach

### 1. 统一请求终态、attempt 终态和结算恢复

1. 在 `backend/src/execution/executor.cpp` 的 `GatewayExecutor::execute()` 中把当前局部 `finalize` 重构为单一终态提交器。它必须先执行 `AccountingStore::settle()`，只有成功返回后才设置本地 `settled=true` 并释放并发槽位。任何 `settle()` 异常都必须记录 request id、trace id 和异常信息，不得吞掉。
2. 在 `backend/include/matrixrouter/accounting/store.h` 和 `backend/src/accounting/store.cpp` 增加 `markSettlementFailureInTx` 或等价的持久化入口，写入 `request_records.error_category='settlement_failed'`、错误信息和完成时间前，确保已有 reservation 不被伪装为已完成。更新 `recoverPendingRequests()` 处理 `settlement_failed`，保留幂等 ledger key。
3. 在 `backend/src/main.cpp` 的现有 10 秒 maintenance callback 中调用新的 pending-settlement recovery。恢复过程每轮只领取有限数量的 pending request，使用已有 `settle()` 幂等键重试，单条失败不得阻塞后续记录。数据库异常只记录 warning 并等待下一轮。
4. 在 `backend/src/execution/executor.cpp` 创建 `RequestAttempt` 后使用 RAII finalizer 或等价的局部守卫。所有 custom provider build/transform 失败、目标地址拒绝、UpstreamRequest middleware 拒绝、取消、异常和正常返回路径都必须完成 `finishAttempt()`。已完成的 attempt 不得被重复覆盖。
5. 在 `backend/tests/core_tests.cpp` 增加并注册确定性测试，覆盖 settlement 异常后的 request 状态、恢复重试幂等、插件失败后的 `finished_at`、同一 request 的重复 settlement 不会重复扣费。

### 2. 统一 monotonic deadline 与取消传播

1. 复用 `backend/include/matrixrouter/core/util.h` 中已有的 `steadyNowMs()`，把 `BoundedStreamQueue` 的 `pushDeadlineMs_` 语义改为 monotonic deadline，并更新 `backend/include/matrixrouter/execution/stream_sink.h` 的注释。
2. 在 `backend/src/execution/executor.cpp` 为每个 request 计算一个固定的 `requestDeadlineSteadyMs`。重试 backoff 改为分片等待，每 25ms 到 50ms 检查 `clientAlive`、`shuttingDown_` 和剩余 deadline。backoff 必须限制在剩余 budget 内。
3. 将同一个 absolute deadline 传给 `UpstreamConnection::openHttp(..., deadlineMs)`、TLS、写入、响应头、WebSocket upgrade 和 body/frame 读取。修改 `backend/src/transport/upstream.cpp`，禁止 TLS 或 WebSocket 阶段从当前时间重新创建完整 deadline。
4. 为非流式 `readAll()` 路径增加短时间片取消检查。复用 `GatewayRequest::clientAlive`，客户端断开时调用 `UpstreamConnection::cancel()`，返回 cancelled 结果，不再继续调用 `finish()`。
5. 在 `backend/src/execution/stream_sink.cpp` 让 `finish()` 和 `abort()` 设置明确的终态，`push()` 只接受 open 状态。并发 producer 在终态后立即返回 false，consumer drain 行为保持现有成功流语义。
6. 在 `backend/tests/core_tests.cpp` 增加超时、deadline、客户端断开、queue finish/abort 并发的确定性测试。禁止使用真实长 sleep，使用短 deadline 和可控 fake liveness。

### 3. 修复异常可观测性和钱包边界

1. 在 `backend/src/execution/pool.cpp` 的任务执行 catch 中记录异常，并通过 executor finalizer 或恢复状态保证异常任务不会留下无终态 reservation。未知异常统一记录为 `unknown_task_exception`。
2. 在 `backend/src/accounting/store.cpp` 的 `insertLedgerInTx()` 和 `backend/src/accounting/pricing.cpp` 增加 int64 饱和加法。禁止 balance、`balance_after_micros`、分项费用和总费用溢出为负数。
3. 在 `AccountingStore::adjust()` 中校验幂等键已有流水的 `userId`。跨用户复用同一 key 返回 409，现有用户的重复请求继续返回原流水。
4. 为以上行为在 `backend/tests/core_tests.cpp` 增加边界测试，覆盖 `INT64_MAX` 附近金额、跨用户幂等键和未知 worker 异常日志路径。

### 4. 降低模型发现锁竞争

1. 在 `backend/src/execution/executor.cpp` 的模型发现缓存实现中，锁内只检查缓存和注册 in-flight 状态。网络请求移到锁外，使用共享 future 或等价 single-flight 结果让同一 provider 的并发请求共享一次发现。
2. 网络失败时清理 in-flight 状态并允许下一请求重新发现。成功和失败都必须唤醒等待者，不能持有 mutex 跨越网络请求。
3. 增加并发测试，验证同一 provider 并发触发一次网络调用，失败后第二轮可以重新发现。

### 5. 修复当前管理界面和 SPA 直达契约

1. 在 `backend/src/control/static_routes.cpp` 的 `spaPaths` 增加 `/provider-monitor`。增加 `/plugin/{1}` 或等价动态 handler，让 `/plugin/<id>` 刷新时返回 SPA index，同时保留 `/plugins/<id>/...` 资源路由。
2. 修改 `redirectToDashboard()` 接收原始 request，重定向旧 `/admin/invite` 时保留 query string，至少保留 `token`。旧邀请链接必须最终到达 `/invite?token=...`。
3. 在 `frontend/src/views/ProviderMonitorView.vue` 分离任务入队结果与账户刷新结果。POST 成功后固定显示入队成功，刷新失败只显示数据刷新错误。保存 `task_id`，复用现有 plugin task API 轮询到终态，组件卸载时停止轮询。
4. 在 `frontend/src/views/ProvidersView.vue` 与 `frontend/src/lib/jsonForms.ts` 保留未修改、清除和设置新值三种凭据状态。清除字段序列化为 `null`，后端已有 `buildProviderKeyTaskConfigImpl()` 删除语义继续复用。
5. 在 `frontend/src/api.ts` 增加可选 `AbortSignal` 和默认 timeout。`frontend/src/App.vue` 的 auth bootstrap 只将 401/403 视为未登录，网络错误和 5xx 显示可重试状态。plugin frontends 加载失败不得阻塞 `store.ready`。
6. 添加 `frontend/src/store.test.ts`、`frontend/src/api.test.ts` 或等价测试文件，覆盖路由名、plugin path、query 保留对应的前端行为。新增页面级测试覆盖 provider monitor 入队成功后刷新失败的提示语义。

### 6. 收敛管理 API DTO 和文档契约

1. 在 `frontend/src/types/api.ts` 增加边界 normalize 函数，把 `ProviderAccount` 和 `DashboardProviderKey` 的旧字段别名归一化为单一 canonical DTO。页面组件只访问 canonical 字段，兼容字段只存在于 API decode 层。
2. 修改 `frontend/src/views/DashboardView.vue`，删除已经迁移到 provider monitor 的 provider key 计算和展示依赖。修改 `backend/src/control/admin_routes.cpp` 的 dashboard overview，使 provider key 详情可按 `include_provider_keys` 关闭。provider monitor 明确请求该字段。
3. 对照 `backend/src/control/admin_routes.cpp` 实际 handler 修正 `docs/features/admin-api.md` 的 method、response envelope 和路径。重点修正 sessions、quota、plugin-frontends 和 SPA 路径。
4. 在前端 API 测试中固定 `{frontends: [...]}` 等 envelope 契约，并在后端 core tests 或独立契约测试中固定关键状态码和方法。

### 7. 收紧配置和迁移输入校验

1. 在 `backend/src/core/config.cpp` 和 `backend/src/core/util.cpp` 为已知配置字段增加严格类型解码。字段存在但类型错误时抛 `ConfigError`，保留缺省字段使用默认值的行为。
2. 对 `plugins.allow` 在字段存在且非数组时抛 `ConfigError`。将 `plugin_call_max_timeout_ms`、`max_sockets_per_plugin` 等已支持字段加入 unknown-key 白名单，并让 parser、unknown-key 检查和 `toJson()` 使用同一字段定义。
3. 在 `scripts/gen_migrations.py` 拒绝不符合命名规则的 SQL、重复版本和无效版本。修改 `backend/src/persistence/migrations.cpp`，外部迁移目录出现缺失、重复或未知版本时启动失败，不得静默替换完整内嵌迁移集。
4. 在 `backend/tests/core_tests.cpp` 增加错误配置、坏迁移文件、重复迁移版本和外部迁移不完整的测试。

### 8. 建立可信发布门禁

1. 在 `.github/workflows/sanitizers.yml` 增加前端 `npm ci`、`npm run typecheck`、`npm test` 和 `npm run build`，再构建后端。默认嵌入前端时，缺少 `frontend/dist/index.html` 应在 configure 或 build 阶段失败。
2. 修改 `CMakeLists.txt`，缺少 plugin SDK 必需文件时配置阶段 `FATAL_ERROR`。将 `abi_header_test` 接入 `backend_tests` 或注册为独立 CTest，并让 CI 显式构建它。
3. 修改 `manage.ps1 publish`，先生成 staging，再使用 staging executable 和 staging working directory 运行 CTest/e2e smoke。最终 zip 解压到干净目录后再次启动并请求 `/dashboard`、`/api/auth/me` 和一个受保护 API。
4. 发布 DLL 采用明确白名单或依赖闭包收集，避免把测试插件复制到发布包，也避免遗漏原生插件依赖。增加 Windows x64/MSVC GitHub job，覆盖 build、CTest、e2e、解压后启动和 DLL 依赖检查。
5. 让 `manage.ps1` 与 CMake 的 `MR_CCACHE=OFF` 语义一致。缺少 sccache 时允许无缓存构建，除非用户明确要求缓存门禁。

### 9. 整理受信任插件 ABI/API 契约

1. 不恢复 capability 或网络隔离。保留现有插件信任模型，并把 `ExtensionCapabilitySet` 的作用限制为兼容性和观测字段，避免文档继续声称它提供安全边界。
2. 在 `plugin-sdk/include/mr/gw_plugin.h` 和 `plugin-sdk/include/mr/gw_plugin_ext.h` 增加字段级 `struct_size` 检查宏。实现侧按 `offsetof(field)+sizeof(field)` 检查新增字段，不再以完整 `sizeof(T)` 作为唯一兼容条件。
3. 对 `gw_host_api_v2` 做接口完整性清理。当前未实现的函数在头文件和运行时都标记为同一 extension revision 的 unsupported，`nativeV2KvGet()` 等占位实现不得伪装成可用 API。不要在本阶段扩展新的 host API 能力。
4. 在 `backend/src/plugins/manager.cpp` 修改 native `plugin_call`，调用插件时不持有 `PluginManager::mutex`，并对同步调用记录耗时和失败。保留受信任插件的同步模型，不引入沙箱。
5. 在 `plugin-sdk/tests/abi_header_test.c` 和 `backend/tests/core_tests.cpp` 增加字段截断、旧 struct_size、空函数指针和 buffer 长度契约测试。

## Critical files & anchors

- `backend/src/execution/executor.cpp`，`GatewayExecutor::execute()` 的 finalize、attempt、retry、非流式读取和成功提交路径。
- `backend/src/accounting/store.cpp`，`AccountingStore::settle()`、`recoverPendingRequests()`、`insertLedgerInTx()` 和 `adjust()`。
- `backend/src/transport/upstream.cpp`，`openHttp()`、TLS deadline、`upgradeWebSocket()` 和 cancel/read 操作。
- `backend/src/control/static_routes.cpp`，SPA fallback、旧 `/admin/*` redirect 和动态 plugin path。
- `manage.ps1`、`.github/workflows/sanitizers.yml`、`CMakeLists.txt`，前端构建、测试目标和最终包验证。

## Verification

1. 在仓库根目录执行 `npm --prefix frontend run typecheck`、`npm --prefix frontend test`、`npm --prefix frontend run build`。新增测试必须通过并覆盖 provider monitor 刷新失败、邀请 query 保留、plugin path 识别和凭据清除序列化。
2. 使用 Windows x64/MSVC 构建后执行 `ctest --test-dir build --output-on-failure`。新增后端测试必须覆盖 settlement recovery、attempt finalizer、deadline cancellation、wallet idempotency、migration validation、ABI buffer contract。
3. 运行 `node scripts\e2e_test.mjs`，确认请求失败、取消、重试、结算和流式事件顺序保持既有协议契约。
4. 启动最终 staging 目录中的 `matrixrouter.exe`，验证以下输入和结果。
   - `GET /provider-monitor` 返回前端 index，而不是 404
   - `GET /plugin/telegram` 返回前端 index，而不是 404
   - `GET /admin/invite?token=test-token` 重定向后仍包含 `token=test-token`
   - provider task POST 成功后刷新失败只显示刷新错误，不显示入队失败
   - provider key 清除字段以 `null` 发送并在重新读取后不再出现在 configured credentials
   - gateway 结算故障时 request 进入可恢复状态，maintenance recovery 重试后只产生一组 ledger/billing 记录
5. 解压最终 zip 到干净目录，从该目录启动程序并重复最小 health、dashboard 和受保护 API 检查。确认 staging 不包含测试 DLL，所有 exe/plugin 依赖可加载。

## Assumptions & contingencies

- 插件继续与主程序同等级信任，不恢复 capability、网络 allowlist 或私有地址隔离。若现有文档仍把这些字段描述为安全边界，只改描述和观测语义，不改变运行时信任模型。
- 结算正确性优先于在数据库不可用时立即返回上游成功响应。若结算无法持久化，HTTP 请求进入可恢复错误流程，流式请求结束时保留 settlement failure 记录并由后台恢复，不伪造已结算状态。
- 现有 `backend/tests/core_tests.cpp` 继续作为后端行为测试入口，新增测试函数在匿名命名空间定义并在 `main()` 注册。若某个 transport 场景无法可靠使用真实网络，则使用现有 fake/mock 传输边界，不扩大到全套端到端测试。
- 前端仍使用现有 Vue 3、Vitest、`api.ts` 和 `store.ts` 约定。若页面测试需要组件挂载，复用现有 Vitest/jsdom 配置，不引入第二套测试 runner。
