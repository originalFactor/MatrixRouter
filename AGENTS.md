# MatrixRouter 仓库指南

MatrixRouter 是单实例、单节点的 AI API 网关，使用 SQLite 持久化数据。后端采用 C++20，提供协议转换、路由与重试、加密密钥池、预付费钱包、会话压缩和插件系统。Vue 3 管理控制台随可执行文件发布，入口为 `/dashboard`。

- 文档使用简体中文，代码注释使用英文。涉及安装、用法或用户可见行为时，同步更新 `README.md` 和英文版 `README-en.md`。
- 构建、测试和发布以 Windows x64、MSVC 和 PowerShell 为准。源码中的 POSIX 分支只覆盖部分场景。
- 核对现行行为时优先查源码、清单和测试。功能说明见 `docs/features/`，操作步骤见 `docs/tutorials/`。`docs/spec.md` 和 `docs/plan.md` 保留早期设计和规划。

## 开发命令

在仓库根目录运行以下命令。准备 MSVC Build Tools x64、Ninja、CMake ≥ 3.21、Python 3、vcpkg 和 Node.js/npm。`manage.ps1` 检查 Node.js 主版本 ≥ 20。运行前端测试还需满足 `frontend/package-lock.json` 中 Vitest 和 jsdom 的版本要求，当前两者的交集为 `^22.22.2 || ^24.15.0 || >=26.0.0`。

| 任务 | PowerShell 命令 | 说明 |
| --- | --- | --- |
| 初始化 | `powershell -ExecutionPolicy Bypass -File .\manage.ps1 setup` | 检查工具链，安装 vcpkg 和前端依赖 |
| 完整构建 | `powershell -ExecutionPolicy Bypass -File .\manage.ps1 build` | 先构建前端，再构建后端。仅改后端时可加 `-SkipFrontend` 复用已有前端产物 |
| 构建并启动 | `powershell -ExecutionPolicy Bypass -File .\manage.ps1 dev` | 默认依次查找 `config.json`、`config.example.json`，支持 `-Config`、`-AdminPassword`、`-SkipFrontend` |
| 直接启动 | `.\build\matrixrouter.exe --config config.example.json` | 也支持 `--config=<path>`、位置参数或 `MR_CONFIG`。直接启动时需显式指定配置文件才会读取该文件 |
| 前端开发 | `npm --prefix frontend run dev` | Vite 端口为 5173，将 `/api`、`/v1`、`/internal` 代理到 `127.0.0.1:8080` |
| 类型检查 | `npm --prefix frontend run typecheck` | 运行 `vue-tsc --noEmit` |
| 前端测试 | `npm --prefix frontend test` | 运行 Vitest 和 jsdom |
| 后端测试 | `ctest --test-dir build --output-on-failure` | 运行 `backend_core` |
| 端到端测试 | `node scripts\e2e_test.mjs` | 依赖已构建的网关和示例插件 DLL |
| 发布 | `powershell -ExecutionPolicy Bypass -File .\manage.ps1 publish -Version 0.1.0` | 构建、运行 CTest 和端到端测试，打包到 `dist/`。可用 `-SkipTests` 跳过这两项测试 |

首次直接启动前，通过 `admin.bootstrap_password_env` 指定的环境变量设置管理员密码，默认变量为 `MATRIXROUTER_ADMIN_PASSWORD`。仅在用户表为空且密码已设置时创建首个管理员。默认监听 `127.0.0.1:8080`，数据库为 `data/matrixrouter.db`，主密钥文件为 `data/master.key`。

### 依赖和生成文件

- `vcpkg.json` 固定基线，直接声明 Drogon、OpenSSL、SQLite、Boost.Beast 和启用 OpenSSL 的 curl。CMake 还查找 Boost.Asio 和 JsonCpp。依赖目录为 `vcpkg_installed/x64-windows`。quickjs-ng 优先使用 `third_party/quickjs-ng`，缺失时由 CMake FetchContent 获取。
- 前端以 `frontend/package-lock.json` 为准，手动安装用 `npm --prefix frontend ci`。Vite 构建和发布脚本均需另行运行类型检查与前端测试。
- CMake 通过 `CONFIGURE_DEPENDS` 跟踪 `backend/src/**/*.cpp`、前端产物和迁移文件。`main.cpp` 单独编译。新增后端测试源文件时，在 `CMakeLists.txt` 的 `backend_tests` 目标中显式添加。
- 构建阶段由 `scripts/gen_frontend.py` 和 `scripts/gen_migrations.py` 生成嵌入资源。缺少 `frontend/dist` 时会嵌入空资源集，管理界面无法使用。修改前端或迁移后运行完整构建。
- 禁止手改 `build/`、`dist/`、`frontend/dist/` 下的产物，尤其是 `build/generated/frontend_embedded.cpp` 和 `build/generated/migrations_embedded.cpp`。本地配置、密钥、数据库和依赖目录应留在工作区。

## 后端请求链路

下列实现路径相对于 `backend/src/`。公共头文件位于 `backend/include/matrixrouter/<domain>/`，私有头文件与实现放在一起。

