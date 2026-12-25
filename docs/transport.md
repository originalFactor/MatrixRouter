# 上游传输适配验证（M0 结论）

## 结论

- 固定 Drogon **1.9.14**（vcpkg baseline `0cd8f102740ded67d1f23db399054666f3b95c90`，Trantor 随包提供）。
- 上游传输使用 vcpkg 提供的 **Boost.Beast / Boost.Asio 1.92.0**（`vcpkg.json` 依赖 `boost-beast`，CMake 链接 `Boost::beast` / `Boost::asio`，头文件实现）。
- **入站**（客户端 HTTP/SSE/WebSocket）使用 Drogon：路由、SSE 流式响应（`HttpResponse::newStreamResponse` + 有界队列）、WebSocket 控制器、管理 API 与内嵌静态资源。
- **出站**（上游 HTTP/HTTPS/WS）使用独立可替换的传输适配层 `backend/src/transport/upstream.cpp`：**Boost.Beast**（HTTP/1.1 与 WebSocket）+ **Boost.Asio + OpenSSL**（非阻塞 I/O 在工作线程上按 200ms 时间片推进）+ 工作线程（`WorkerPool`）+ 有界队列；不使用 Drogon `HttpClient` 的整包回调，也不使用无界队列。
- 传输层每次调用在调用线程（`WorkerPool`）上通过 `io_context::run_for` 短时间片驱动异步操作，逻辑 API 保持阻塞语义；单次等待切片到期即返回 `Timeout`，由 `executor` 循环复核客户端存活、空闲超时、TTFT 与总请求 deadline。
- 取消：`cancel()` 可跨线程调用，仅置位原子标志并 `io_context::stop()`；工作线程在下一切片观察到后关闭底层 socket，并 `drainAll()` 排空所有在途 handler（含可取消的 DNS 解析）直至无残余回调。`~UpstreamConnection` 析构前同样先 `drainAll()`，保证没有 composed op 引用已销毁的流/解析器/缓冲区。
- 所有异步操作的 handler 只持有堆上的 `PendingOp`（完成标志、错误码、写缓冲），不引用调用方栈帧。终局操作（DNS/连接/TLS 握手/写/等响应头/WS 握手与写）在超时或取消时关闭 socket 并排空；流式读（HTTP body、WS 帧）的 pending op 跨切片保持，切片超时只返回 `Timeout`，不关闭 socket、不重发操作，下一轮继续等待同一操作。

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
  -> GatewayExecutor::execute（工作线程）
  -> Router::selectCandidates（策略、能力、密钥池/冷却）
  -> UpstreamConnection（连接 + TLS + 请求/WS 升级）
  -> 增量分块队列（有界：max_buffer_bytes、max_upstream_chunk_bytes）
  -> StreamDecoder（上游协议 -> IR IREvent 流）
  -> StreamEncoder（IR IREvent -> 客户端协议 SSE / Responses WS 帧）
  -> Drogon 异步流（经 TcpConnection::bytesSent 保证同一时刻仅一个分块在途）
