<- 管理后台的 **Plugins** 页面支持上传 QuickJS ZIP（包含 `manifest.json` 和 `index.js`）或原生插件 DLL，安装记录保存到数据库并在当前进程中立即激活，原生插件也支持后台热卸载。原生插件可用 `plugin-sdk/scripts/package_native.ps1` 生成可上传文件。
a id="readme-top"></a>

[English](README-en.md) | **简体中文**

<!-- 项目徽章 -->
[![License][license-shield]][license-url]
[![C++][cpp-shield]][cpp-url]
[![Node.js][node-shield]][node-url]
[![Platform][platform-shield]][platform-url]

<!-- 项目 Logo -->
<br />
<div align="center">
  <a href="https://github.com/originalFactor/MatrixRouter">
    <img src="assets/logo.svg" alt="MatrixRouter logo" width="120" height="120">
  </a>

  <h3 align="center">MatrixRouter</h3>

  <p align="center">
    单节点、多协议 AI API 网关，支持跨协议转换、预付钱包计费与内嵌管理后台。
    <br />
    <a href="docs/deployment.md"><strong>浏览文档 »</strong></a>
    <br />
    <br />
    <a href="https://github.com/originalFactor/MatrixRouter/issues/new?labels=bug&template=bug-report---.md">报告 Bug</a>
    &middot;
    <a href="https://github.com/originalFactor/MatrixRouter/issues/new?labels=enhancement&template=feature-request---.md">请求新功能</a>
  </p>
</div>

<!-- 目录 -->
<details>
  <summary>目录</summary>
  <ol>
    <li>
      <a href="#about-the-project">关于项目</a>
      <ul>
        <li><a href="#built-with">技术栈</a></li>
      </ul>
    </li>
    <li>
      <a href="#getting-started">快速开始</a>
      <ul>
        <li><a href="#prerequisites">环境要求</a></li>
        <li><a href="#installation">安装</a></li>
        <li><a href="#prebuilt-release">预编译发布包</a></li>
      </ul>
    </li>
    <li><a href="#usage">使用</a></li>
    <li><a href="#testing">测试</a></li>
    <li><a href="#repository-layout">仓库结构</a></li>
    <li><a href="#documentation">文档</a></li>
    <li><a href="#roadmap">路线图</a></li>
    <li><a href="#contributing">参与贡献</a></li>
    <li><a href="#license">许可证</a></li>
    <li><a href="#contact">联系方式</a></li>
    <li><a href="#acknowledgments">致谢</a></li>
  </ol>
</details>

<!-- 关于项目 -->
<a id="about-the-project"></a>

## 关于项目

> **项目状态：暂时暂停（Suspend for personal reasons）**。由于个人原因，本项目当前暂时停止维护与开发，恢复时间另行通知。

MatrixRouter 是一个单节点、单实例 AI API 网关（优先支持 Windows x64/MSVC，使用 SQLite 持久化），在同一入口提供 OpenAI Chat Completions、OpenAI Responses 和 Anthropic Messages，支持 SSE，并在 `/v1/responses` 上提供 Responses WebSocket。

主要特性：

