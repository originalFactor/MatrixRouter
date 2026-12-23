# 跨协议转换与 WebSocket

MatrixRouter 在三种协议间转换：OpenAI Chat Completions、OpenAI Responses（HTTP + WebSocket）、Anthropic Messages。入口协议与上游协议可不同。完整能力矩阵与字段级规则见 `docs/protocol-matrix.md` 与 `docs/API规范-ChatCompletions-Responses-Messages.md`。

## 1. 统一 IR

所有协议先解析为统一内部表示 IR（`backend/include/matrixrouter/protocol/ir.h`），再按目标协议编码：

```text
client protocol ──parse──▶ IR Request ──encode──▶ upstream protocol
upstream SSE/WS ──decode──▶ IR Events ──encode──▶ client SSE/WS
```

- **IR 请求**：`model`、`input[]` 统一 item（Message/Reasoning/FunctionCall/FunctionCallOutput/BuiltinToolCall/BuiltinToolOutput/Compaction/Unknown）、`instructions` + `instructionBlocks`、`tools`（Function/Custom/Builtin）、`toolChoice`、`responseFormat`、`sampling`、`maxOutputTokens`、`reasoning`、`metadata`、`raw` + `ext`。
- **透传区**：`raw` 保存原始请求 JSON，`ext` 以 `协议名.字段路径` 存扩展；同协议往返时未映射字段原样透传，跨协议默认丢弃。
- **内容 part**：`text / image / audio / file / refusal`；未知/协议特有 part 保留 `raw` 与 `rawProtocol`，同协议可原样回写。
- **流式事件**：上游流解码为统一 `StreamEvent`，再按客户端协议编码为 SSE 或 Responses WebSocket 帧。

## 2. 入口与出口支持

| 协议 | 客户端入口 | 上游出口 |
|---|---|---|
| `openai_chat` | 非流式 / SSE | SSE |
| `openai_responses` | 非流式 / SSE / WebSocket | SSE / WebSocket |
| `anthropic_messages` | 非流式 / SSE | SSE |

**重要约束**：网关出口**始终以流式方式调用上游**；非流式入口只是把 IR 事件聚合为完整响应后一次性序列化。流式与非流式共用同一条转换链路（`docs/decisions.md` #15）。

## 3. 能力过滤与拒绝

路由阶段按模板 `capabilities` 与协议表达能力过滤候选：

- 流式需 `streaming`；含 tools/tool 结果需 `tools`；`json_object` 需 `json_mode`；`json_schema` 需 `json_schema`；图片需 `vision`；带 reasoning 控制参数需 `reasoning`。
- 停止序列不能发往 Responses 上游；`json_object` 与音频输入不能发往 Anthropic 上游；内置工具仅允许与客户端同协议上游。
- 语义性不支持字段显式拒绝（如 `n>1`、`background`、`conversation`），不静默丢弃。

映射明细（finish reason、usage、reasoning、工具调用、错误等）见 `docs/protocol-matrix.md`。

## 4. Responses WebSocket

- 路径：`GET /v1/responses` 携带 `Upgrade: websocket`（官方路径；`/v1/ws/*` 已移除）。
- 鉴权：Upgrade 请求上的 `Authorization: Bearer mr_...` 或 `x-api-key: mr_...`。
- 帧：客户端发送 `response.create`；支持 `stream_id` 多 lane（命名 lane 上限 32、in-flight 上限 16、同 lane FIFO）、per-response `sequence_number`、`error` 事件；`response.cancel` 取消当前响应。
- `previous_response_id`：`store=true` 跨连接续接，`store=false` 仅同连接；TTL 24h、上限 4096 条。
- 上游 WebSocket：仅当客户端为 Responses WS 且模板 `websocket=true` 时优先使用；否则按 `gateway.allow_ws_http_fallback` 回退 HTTP/SSE。
- `response.steer` 与 `content_part_buffer.*` 暂不支持，返回 `unsupported_event`。

## 5. 流式实现

- 入站 SSE/WS 由 Drogon 提供（`HttpResponse::newStreamResponse` + 有界队列）。
- 出站由自定义传输层完成（OpenSSL + 阻塞 socket + 工作线程 + 有界队列）。
- 背压：上游读取受 `max_buffer_bytes`（256 KiB）与 `max_upstream_chunk_bytes`（64 KiB）约束；下游写队列受 `max_sse_queue_chunks`（1024）约束；队列满时暂停读取上游。
- 取消：客户端断连或取消帧 → 立即关闭上游连接，按累计 usage 结算一次。

详见 `docs/transport.md` 与 `docs/state-machine.md`。
