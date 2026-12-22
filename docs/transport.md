# 上游传输适配验证（M0 结论）

## 结论

- 固定 Drogon **1.9.14**（vcpkg baseline `0cd8f102740ded67d1f23db399054666f3b95c90`，Trantor 随包提供）。
- **入站**（客户端 HTTP/SSE/WebSocket）使用 Drogon：路由、SSE 流式响应（`HttpResponse::newStreamResponse` + 有界队列）、WebSocket 控制器、管理 API 与内嵌静态资源。
- **出站**（上游 HTTP/HTTPS/WS）使用独立可替换的传输适配层 `backend/src/transport/upstream.cpp`：OpenSSL + 阻塞 socket + 工作线程（`WorkerPool`）+ 有界队列；不使用 Drogon `HttpClient` 的整包回调，也不使用无界队列。

## 原因

Drogon `HttpClient` 的常规回调在响应结束后才交付完整响应体，无法满足：

1. 上游 chunk 到达即增量解码（SSE / chunked / WS frame）。
2. 对慢客户端的背压：队列满时暂停读取上游 socket，而不是无限缓冲。
3. 客户端断开或取消帧（`cancel` / `response.cancel` / `message.cancel`）时立即关闭上游连接。
4. 独立的连接超时、首 token 超时（TTFT）、空闲超时与总请求超时。
5. 跨协议流式转换时保持顺序并复用同一套解码/编码器。

## 数据流

```text
client HTTP/SSE/WS
  -> Drogon route / WebSocketController
  -> GatewayExecutor::execute (worker thread)
  -> Router::selectCandidates (policy, capabilities, key pool/cooldown)
  -> UpstreamConnection (connect + TLS + request/WS upgrade)
  -> incremental chunk queue (bounded: max_buffer_bytes, max_upstream_chunk_bytes)
  -> StreamDecoder (upstream protocol -> normalized StreamEvent)
  -> StreamEncoder (normalized -> client protocol SSE / WS frame)
  -> Drogon async stream (one chunk in flight via TcpConnection::bytesSent)
```

## 背压与取消

- 上游读取受 `gateway.max_buffer_bytes`（默认 256 KiB）与 `gateway.max_upstream_chunk_bytes`（默认 64 KiB）约束；下游写队列受 `gateway.max_sse_queue_chunks`（默认 1024）与 `max_buffer_bytes` 约束。
- SSE 写入同一时刻最多一个 chunk 在 Trantor 连接缓冲中，上一帧写出后才提交下一帧；队列满时阻塞上游读取线程。
- 客户端断开（`clientAlive` 返回 false）或取消帧触发 `cancelFlag` + 上游 socket shutdown；非流式请求同样轮询客户端存活。
- 超时：`connect_timeout_ms`、`ttft_timeout_ms`、`idle_timeout_ms`、`request_timeout_ms` 均可在配置中调整。

## TLS 与 WebSocket

- 上游 HTTPS 使用 OpenSSL 校验系统 CA 或 `ca_bundle_path`；`insecure_skip_tls_verify=true` 仅用于受控测试环境。
- 上游 WS 通过 HTTP Upgrade 建立（`ws://`/`wss://`），帧解析复用同一连接读取循环；客户端 WS 由 Drogon `WebSocketController` 提供 `/v1/ws/chat/completions`、`/v1/ws/responses`、`/v1/ws/messages`。
- 模板能力 `websocket` 决定是否允许 WS 上游；`allow_ws_http_fallback` 控制无 WS 上游时是否退回 HTTP 流式。

## 验证证据

- `scripts/e2e_test.mjs`（本地 mock 上游）覆盖：三种协议非流式/SSE、跨协议转换（Anthropic ↔ Chat）、WebSocket 帧、失败重试、会话与账务、sidecar、插件加载。
- 后端单元/集成测试（`ctest`）覆盖 SSE 任意 chunk 边界解析、流解码/编码、协议转换、路由/价格/账务、插件 ABI。
- 性能目标与压测方法见 `docs/performance.md`。
