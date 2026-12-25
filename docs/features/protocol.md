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

**重要约束**：网关默认以流式方式调用上游（SSE 或 Responses WebSocket）；非流式入口只是把 IR 事件聚合为完整响应后一次性序列化。网关不再用模板能力开关预判上游能力，请求默认透传；上游明确拒绝流式/WS/原生压缩时按自适应降级处理（`docs/decisions.md` #15、#26）。

## 3. 透传、自适应降级与拒绝

路由阶段只按生效模型列表与协议表达能力过滤候选，**不**再按 `capabilities` 功能开关过滤或排序：

- 协议表达能力约束：停止序列不能发往 Responses 上游；`json_object` 与音频输入不能发往 Anthropic 上游；内置工具仅允许与客户端同协议上游。
- 语义性不支持字段显式拒绝（如 `n>1`、`background`、`conversation`），不静默丢弃。
- 流式自适应：客户端流式而上游 4xx 明确拒绝 `stream=true` 时，同候选自动改 `stream=false` 重试一次并合成合法 SSE（含 usage/finish 与工具调用分片）；客户端非流式时上游流式响应聚合为完整 JSON。
- WebSocket 自适应：Responses WS 客户端默认尝试上游 WS，握手/升级被拒时学习 `websocket` 标记并回退 HTTP/SSE（`gateway.allow_ws_http_fallback`）。
- 原生压缩自适应：Responses 上游的 `compaction_trigger` 被拒时学习 `native_compaction` 标记并降级到 `/responses/compact` → 摘要 → pack。
- 学习标记粒度 `provider + key + model + protocol + feature`，SQLite 持久化，TTL `gateway.capability_marker_ttl_seconds`（默认 24h，到期允许一次真实请求探测），配置指纹变化自动失效；tools/json_schema/vision/reasoning 等无降级功能不写标记、不剔除候选，全部候选拒绝时透传上游原始错误。
- 完整 fallback 表、4xx 分类与标记机制见 `docs/protocol-matrix.md` 第 1 节。

映射明细（finish reason、usage、reasoning、工具调用、错误等）见 `docs/protocol-matrix.md`。

## 4. Responses WebSocket

- 路径：`GET /v1/responses` 携带 `Upgrade: websocket`（官方路径；`/v1/ws/*` 已移除）。
- 鉴权：Upgrade 请求上的 `Authorization: Bearer mr_...` 或 `x-api-key: mr_...`。
- 帧：客户端发送 `response.create`；支持 `stream_id` 多 lane（命名 lane 上限 32、in-flight 上限 16、同 lane FIFO）、per-response `sequence_number`、`error` 事件；`response.cancel` 取消当前响应。
- `previous_response_id`：`store=true` 跨连接续接，`store=false` 仅同连接；TTL 24h、上限 4096 条。
- 上游 WebSocket：客户端为 Responses WS 且目标协议为 `openai_responses` 时默认尝试上游 WS；握手被拒时学习 `websocket` 标记并回退 HTTP/SSE（`gateway.allow_ws_http_fallback=true` 时），后续请求直接走 HTTP/SSE；为 false 时拒绝该候选。
- `response.steer` 与 `content_part_buffer.*` 暂不支持，返回 `unsupported_event`。

## 5. 流式实现

- 入站 SSE/WS 由 Drogon 提供（`HttpResponse::newStreamResponse` + 有界队列）。
- 出站由自定义传输层完成（OpenSSL + 阻塞 socket + 工作线程 + 有界队列）。
- 默认出站为流式（SSE 或 Responses WS）；学习标记或流式拒绝 fallback 可切为非流式 HTTP，客户端流式时由网关合成 SSE，客户端非流式时聚合为 JSON。
- 背压：上游读取受 `max_buffer_bytes`（256 KiB）与 `max_upstream_chunk_bytes`（64 KiB）约束；下游写队列受 `max_sse_queue_chunks`（1024）约束；队列满时暂停读取上游。
- 取消：客户端断连或取消帧 → 立即关闭上游连接，按累计 usage 结算一次。

详见 `docs/transport.md` 与 `docs/state-machine.md`。