- **跨协议转换** — 以 Responses item 模型为骨架的统一 IR（定义见 `backend/include/matrixrouter/protocol/ir.h`）；入口支持 Chat Completions（非流式/SSE）、Responses（非流式/SSE/WebSocket）、Anthropic Messages（非流式/SSE），出口支持 Chat（SSE）、Responses（SSE/WebSocket）、Anthropic（SSE）；对不支持的语义字段显式拒绝，请求默认透传、不再按能力开关预判门控。
- **流式与自适应降级** — Chat/Responses/Anthropic SSE 与 Responses WebSocket（`/v1/responses`，多 `stream_id` lane）；出口默认流式调用上游，非流式入口由 IR 事件聚合后一次性序列化。上游拒绝 `stream=true` 时同候选自动改非流式重试一次并合成合法 SSE（含 usage/finish 与工具调用分片）；WS 升级被拒回退 HTTP/SSE；原生压缩 trigger 被拒降级到 `/responses/compact` → 摘要 → pack。学习标记（`provider+key+model+protocol+feature`，SQLite，默认 24h TTL，到期单次探测续期，配置指纹变化失效）可在后台「已学习不可用」查看/清除；有界队列、字节/分块上限以及基于客户端存活的取消机制。
- **预付钱包计费** — 整数微单位金额、只追加账本和幂等的终态结算。
- **持久会话与自动压缩** — 超过 `max_items` 后按 `target_ratio` 选择历史前缀，`max_ratio` 可选设置强制压缩阈值。原生压缩、当前供应商的 `/responses/compact` 和摘要共用 `timeout_ms`。摘要与本地打包保留完整文本。`max_requests` 可独立轮换上游会话 ID，客户端继续使用原会话。支持持久化缓存与手动压缩，会话提交使用 SQLite SAVEPOINT 隔离。
- **供应商密钥池** — 供应商统一配置地址、权重与模型映射。非空模型列表覆盖全池，否则使用各密钥的列表，空列表自动从上游获取。密钥独立配置协议与认证，使用 AES-256-GCM 加密。路由优先选择高权重供应商，支持健康追踪、冷却、协议故障隔离和提交前有界重试。
- **模型目录与自定义路由** — 可分别展示 `provider/model` 供应商模型和 `model` 自动聚合模型。自定义 ID 可指向一个或多个供应商模型或自动聚合模型，候选结合供应商优先级、会话粘性、健康状态和权重选择。
- **QuickJS 插件** — 内嵌 quickjs-ng 插件运行时，提供通用签到示例 `plugins/examples/checkin-demo`、从 magpie-autocompact 提取的预设适配器 `plugins/builtin/magpie-presets` 和 Telegram MTProto 插件 `plugins/telegram`。`plugins/builtin/` 在插件启用时默认加载，manifest 可声明版本依赖，依赖未满足的插件会跳过加载。插件 fetch 使用 `libcurl-impersonate` 的 Chrome 指纹执行出站 HTTP 请求。Node sidecar 进程已删除。在供应商账户中为签到和余额查询分别选择插件，按插件注册的表单填写 preset 和凭据。需要 Telegram 的签到 preset 在 API key 设置中选择账号，Telegram 的 TCP 连接会执行管理员网络白名单和私网策略。详见[签到与余额插件教程](docs/tutorials/08-quickjs-plugin.md)和 [`plugins/telegram/README.md`](plugins/telegram/README.md)。
- 插件任务表单支持字符串和枚举下拉框，并在每个 provider API key 上保存独立的签到输入。启用签到后，任务按 active key 分别执行。需要 Telegram 的签到 preset 在对应 API key 的签到凭据中选择已登录账号，签到插件负责发送命令、解析回复和兑换，Telegram 插件只提供账号连接与消息 API。session 与 auth key 不进入任务配置或日志。独立插件的构建、API 表和真实账号手动验收清单见 [`plugins/telegram/README.md`](plugins/telegram/README.md)。
- **原生插件** — 进程内 C ABI v1 插件，支持可选 SHA-256 校验与同步钩子。
- **插件间 API** — QuickJS 与原生插件可在双方授予 `plugin_api` 后互相开放 JSON API。QuickJS 调用 `plugin.call(pluginId, method, args)`，原生插件使用 `gw_host_api_v2::plugin_call`，详见 [`docs/features/plugins.md`](docs/features/plugins.md)。
- **SMTP 与邮箱注册** — 基于 curl-impersonate 的异步 SMTP 发件队列、管理员测试邮件与邮箱验证码注册（默认关闭，支持域名白名单、过期与限流）。
- **内嵌管理后台** — 在根路径（`/dashboard`）提供的 Vue 3 SPA，包含 24 小时统计图表和供应商监控页（按供应商、密钥与 15 分钟分桶查看请求、成功率、延迟和最近错误）。桌面端的全局错误提示悬浮在窗口右下角。系统设置、供应商任务和分层配置、模板及路由列表使用手风琴卡片。同组一次可展开一张，再次点击标题可收起。切换卡片会保留当前表单的输入，提交时会展开校验失败的配置项。

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<a id="built-with"></a>

### 技术栈

