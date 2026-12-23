# 安全：主密钥、凭据与访问控制

## 1. 主密钥

- 32 字节随机主密钥，来源优先级：环境变量 `MATRIXROUTER_MASTER_KEY`（base64 或 hex）→ `master_key_file`（默认 `data/master.key`）→ 若均不存在自动生成密钥文件（POSIX 0600 / Windows 当前用户 ACL）。
- 用途：加密供应商密钥（AES-256-GCM 信封）；不用于网关 API key（后者只存 SHA-256）。
- 轮换：`previous_master_keys`（环境变量 `MATRIXROUTER_PREVIOUS_MASTER_KEYS`，逗号分隔）保留旧密钥作为解密回退；新写入使用当前主密钥。完整迁移需重新录入密钥（详见 `docs/deployment.md` 第 5 节）。
- 主密钥不得与数据库备份放在同一可读位置。

## 2. 供应商密钥加密

- 明文仅在创建时提交（`POST /admin/api/provider-accounts/{id}/keys`），API 仅返回短前缀。
- 信封格式：`mr1:<keyid>:<base64(nonce|tag|ciphertext)>`，AAD/上下文绑定 `provider_key`。
- 解密仅在候选选择后、调用上游前于 worker 线程执行；日志不输出明文密钥。

## 3. 访问控制

### 账号与会话

- 登录标识：唯一 `username` + 密码，PBKDF2-HMAC-SHA256（210000 次迭代、随机盐）。角色 `admin` / `user`。
- 邀请制：管理员创建用户生成一次性邀请 token（仅存 hash，默认 7 天过期 `admin.invite_ttl_hours`），用户在 `/admin/invite?token=...` 设置密码。
- 管理员会话 token（256-bit 随机，仅存 hash），HttpOnly + SameSite=Strict Cookie，也支持 `Authorization: Bearer` 便于自动化；可登出、按用户撤销全部会话（`POST /admin/api/users/{id}/sessions/revoke`）、停用用户。
- 登录限流 `admin.login_rate_limit_per_minute`（默认 20/IP/分钟）。

### 网关 API key

- 格式 `mr_<12 hex>_<40 hex>`，仅存 SHA-256 与展示前缀，明文只在创建时返回一次。
- 吊销/用户停用立即生效。

### 限流与配额

- 全局限流 `admin.api_rate_limit_per_minute`；用户配额 `quota_policies`（`max_concurrent`、`max_requests_per_minute`）。
- 全局并发上限 `gateway.max_concurrent_global`。

## 4. 审计

- 所有管理写操作（用户、钱包、供应商、密钥、路由、定价、会话删除、API key、插件加载等）写入 `audit` 日志（actor、action、entity、detail、IP、时间）。
- 配置变更同时生成 `config_versions` 快照（`provider_template`、`provider_account`、`routing_policy`、`price_version`、`quota_policy` 等）。
- 审计不包含明文密钥；查询入口 `GET /admin/api/audit`。

## 5. 输入与数据保护

- 请求体大小上限 `gateway.max_request_bytes`（默认 4 MiB），超限直接拒绝。
- 上游响应读取上限 `gateway.max_upstream_response_bytes`（默认 16 MiB）。
- 错误响应统一为协议化错误，不泄露内部堆栈。
- 会话内容明文存储，依赖文件权限；见 `docs/features/sessions.md`。

## 6. 插件风险提示

插件是进程内原生代码，能力位不是安全边界；只有受信哈希（`sha256`）与白名单条目才应加载。详见 `docs/features/plugins.md`。


## 插件安全（原生 + QuickJS）

- 能力授权统一：`plugins.allow[]` 白名单 + `granted_capabilities` 与插件声明的能力交叉校验；未授权调用报错并记 `hook_errors`/审计。能力位**不是**安全沙箱。
- QuickJS：每插件独立 `JSRuntime`（`JS_SetMemoryLimit`/`JS_SetMaxStackSize`/`JS_SetInterruptHandler` 超时中止），不提供文件系统/`std`/`os`，模块加载仅允许 `"matrixrouter"` 与包内相对模块；`net_allowlist` 限制出站域名；`secret()` 返回引用对象，明文只在 `fetch` 头/体中由宿主解析，不进入 JS 变量。
- 插件路由：`/<ns>/api/...` 需 `auth`（`admin`/`user`/`public`）、每路由限流与请求/响应大小上限；响应 header 黑名单同上游（`authorization, x-api-key, host, content-length, connection, transfer-encoding, cookie, proxy-authorization`）。
- 插件前端：`/plugins/<id>/...` 需**未撤销**的管理员会话，只读 `assetsDir` 内文件；iframe 沙箱为 `sandbox="allow-scripts allow-forms"`（不含 `allow-same-origin`，插件页为不透明源，不能以同源身份调宿主 `/admin/api`）；CSP 含 `frame-ancestors 'self'; base-uri 'none'; form-action 'none'; object-src 'none'`；响应 `Cache-Control: private, no-cache`。`public` 档插件路由返回 `Access-Control-Allow-Origin: *`（无凭据）。
- 密钥：`plugin_secret` 以主密钥 AES-256-GCM 加密存储；日志经 `sanitizeForLog` 脱敏。
