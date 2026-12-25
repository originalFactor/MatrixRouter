# 管理后台（Web UI）

管理后台是内嵌在网关二进制中的 Vue 3 + Vite SPA，入口为 `http://127.0.0.1:8080/dashboard`。`http://127.0.0.1:8080/` 为公开首页，`/admin`、`/admin/` 会重定向到管理后台。源码在 `frontend/src/`。

## 1. 页面与路由

通过 `store.ts` 的 pathname 路由（无 Vue Router/Pinia）、`App.vue` 的 `VIEWS` 与 `NAV_ITEMS` 管理；新增路由须同步 `backend/src/control/static_routes.cpp` 的 `spaPaths`。

| 路径 | 页面 | 功能 |
|---|---|---|
| `/` | 首页 | 未登录时展示产品介绍、网关端点与登录入口 |
| `/dashboard` | 仪表盘 | 24 小时流量/令牌/收支图表，用户与管理员均可访问 |
| `/login` | 登录 | 管理员/用户登录 |
| `/invite` | 接受邀请 | 通过邀请 token 设置密码 |
| `/account` | 我的账户 | 钱包余额、账本、账单、用量、我的 API key、请求、会话 |
| `/users` | 用户与钱包 | 创建用户/邀请、充值/扣减、配额、API key、会话管理 |
| `/providers` | 供应商与密钥 | 模板公共配置（请求头/能力/模型映射/超时/重试/压缩）、供应商（有序模板、`base_urls`、协议、模型、任务配置、层级覆盖）与密钥池（录入、状态、按密钥协议/模型/地址/鉴权覆盖与协议级故障展示） |
| `/routing` | 路由策略 | 策略列表与编辑（作用域/模型/策略/尝试次数/路由约束配置） |
| `/pricing` | 计费定价 | 价格版本（模型模式/生效 CRON/单价，每页 20 条分页；单价按普通小数 USD/百万 token 显示与录入，存储仍为整数微单位） |
| `/requests` | 请求记录 | 请求与 attempt 详情、状态、错误 |
| `/sessions` | 会话管理 | 全局会话查看/删除 |
| `/plugins` | 插件 | 插件列表（原生/QuickJS）、钩子、熔断、重载/卸载/重置熔断、插件任务列表与取消 |
| `/plugin/<id>` | 插件前端 | 以 iframe（sandbox + CSP）托管插件 `index.html`，侧边栏入口由 `/api/plugin-frontends` 动态加载 |
| `/audit` | 审计与统计 | 24 小时汇总图表（96 个 15 分钟桶，每 30 秒轮询）、审计日志、配置版本 |
| `/settings` | 系统设置 | SMTP、开放注册、自动压缩与「已学习不可用」能力标记列表（provider/脱敏密钥前缀/model/protocol/feature/标记与到期时间/清除按钮） |
| `/playground` | Playground | 在线试调 `/v1/*` 接口 |

侧边栏菜单分为「用户」（仪表盘、我的账户）与「管理」（用户与钱包、供应商与密钥、模板、路由策略、计费定价、请求记录、会话、插件、审计与配置）两个部分；实际菜单以运行时构建为准（`frontend/src/store.ts` 的 `NAV_ITEMS`、`NAV_GROUPS` 与 `App.vue` 的 `VIEWS`）。

## 2. 数据与刷新

- 所有请求通过 `frontend/src/api.ts` 的 `api()`（同源 credentials、JSON、`ApiError`）。
- 统计图表数据来自 `GET /api/stats/summary` 与 `/stats/timeseries`，时间戳 UTC，UI 按浏览器本地时区展示；前端每 30 秒轮询。
- 视图在 `onUnmounted` 中清理定时器。

## 3. 结构化配置表单

后台不再使用裸 JSON textarea 编辑供应商/模板/路由配置，统一使用 `frontend/src/components/` 下的类型化组件（纯前端改造，不改变后端 API 收发的 JSON 形状）：

- `KeyValueEditor`：键值对行编辑，支持 string/number/boolean 类型切换与纯字符串模式（请求头、模型映射），检测重复键与非法格式并在行内标红。
- `TagListEditor`：字符串标签列表，回车/逗号添加、粘贴多行自动拆分去重、逐项校验；用于模型列表、`base_urls`（逐条 URL 校验）、`crons`（关闭逗号拆分以保留 cron 表达式内的逗号）与邮箱域名列表。
- `ModelListEditor`：在字符串模型条目基础上支持 `{name/id/..., upstream/...}` 映射对象条目，未识别的对象字段与其他数组元素形状按原位置原样保留。
- 字段级子表单：`CapabilitiesFields`（仅 `models` 白名单与参考性 `max_context_tokens`，旧功能开关不显示、不写出，旧键读取时忽略）、`TimeoutsFields`、`RetryFields`、`CompactionFields`、`LayerConfigFields`、`TaskConfigFields`、`RoutingConfigFields`；空值表示继承上一层（全局 < 模板 < 供应商 < 密钥）。
- 语义逻辑与校验集中在 `frontend/src/lib/jsonForms.ts`：对象字段加载时把表单不认识的键保存在 `unknown` 中，保存时以未知键打底、表单字段覆盖同名键合并回去；数组中的未知元素位置同样保留。
- 每个原 JSON 区块均带折叠的「高级 JSON」开关（`AdvancedJsonField`）：默认表单模式；切到 JSON 时展示当前表单序列化结果，改完切回表单会解析回填，解析失败则停留在 JSON 模式标红并阻止保存（提交时也会重新校验 JSON 模式内容）。

## 4. 构建与嵌入

- `npm run build`（Vite 6，`base=/`，输出 `frontend/dist`，目标 `es2020`）。
- CMake 配置阶段运行 `scripts/gen_frontend.py` 把 `frontend/dist` 嵌入二进制；所以前端改动后需重新执行 `manage.ps1 build`（或去掉 `-SkipFrontend`）。
- `frontend/dist/**` 与 `build/generated/*.cpp` 为生成产物，不要手改。

## 5. 约定

- Vue 3 SFC + `<script setup lang="ts">` Composition API + TypeScript，shadcn-vue（reka-ui）+ Tailwind CSS v4，无 ESLint/Prettier。
- 共享状态是 `frontend/src/store.ts` 的模块级 `reactive(...)`；HTTP 统一走 `api.ts`。
- 文案必须同时补充 `src/locales/en.ts` 与 `src/locales/zh-CN.ts`，组件内通过 `t()` 读取。
- 无 `VITE_*` 环境变量。

## 6. 验证

- `npm run typecheck`（`vue-tsc --noEmit`）与 `npm run build`。
- `npm run test`（Vitest + `@vue/test-utils` + jsdom，配置在 `frontend/vitest.config.ts`）覆盖 `KeyValueEditor`、`TagListEditor`、`ModelListEditor`、`AdvancedJsonField` 及 `src/lib/jsonForms.ts` 的往返无损/校验逻辑。
- 手工验证通过 `/dashboard` 登录后操作各页面（或 `npm run dev` 代理到 `127.0.0.1:8080`）：模板（模型白名单/请求头/映射）、供应商（模型列表/task_config/层级配置）、密钥（模型列表）、路由策略的保存与刷新回显，以及系统设置中的能力标记列表与清除。
