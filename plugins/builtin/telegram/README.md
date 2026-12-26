# Telegram QuickJS 插件

本插件使用真实 `teleproto@1.237.1` MTProto 客户端，构建后由 MatrixRouter QuickJS worker 执行。它没有实现伪造协议，也不把 Telegram session 或 auth key 放入前端、日志、任务结果和跨插件调用结果。

## 配置

在插件配置填写 `api_id` 和 `api_hash`。代理可选，支持以下结构。

```json
{
  "api_id": 123456,
  "api_hash": "从 my.telegram.org 获取的 api hash",
  "proxy": {
    "type": "socks5",
    "host": "127.0.0.1",
    "port": 1080,
    "username": "可选",
    "password": "可选"
  },
  "connect_timeout_ms": 30000,
  "response_timeout_ms": 30000
}
```

`plugins.allow[]` 还要配置 Telegram DC 或 SOCKS5 代理的精确主机/IP 到 `net_allowlist`。示例中的 `127.0.0.1` 只有在管理员显式设置 `allow_private: true` 时才可用。

SOCKS5 使用 `type: "socks5"`、`host`、`port`，可选填写 `username` 和 `password`。插件通过宿主校验过的原始代理 socket 完成 SOCKS5 握手。`type: "mtproxy"` 会返回 `PROXY_UNSUPPORTED`，当前版本没有实现 MTProxy 握手，插件不会绕过设置直连。宿主拒绝目标、代理或网络能力时，调用返回 `network_denied`、`PROXY_UNSUPPORTED` 或 `TELEGRAM_NET_UNAVAILABLE`。

session 使用插件 KV 键 `telegram.session.v1.<account>`，账号元数据使用 `telegram.account.v1.<account>`，登录中间状态使用 `telegram.pending.v1.<account>`。这些键只在插件 worker 内部读写。

## 登录步骤

1. 调用 `loginStart({ account, phone })`。
2. 收到验证码后调用 `loginCode({ account, code })`。
3. 如果返回 `state: "password_required"`，调用 `loginPassword({ account, password })`。
4. 调用 `status({ account })` 检查 `authorized`。
5. 完成停用时调用 `logout({ account })`，该操作会通知 Telegram 登出并清理插件 KV session。

每个账号使用 async Promise 串行队列。同一账号不会并发连接，不同账号不会共用锁。所有操作在 `finally` 断开连接。FloodWait 返回 `code: "FLOOD_WAIT"` 和 `waitSeconds`，插件不会自动重试。

## 导出 API

| 方法 | 必要参数 | 成功结果 | 说明 |
| --- | --- | --- | --- |
| `loginStart` | `account`, `phone` | `ok`, `state: "code_required"` | 发送 Telegram 登录验证码 |
| `loginCode` | `account`, `code` | `ok`, `state` | 提交验证码，可能进入 `password_required` |
| `loginPassword` | `account`, `password` | `ok`, `state: "authorized"` | 提交 Telegram 二步验证密码 |
| `status` | `account` | `ok`, `authorized`, `state` | 查询授权状态 |
| `sendMessage` | `account`, `bot`, `message` | `ok`, `messageId` | 向指定会话发送消息 |
| `waitForReply` | `account`, `bot`, `afterId`, 可选 `timeoutMs` | `ok`, `messageId`, `text`, `replyText` | 等待指定消息之后的第一条机器人回复 |
| `logout` | `account` | `ok`, `state: "logged_out"` | Telegram 登出并删除 session |

错误统一为 `{ ok: false, code, message }`。FloodWait 另外包含 `waitSeconds`。错误结果不会包含 session、auth key、验证码或密码。

## 宿主插件调用能力

通过 `plugin.call("telegram", method, args, { timeoutMs })` 调用本插件的其他插件必须在其 manifest 中声明 `plugin_api` 能力，并由管理员授权该能力。插件调用者应使用共享的 timeout 上限，不能读取本插件 KV，也不能把 session 或 auth key 作为参数、日志或结果传递。此插件自身的两个管理路由均使用 `auth: "admin"`，路由只返回账号标识和授权状态。

## 构建与离线测试

在 `plugins/builtin/telegram` 目录安装锁定依赖并构建。

```powershell
npm ci
npm run build
npm test
```

`build.mjs` 使用 `src/index.js` 作为 esbuild 入口，输出根目录 `index.js` 单文件 ESM bundle。它选择 Teleproto 的浏览器兼容分支，以宿主 `matrixrouter.net.connect` 提供 TCP socket，并通过 platform shim 适配 `onData`、关闭、错误事件和 SOCKS5 握手。构建插件把 Teleproto 的 `platform/crypto` 和 `platform/compression` 入口分别替换为 `src/teleproto-crypto.js` 与 `src/teleproto-compression.js`，由宿主 `matrixrouter.crypto` 提供摘要、HMAC、AES-CTR/IGE、PBKDF2、RSA 公钥解析和 gzip/gunzip。CRC32 使用插件内的固定实现，因此 bundle 不包含 cifrante。`socks`、`mime`、`node-localstorage` 的 Node-only 入口会被替换为不可用 shim，避免把本地文件存储和 Node 代理实现带入 QuickJS。MTProxy 仍明确返回 `PROXY_UNSUPPORTED`。

离线测试使用录制回放消息，不构造 Telegram MTProto 包，也不伪造登录成功。测试覆盖 session KV 键隔离、登录状态机、FloodWait、签到文本成功、inline button 成功选择和超时失败分支。真实账号手动联调必须在隔离测试账号上进行。

本次本机构建实际输出为 `{"bundle":"index.js","bytes":2521124,"buildMs":114}`。构建脚本会输出类似以下 JSON，其中 `bytes` 和 `buildMs` 以本机实际结果为准。

```text
{"bundle":"index.js","bytes":<实际字节数>,"buildMs":<实际毫秒数>}
```

QuickJS 解析耗时、运行时内存和宿主 socket 代理能力需要在实际 MatrixRouter 运行环境测量。本次尝试构建 `qjs.exe` 进行解析测量时，MSVC C11 标准头（`stdbool.h`、`inttypes.h`、`stdlib.h`）在当前构建环境不可用，因此没有伪造 QuickJS 解析耗时，记录为未测量。当前仓库没有真实账号，因此真实联调属于未覆盖项。MTProxy 当前明确返回 `PROXY_UNSUPPORTED`，不会直连绕过配置。

## 真实账号手动联调清单

- [ ] 使用专用测试账号和独立 `api_id/api_hash`，确认管理员已启用插件能力。
- [ ] 无代理运行 `loginStart`、`loginCode`，验证 `status`，并确认日志和结果中没有 session/auth key。
- [ ] 使用 SOCKS5 代理重复登录，确认代理不可用时返回错误且没有直连流量。
- [ ] 使用 MTProxy secret 重复登录，确认返回 `PROXY_UNSUPPORTED` 且没有直连流量。
- [ ] 对测试 bot 运行纯文本签到和 inline button 签到，确认点击后等待后续消息。
- [ ] 触发或观察 FloodWait，确认返回 `waitSeconds` 且不会自动重试。
- [ ] 并发提交同一 account 的两个调用，确认连接和 session 写入串行。
- [ ] 并发提交两个 account，确认互不阻塞。
- [ ] 调用 `logout`，确认 Telegram 登出、KV session 清理和后续 `status` 为 `logged_out`。