- [C++20](https://en.cppreference.com/w/cpp/20)
- [CMake](https://cmake.org/)
- [Ninja](https://ninja-build.org/)
- [Drogon](https://github.com/drogonframework/drogon)
- [OpenSSL](https://www.openssl.org/)
- [Boost.Beast](https://www.boost.org/doc/libs/latest/libs/beast/doc/html/index.html)（上游 HTTP/WebSocket）
- [SQLite](https://www.sqlite.org/)
- [JsonCpp](https://github.com/open-source-parsers/jsoncpp)
- [curl-impersonate](https://github.com/lexiforest/curl-impersonate)（插件 fetch 与 SMTP）
- [Vue 3](https://vuejs.org/) + [Vite 6](https://vite.dev/)
- [Node.js](https://nodejs.org/)（e2e 测试）

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 快速开始 -->
<a id="getting-started"></a>

## 快速开始

<a id="prerequisites"></a>

### 环境要求

- Windows x64，安装 MSVC Build Tools
- CMake ≥ 3.21
- Ninja
- Python 3（CMake 配置阶段运行资源/迁移生成脚本时需要）
- Node.js ≥ 20
- `vcpkg_installed/x64-windows` 下的 vcpkg 依赖（`drogon`、`openssl`、`sqlite3`、`boost-beast`、仓库 overlay port 提供的 `curl-impersonate`）
- QuickJS 运行时源代码：仓库以 git submodule 固定 `third_party/quickjs-ng`（v0.18.0，`.gitmodules` 指向 quickjs-ng 上游）。首次检出执行 `git submodule update --init --recursive` 拉取；若该目录缺失，CMake 配置阶段会通过 FetchContent 联网克隆同一版本（需要网络访问），详见 `docs/deployment.md`。

<a id="installation"></a>

### 安装

在仓库根目录使用统一的项目管理脚本：

```powershell
# 1. 安装工作区依赖（vcpkg C++ 包、前端 npm 包）
powershell -ExecutionPolicy Bypass -File .\manage.ps1 setup

# 2. 构建前端与后端并启动网关
powershell -ExecutionPolicy Bypass -File .\manage.ps1 dev

# 3. 构建、测试并打包发布 zip 到 dist/
powershell -ExecutionPolicy Bypass -File .\manage.ps1 publish -Version 0.1.0

# 或仅构建前端与后端，不启动
powershell -ExecutionPolicy Bypass -File .\manage.ps1 build
```

`dev` 在存在 `config.json` 时使用它（否则使用 `config.example.json`），并通过 `-AdminPassword` 或 `MATRIXROUTER_ADMIN_PASSWORD` 初始化管理员账号（都未提供时回退到本地开发密码并打印）。开发后端构建产物位于独立的 `.dev/build/`，不会覆盖常规 `build/`。开发构建使用 MSVC `cl.exe`，检测到 `sccache` 时启用缓存，并使用 MSVC 增量链接。构建关闭前端嵌入，因此 Vite 文件变化不会触发前端资源生成或后端全量重编译。运行期间不会自动监控源码，管理员在 Vite dev mode 的管理仪表盘右上角点击“重建并重启”后才会重建并重启后端。添加 `-SkipFrontend` 可跳过 Vite。`publish` 默认运行 CTest、e2e 和解压后的发布包 smoke 检查。添加 `-SkipTests` 可跳过这些检查。

`config.example.json` 只保留启动所需设置。网关运行参数在首次启动后保存到 SQLite，由管理员在 **系统设置 → 运行参数** 动态修改，详情见 [`docs/deployment.md`](docs/deployment.md)。

<a id="prebuilt-release"></a>

### 预编译发布包

解压 zip，设置 `MATRIXROUTER_ADMIN_PASSWORD`，然后运行：

```powershell
.\matrixrouter.exe --config config.example.json
```

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 使用 -->
<a id="usage"></a>

## 使用

访问 `http://127.0.0.1:8080/` 查看首页，或打开 `http://127.0.0.1:8080/dashboard` 使用 `admin` 登录。
在供应商模板、账号或密钥的层级配置中，可通过 `request_passthrough.headers` 和 `request_passthrough.body` 分别透传客户端额外请求头与协议未建模的顶层请求体字段。请求头透传会排除认证、Cookie、连接管理和网关内部头。

1. 在 **模板** 设置公共请求头、超时、重试与完整的上下文压缩参数。在 **供应商** 填写基础 URL，添加密钥并选择协议与认证方式。模型列表填写上游原名。映射选择「替换」时 `/v1/models` 隐藏上游原名，选择「别名」时同时展示两个名称。
2. 在 **计费定价** 中添加价格版本，并（可选）在 **路由策略** 中配置路由策略。
3. 在 **用户与钱包** 中创建用户并复制邀请链接，为钱包充值。受邀用户激活账户后在 **我的账户** 创建网关 API 密钥；或在 **系统设置** 中配置 SMTP 并开启邮箱验证码自助注册。
4. 调用 `/v1/chat/completions`、`/v1/responses`（含 WebSocket Upgrade）、`/v1/messages`。

配置、主密钥轮换、备份/恢复、插件运维见 [`docs/deployment.md`](docs/deployment.md)。

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 测试 -->
<a id="testing"></a>

## 测试

```powershell
ctest --test-dir build --output-on-failure     # 后端单元/集成测试
node scripts\e2e_test.mjs                      # 实时 e2e：协议、SSE、WS、计费、会话、分层路由、QuickJS/原生插件
```

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 仓库结构 -->
<a id="repository-layout"></a>

## 仓库结构

```text
backend/        C++20 网关（Drogon 入口、传输、协议、路由、计费、会话、插件（含 QuickJS 运行时））
frontend/       Vue 3 + Vite 管理后台（内嵌进网关二进制）
plugin-sdk/     C ABI v1 头文件、C/C++ 示例插件、ABI 编译测试
migrations/     SQLite 模式迁移（构建时内嵌）
manage.ps1      项目管理脚本（setup、build、publish、dev）
scripts/        代码生成、mock 上游与 e2e 测试脚本
docs/           规格、计划、决策、协议矩阵、状态机、传输、性能、部署/运维
```

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 文档 -->
<a id="documentation"></a>

## 文档

- [`docs/features/README.md`](docs/features/README.md) — 功能文档索引（管理 API、网关 API、协议、路由、计费、供应商、会话、插件、安全、后台 UI）
- [`docs/tutorials/README.md`](docs/tutorials/README.md) — 分步教程（从首次启动到供应商、用户、首次请求、流式/WebSocket、路由、会话、插件）
- [`docs/spec.md`](docs/spec.md) — 系统规格与设计基线
- [`docs/plan.md`](docs/plan.md) — 分阶段实施与验收计划
- [`docs/decisions.md`](docs/decisions.md) — 冻结的设计决策
- [`docs/protocol-matrix.md`](docs/protocol-matrix.md) — 跨协议支持矩阵与拒绝规则
- [`docs/state-machine.md`](docs/state-machine.md) — Request/Attempt/计费状态机
- [`docs/transport.md`](docs/transport.md) — 传输适配验证结论（Drogon 入站 + Boost.Beast 上游适配）
- [`docs/performance.md`](docs/performance.md) — 性能目标与压测方法
- [`docs/deployment.md`](docs/deployment.md) — 部署与运维手册

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 路线图 -->
<a id="roadmap"></a>

## 路线图

- 分阶段实施与验收计划见 [`docs/plan.md`](docs/plan.md)。
- 计划中的功能与已知问题见 [open issues](https://github.com/originalFactor/MatrixRouter/issues)。

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 参与贡献 -->
<a id="contributing"></a>

## 参与贡献

1. Fork 本项目。
2. 遵循 [`AGENTS.md`](AGENTS.md) 中的约定（代码风格、迁移、协议/状态更新、前端路由）。
3. 根据改动范围运行 `manage.ps1 build`、`ctest --test-dir build --output-on-failure` 和 `node scripts\e2e_test.mjs` 进行构建与验证。
4. 提交 Pull Request。

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 许可证 -->
<a id="license"></a>

## 许可证

本项目基于 GNU Affero General Public License v3.0 许可。详见 [LICENSE](LICENSE)。

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 联系方式 -->
<a id="contact"></a>

## 联系方式

项目：[https://github.com/originalFactor/MatrixRouter](https://github.com/originalFactor/MatrixRouter)

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- 致谢 -->
<a id="acknowledgments"></a>

## 致谢

- [Best-README-Template](https://github.com/othneildrew/Best-README-Template)
- [Drogon](https://github.com/drogonframework/drogon)
- [OpenSSL](https://www.openssl.org/)
- [SQLite](https://www.sqlite.org/)
- [Vue 3](https://vuejs.org/) / [Vite](https://vite.dev/)
- [Shields.io](https://shields.io/)

<p align="right">(<a href="#readme-top">返回顶部</a>)</p>

<!-- MARKDOWN LINKS & IMAGES -->
[license-shield]: https://img.shields.io/badge/License-AGPL--3.0-blue.svg?style=for-the-badge
[license-url]: LICENSE
[cpp-shield]: https://img.shields.io/badge/C%2B%2B-20-blue.svg?style=for-the-badge
[cpp-url]: https://en.cppreference.com/w/cpp/20
[node-shield]: https://img.shields.io/badge/Node.js-%E2%89%A520-green.svg?style=for-the-badge
[node-url]: https://nodejs.org/
[platform-shield]: https://img.shields.io/badge/Platform-Windows%20x64-lightgrey.svg?style=for-the-badge
[platform-url]: docs/deployment.md