1. `main.cpp` 和 `app/app_state.{h,cpp}` 加载配置、打开数据库并迁移、加载主密钥、构造各存储、初始化管理员和插件、创建工作池与执行器。启动时调用 `recoverOnStartup` 处理未结算请求，随后注册路由并启动后台任务。
2. `ingress/gateway_routes.cpp` 注册 `GET /v1/models` 和三个 POST 入口 `/v1/chat/completions`、`/v1/responses`、`/v1/messages`。HTTP 流式响应使用 SSE。`ingress/ws_controller.cpp` 在 `GET /v1/responses` 上处理 WebSocket 升级。两种入口都把执行任务提交给 `WorkerPool`。
3. `execution/executor.cpp` 的 `GatewayExecutor::execute` 完成鉴权、协议解析、限流、会话查询和定价。在同一事务中预留钱包余额、创建请求记录并按需创建会话。
4. `onRequest` 之后由 `Router::selectCandidates` 生成候选，执行器按需压缩上下文，在选择上游时调用 `onUpstreamSelect`。结合 `protocol/{ir,normalized,protocol,stream,sse}.cpp` 查看协议转换，结合 `transport/upstream.cpp` 查看基于 Boost.Beast/Asio 的 HTTP、TLS 和 WebSocket 传输。
5. `AccountingStore::settle` 按请求幂等结算，释放预留并记录扣款、用量和账单。会话提交使用 SQLite SAVEPOINT 隔离，写入会话失败时仍须保留账务结果。
6. `control/admin_routes.cpp` 处理管理 API、身份与权限校验和审计。`control/static_routes.cpp` 提供内嵌页面。注册和验证码逻辑见 `identity/`，邮件投递见 `mail/`，SMTP 使用 libcurl。

### 路由、降级与会话

- `provider/config.cpp` 按全局、按选中顺序排列的模板、供应商账户、密钥逐层合并配置。对象递归合并，数组和标量整体替换。先解析供应商模型映射，再按非空供应商列表、非空密钥列表、上游自动发现结果的顺序确定生效模型列表。
- `routing/router.cpp` 保留模型、协议、密钥健康与冷却等约束。不要根据模板能力声明预先拒绝流式、工具等请求。协议层仍需校验输入和目标协议的表达能力，禁止静默丢弃语义字段。
- 在 `routing/upstream_errors.cpp` 查看上游错误分类，在执行器中核对具体重试条件。遵守请求体发送状态、尝试次数和取消条件。**主请求收到上游 2xx 或 WebSocket 升级成功即提交，此后禁止切换供应商或重试。**
- 提交前，允许时可从 WebSocket 回退到 HTTP/SSE。上游明确拒绝流式时，可改用非流式 HTTP，再通过 `irResponseToEvents` 合成下游事件。每个请求同类自适应降级最多重试一次。保留工具调用、用量和协议结束事件。429 按限流与冷却处理，禁止据此学习能力标记。
- `routing/capability_markers.cpp` 按账户、密钥、上游模型、协议和功能维护 `streaming`、`websocket`、`native_compaction` 标记。配置指纹变化时使旧标记失效，到期后通过探测窗口限制并发探测，成功后清除标记。有效期由 `gateway.capability_marker_ttl_seconds` 控制。管理入口见 `/api/capability-markers` 和 `SettingsView.vue`。
- 会话持久化与压缩策略见 `session/{store,compaction}.cpp`。调整自动压缩时同时检查缓存命中、原生压缩降级、失败放行和最终提交的上下文。手动压缩入口为 `GatewayExecutor::compactSessionManually`。

### 并发、持久化与编码约定

- 阻塞式网关执行和上游请求放在工作线程。Drogon/Trantor IO 线程通过 `queueInLoop` 或定时器排空 `BoundedStreamQueue`。保留字节数和块数上限、客户端断连检查、取消以及连接、请求、首 token 和空闲超时。
- SQLite 单连接由递归互斥锁保护，事务使用 `BEGIN IMMEDIATE`。禁止嵌套 `Transaction`，仅在活动事务内调用 `...InTx`。使用参数化 SQL。钱包流水只追加，金额以整数微单位存储，费率以每百万 token 的微单位表示。
- 在 `migrations/` 中按已有最大序号递增添加 `NNNN_name.sql`，禁止修改已应用的迁移。SQL 中禁止出现原始字符串结束符 `)MRMIG"`。
- C++ 使用两个空格缩进和 `#pragma once`。类型用 PascalCase，函数及局部变量用 camelCase，成员变量以 `_` 结尾，常量以 `k` 开头。JSON、配置和数据库键用 snake_case。时间戳使用 UTC ISO-8601 毫秒格式，ID 用 UUIDv4，追踪 ID 用 32 位十六进制字符串。
- 内置协议配置选项规范化为 `chat`、`responses`、`messages`，对应协议名为 `openai_chat`、`openai_responses`、`anthropic_messages`。保留插件注册的协议 ID。
- 通过 `AppState` 管理服务生命周期。业务错误使用 `ApiError(status, code, message, details)`，处理器通过 `errorResponse` 返回。意外异常返回通用 500。配置、加密和数据库错误分别使用 `ConfigError`、`CryptoError`、`SqliteError`。
- `Config::load` 读取指定的 JSON 后应用 `MR_LISTEN`、`MR_PORT`、`MR_THREADS`、`MR_DB`。供应商密钥用 AES-256-GCM 加密，网关 API 密钥仅保存哈希。写日志前脱敏并清理不可信输入。