```

## 背压与取消

- 上游读取受 `gateway.max_upstream_chunk_bytes`（默认 64 KiB）约束，聚合阶段受 `gateway.max_upstream_response_bytes` 约束；下游写队列受 `gateway.max_sse_queue_chunks`（默认 1024）与 `gateway.max_buffer_bytes`（默认 256 KiB）约束。
- SSE 写入同一时刻最多一个 chunk 在 Trantor 连接缓冲中，上一帧写出后才提交下一帧；队列满时阻塞上游读取线程。`push()` 以请求 deadline 为上限，慢客户端不会让工作线程无限期阻塞（到期即中止该请求的流）。
- 客户端断开（`clientAlive` 返回 false）、轮询到的 `cancelFlag`（Responses WS `response.cancel` 帧）或请求 deadline/TTFT/空闲超时会关闭上游 socket 并排空在途操作。
- 超时：`connect_timeout_ms`、`ttft_timeout_ms`、`idle_timeout_ms`、`request_timeout_ms` 均可在配置中调整，并在配置加载时校验下限；传输层的 connect/TLS/写/等头统一受本次请求的绝对 deadline 约束（单调时钟）。

## TLS 与 WebSocket

- 上游 HTTPS/WSS 使用 OpenSSL 校验系统 CA 或 `ca_bundle_path`（`asio::ssl::host_name_verification` 进行主机名校验）；`insecure_skip_tls_verify=true` 仅用于受控测试环境。Windows 下 OpenSSL 的 `set_default_verify_paths()` 不读取系统证书库，因此未配置 `ca_bundle_path` 时会额外把 Windows `ROOT`/`CA` 系统证书库载入信任库，使公开 CA 的 HTTPS 默认可用。
- 上游 WS 通过 Boost.Beast `websocket::stream` 握手建立（`http://` 通过 Upgrade 使用 `beast::tcp_stream`，`https://` 通过 Upgrade 使用 `asio::ssl::stream<beast::tcp_stream>`），仅用于 Responses 上游（发送 `response.create` 帧、接收同构 Responses 事件帧）；`read_message_max` 受 `maxWebSocketFrameBytes` 约束，粘包/分片与 ping/pong 由 Beast 处理。
- 客户端 WS 由 Drogon `WebSocketController` 提供官方路径 `/v1/responses`（`GET` + Upgrade）；支持 `response.create`、`stream_id` 多 lane、`sequence_number` 与 `error` 事件，原 `/v1/ws/*` 路径已移除。
- Responses WS 客户端且目标协议为 `openai_responses` 时默认尝试上游 WS；握手/升级被拒时学习 `websocket` 标记，并按 `gateway.allow_ws_http_fallback`（默认允许）同候选回退 HTTP/SSE，后续请求按标记直接走 HTTP/SSE；Chat/Anthropic 出口始终使用 HTTP/SSE。流式请求被上游明确拒绝时自动改非流式重试并合成 SSE/聚合响应（见 `docs/protocol-matrix.md`）。

## 已知限制

- **WS 出口无字节级背压**：Drogon `WebSocketConnection` 不暴露 `bytesSent`/底层 `TcpConnection`，WS 下游写入无法像 SSE 那样做 in-flight 门控；目前靠 `BoundedStreamQueue`（有界）与每批 1ms 节流限制向 Trantor 缓冲的写入速率，慢 WS 客户端下 Trantor 缓冲仍可能累积。
- **取消帧**：只支持 Responses WS 的 `response.cancel`（置 `cancelFlag`，由 executor 的 250ms 切片轮询生效）；`cancel` / `message.cancel` 帧未实现，流启动前发出的 `response.cancel` 不生效。
- **非流式聚合路径**：`readAll` 无客户端存活检查、无绝对 deadline；DNS 无 Happy Eyeballs（坏 IPv6 会吃满 connect 超时）。
- **协议特性**：不跟随 3xx 重定向、不解 gzip/deflate（不发送 `Accept-Encoding`，但上游若强制返回压缩响应会直接进入解析器）、不处理 1xx 中间响应、不支持 HTTP 代理；无连接复用（每请求重新建立 TCP/TLS）。
- **DNS**：`async_resolve` 可被 `cancel()`/超时取消（`resolver->cancel()` 后排空），但不限制 resolver 自身的系统解析时长之外的额外超时，由 connect deadline 兜底。

## 验证证据

- `scripts/e2e_test.mjs`（本地 mock 上游）覆盖：三种协议非流式/SSE、跨协议转换（Anthropic ↔ Chat）、Responses WebSocket 入口与上游 WS、`previous_response_id`、多 lane、失败重试、会话与账务、sidecar、插件加载。
- 后端单元/集成测试（`ctest`）覆盖 SSE 任意 chunk 边界解析、流解码/编码、协议转换、路由/价格/账务、插件 ABI。
- 性能目标与压测方法见 `docs/performance.md`。
