# 教程 5：流式、Responses WebSocket 与工具调用

目标：掌握流式 SSE、Responses WebSocket、模型映射与工具调用。

前提：已有可用的 OpenAI Chat 上游（模板/账户/密钥）与价格；用户有余额与 key。

```bash
BASE=http://127.0.0.1:8080
KEY=mr_<12hex>_<40hex>
```

## 1. Chat SSE 流式

```bash
curl -N $BASE/v1/chat/completions \
  -H "Authorization: Bearer $KEY" \
  -H 'Content-Type: application/json' \
  -d '{
    "model": "gpt-4o",
    "stream": true,
    "messages": [{"role": "user", "content": "数到 10"}]
  }'
```

响应为 `data: {chunk}` 行，最后一个 chunk 后以 `data: [DONE]` 结束。网关默认以流式读取上游，非流式入口只是聚合后一次性返回。上游若以 4xx 明确拒绝 `stream=true`，网关会自动改非流式重试一次并合成为合法 SSE，同时记录 `streaming` 学习标记，后续请求直接走非流式。

## 2. Responses SSE 流式

```bash
curl -N $BASE/v1/responses \
  -H "Authorization: Bearer $KEY" \
  -H 'Content-Type: application/json' \
  -d '{"model":"gpt-4o","stream":true,"input":"say hello"}'
```

事件为具名 SSE 事件（`event: response.created` 等）。

## 3. Anthropic SSE 流式

```bash
curl -N $BASE/v1/messages \
  -H "x-api-key: $KEY" \
  -H 'Content-Type: application/json' \
  -H 'anthropic-version: 2026-10-21' \
  -d '{"model":"gpt-4o","max_tokens":128,"stream":true,"messages":[{"role":"user","content":"hi"}]}'
```

## 4. Responses WebSocket

路径为官方 `/v1/responses`（`GET` + `Upgrade: websocket`），鉴权仍用 `Authorization` 或 `x-api-key`。下面用 Node（≥ 20，无依赖）快速验证：

```js
// ws-demo.mjs — 任意 WebSocket 客户端均可；node 侧可用 npm 包 ws（sidecar 不依赖它）
import WebSocket from "ws";
const key = process.env.MR_KEY;

const ws = new WebSocket("ws://127.0.0.1:8080/v1/responses", {
  headers: { Authorization: `Bearer ${key}` },
});
ws.on("open", () => {
  ws.send(JSON.stringify({
    type: "response.create",
    model: "gpt-4o",
    input: "你好",
    stream_id: "lane-1",
  }));
});
ws.on("message", (data) => console.log(data.toString()));
```

要点：

- `stream_id` 支持多 lane（命名 lane 上限 32、in-flight 上限 16、同 lane FIFO）；每个响应带 `sequence_number`。
- `response.cancel` 取消当前响应；错误以 `error` 事件返回。
- `previous_response_id` 可续接（`store=true` 跨连接，`store=false` 仅同连接；TTL 24h，上限 4096 条）；详见 [`docs/features/protocol.md`](../features/protocol.md) 与 [`docs/features/sessions.md`](../features/sessions.md)。
- 上游是否使用 WebSocket 由目标协议决定（Responses 上游默认尝试 WS），不再依赖模板能力开关；握手/升级被拒时记录 `websocket` 学习标记并按 `gateway.allow_ws_http_fallback`（默认允许）回退 HTTP/SSE，后续请求直接走 HTTP/SSE。可在 **系统设置 → 已学习不可用** 或 `GET /api/capability-markers` 查看/清除标记。

## 5. 模型映射

在供应商的 `model_mapping` 中配置 `{"client-model":{"upstream":"upstream-model","mode":"alias"}}`。模型列表填写 `upstream-model`，客户端可以请求任一名称。改用 `replace` 后，`/v1/models` 只展示 `client-model`。

## 6. 工具调用

Chat 入口的 `tools` / `tool_choice`、`json_object` / `json_schema` 等请求默认透传，不再需要上游模板声明 `capabilities.tools` / `json_mode` / `json_schema` 等开关（旧开关会被忽略）。跨协议工具调用由 IR 转换；内置工具（Responses 的 web_search 等、Anthropic server tools）只能路由到同协议上游。若上游明确拒绝 tools 等无降级功能，网关在尝试预算内切换下一候选，全部拒绝时透传上游原始错误，且不会写入学习标记。字段级映射见 [`docs/protocol-matrix.md`](../protocol-matrix.md)。