## 插件

- 默认关闭插件。原生插件在进程内运行，能力授权不提供安全沙箱，禁止热卸载。检查 `plugin-sdk/include/mr/gw_plugin.h` 和 `gw_plugin_ext.h`，保持 C ABI v1 既有布局和签名，扩展只允许追加。同步钩子可能被并发调用，借用指针仅在当前调用内有效。禁止 STL 对象、异常或 RTTI 跨越 ABI，返回 `GW_*` 状态码。
- `backend/src/plugins/` 下的 `loader.cpp`、`manager.cpp` 和 `extension.cpp` 负责加载与授权。核对允许列表、摘要、配置模式和授权子集，调用时用 `capabilityAllowsPhase` 检查阶段权限。策略钩子失败时拒绝请求，观察钩子遵守插件 `fail_policy` 或全局 `observation_fail_policy`。
- QuickJS 插件使用含 `manifest.json` 的目录或 ZIP 包，校验规范化摘要、路径、条目限制和 CRC。示例见 `plugins/examples/`。插件路由和 iframe 资源由 `backend/src/ingress/plugin_routes.cpp` 提供。
- `quickjs/runtime.cpp` 为每个插件维护独立的 `JSRuntime`、`JSContext` 和 `PluginJsWorker`。仅在所属工作线程执行 JS。异步任务按值捕获参数并持有共享状态，同步保护结果，取消并跳过超时任务。`scheduler.cpp` 负责后台插件任务调度。
- 宿主提供 `matrixrouter` 模块，禁用 `std` 和 `os`。出站 `fetch` 遵守管理员的 `net_allowlist`，清单只能收窄范围，访问私有地址需管理员授予 `allow_private`。密钥和任务凭证使用宿主签发的不透明令牌，仅在 `fetch` 内解析。

## 前端

- `frontend/src/` 使用 Vue 3 Composition API、`<script setup lang="ts">` 和严格模式 TypeScript。复用 `components/ui/` 中的 Reka UI 组件、Tailwind CSS 4 样式和现有表单编辑器。Vite 的 `@` 指向 `frontend/src`，`@assets` 指向仓库根目录的 `assets/`。
- `store.ts` 维护模块级响应式状态、`routeName`、`navigate` 和 `NAV_ITEMS`。新增控制台页面时同步更新 `App.vue` 的 `VIEW_LOADERS`、导航权限和后端 `static_routes.cpp` 的 `spaPaths`，验证直接访问和刷新。后端独立校验访问权限。
- 通过 `api.ts` 的 `api<T>()` 发起同源 JSON 请求，处理 `ApiError`。共享接口类型见 `types/api.ts`。配置表单复用 `lib/jsonForms.ts`，保留已有配置的往返转换语义。页面卸载时清理定时器和监听器。
- 界面文案使用 `i18n.ts`，同步维护 `locales/zh-CN.ts` 和 `locales/en.ts` 的键与插值参数。

## 变更与验证

- **后端** 完成构建后运行 CTest。在 `backend/tests/core_tests.cpp` 的匿名命名空间中添加 `testXxx()`，在 `main()` 注册。复用内存 SQLite `Fixture` 及 `CHECK`、`CHECK_EQ`、`CHECK_API_ERROR`。邮件测试可复用 `backend/tests/mock_smtp.h`。
- **网关与插件** 修改入口、路由、流式、计费、会话或插件行为后运行完整端到端测试。`scripts/e2e_test.mjs` 启动模拟上游和网关，使用 `build/` 下的 `matrixrouter.exe`、`gw_example_c.dll` 和 `gw_example_cpp.dll`，产物位于 `build/e2e/`。边界行为变化需补充确定性断言，覆盖受影响的计费、事件顺序、重试次数和标记状态。
- **原生 ABI** 同步检查 SDK 头文件和 `plugin-sdk/tests/abi_header_test.c`。`abi_header_test` 是仅编译目标。后端测试还会加载示例插件和 `gw_test_bad_header` 测试插件。
- **前端** 运行类型检查、Vitest 和完整构建，再连接运行中的网关验证管理界面与 API。`frontend/vitest.config.ts` 匹配 `src/**/*.test.ts`，表单与组件测试可参考 `lib/jsonForms.test.ts`、`components/editors.test.ts`。
- **配置与文档** 配置项或默认值变化时同步更新 `config.example.json`、`backend/include/matrixrouter/core/config.h`、`backend/src/core/config.cpp` 和 `docs/deployment.md`。协议或状态机变化时更新 `docs/protocol-matrix.md`、`docs/state-machine.md`、相关功能说明和测试。已冻结的设计变更记录在 `docs/decisions.md`。
