# 管理后台（Web UI）

管理后台是内嵌在网关二进制中的 Vue 3 + Vite SPA，入口为 `http://127.0.0.1:8080/admin/`。源码在 `frontend/src/`。

## 1. 页面与路由

通过 `store.js` 的 pathname 路由（无 Vue Router/Pinia）、`App.vue` 的 `VIEWS` 与 `NAV_ITEMS` 管理；新增路由须同步 `backend/src/control/static_routes.cpp` 的 `spaPaths`。

| 路径 | 页面 | 功能 |
|---|---|---|
| `/admin/login` | 登录 | 管理员/用户登录 |
| `/admin/invite` | 接受邀请 | 通过邀请 token 设置密码 |
| `/admin/account` | 我的账户 | 钱包余额、账本、账单、用量、我的 API key、请求、会话 |
| `/admin/users` | 用户与钱包 | 创建用户/邀请、充值/扣减、配额、API key、会话管理 |
| `/admin/providers` | 供应商与密钥 | 模板、账户、密钥录入与健康状态 |
| `/admin/routing` | 路由策略 | 策略列表与编辑（作用域/模型/策略/尝试次数） |
| `/admin/pricing` | 计费定价 | 价格版本（客户价/供应商价/生效区间） |
| `/admin/requests` | 请求记录 | 请求与 attempt 详情、状态、错误 |
| `/admin/sessions` | 会话管理 | 全局会话查看/删除 |
| `/admin/plugins` | 插件 | 插件列表（原生/QuickJS）、钩子、熔断、重载/卸载/重置熔断、插件任务列表与取消 |
| `/admin/plugin/<id>` | 插件前端 | 以 iframe（sandbox + CSP）托管插件 `index.html`，侧边栏入口由 `/admin/api/plugin-frontends` 动态加载 |
| `/admin/audit` | 审计与统计 | 24 小时汇总图表（96 个 15 分钟桶，每 30 秒轮询）、审计日志、配置版本 |
| `/admin/playground` | Playground | 在线试调 `/v1/*` 接口 |

实际菜单以运行时构建为准（`frontend/src/App.vue` 的 `NAV_ITEMS` 与 `VIEWS`）。

## 2. 数据与刷新

- 所有请求通过 `frontend/src/api.js` 的 `api()`（同源 credentials、JSON、`ApiError`）。
- 统计图表数据来自 `GET /admin/api/stats/summary` 与 `/stats/timeseries`，时间戳 UTC，UI 按浏览器本地时区展示；前端每 30 秒轮询。
- 视图在 `onUnmounted` 中清理定时器。

## 3. 构建与嵌入

- `npm run build`（Vite 6，`base=/admin/`，输出 `frontend/dist`，目标 `es2020`）。
- CMake 配置阶段运行 `scripts/gen_frontend.py` 把 `frontend/dist` 嵌入二进制；所以前端改动后需重新执行 `manage.ps1 build`（或去掉 `-SkipFrontend`）。
- `frontend/dist/**` 与 `build/generated/*.cpp` 为生成产物，不要手改。

## 4. 约定

- Vue 3 SFC + `<script setup>` Composition API，纯 ESM JavaScript，无 TypeScript、无 ESLint/Prettier/tsconfig。
- 共享状态是 `frontend/src/store.js` 的模块级 `reactive(...)`。
- 无 `VITE_*` 环境变量。

## 5. 验证

前端没有自动化测试框架；构建校验为 `npm run build`，手工验证通过 `/admin/` 登录后操作各页面（或 `npm run dev` 代理到 `127.0.0.1:8080`）。
