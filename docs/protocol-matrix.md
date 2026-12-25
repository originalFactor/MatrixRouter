# 协议、IR 与事件映射矩阵

客户端协议（入口）与供应商模板协议（上游）均取以下三者：

| 代号 | 协议 | HTTP 端点 | 流式传输 |
|---|---|---|---|
| `openai_chat` | OpenAI Chat Completions | `POST /v1/chat/completions` | 客户端：非流式 / SSE；上游：SSE |
| `openai_responses` | OpenAI Responses | `POST /v1/responses`；WebSocket 通过同一路径 Upgrade | 客户端：非流式 / SSE / WebSocket；上游：SSE / WebSocket |
| `anthropic_messages` | Anthropic Messages | `POST /v1/messages` | 客户端：非流式 / SSE；上游：SSE |

`/v1/ws/*` 已移除。Responses WebSocket 使用 OpenAI 官方路径：`GET /v1/responses` 携带
`Upgrade: websocket`，鉴权仍使用 Upgrade 请求上的 `Authorization: Bearer mr_...` 或
`x-api-key: mr_...`。

核心路径：入口适配器解析/校验 → IR Request → 路由/配额/插件 → 出口适配器按目标协议编码
→ 上游流式解码为 IR 事件 → 入口适配器序列化回客户端协议。**默认出口以流式调用上游**
（SSE 或 Responses WebSocket）；非流式入口只是把 IR 事件聚合为 `IRResponse` 后一次性序列化，
流式与非流式共用同一条转换链路。网关不再根据模板能力开关预判上游能力：请求默认透传，上游明确
拒绝流式/WebSocket/原生压缩时走自适应降级并记录学习标记（见 1.1/1.2）。

## 1. 能力透传、自适应降级与学习标记

`capabilities` 仅保留可选的 `models` 白名单与参考性的 `max_context_tokens`：

```json
{
  "models": ["gpt-4o"],
  "max_context_tokens": 128000
}
```

- 旧能力开关（`streaming`/`stream`/`tools`/`json_mode`/`json_schema`/`reasoning`/`vision`/
  `websocket`/`native_compaction`）是惰性兼容键：读取与保存不报错但不生效，不参与路由过滤或
  候选排序；已应用迁移 `0002` 中保留的旧键同样无害。新配置不要再写入这些键。
- 路由阶段只执行：模型匹配（供应商/密钥 `models` 与 `model_mapping`/`models[].upstream`，空列表
  不限制）与协议表达能力约束（`protocolSupportsRequirements`）；`max_context_tokens` 仅作参考，
  不参与门控。模板/供应商/密钥分层仍按 **全局 < 模板 < 供应商 < 密钥** 深度合并
  `capabilities` 对象。
- 分层配置 `model_mapping`（及 `models[].upstream`）：`{"client-model": "upstream-model"}`；未命中时原样传给上游。
- 协议表达能力约束（`protocolSupportsRequirements`）：
  - 停止序列（`stop`/`stop_sequences`）不能发往 Responses 上游，路由阶段过滤；
  - `json_object` 不能发往 Anthropic 上游（Anthropic 只表达 `output_config.format` 的
    `json_schema`），路由阶段过滤；
  - 音频输入不能发往 Anthropic 上游，路由阶段过滤；
  - 内置工具（ Responses 的 web_search/file_search/...、Anthropic server tools、Chat
    custom tool 仍按函数/自定义工具处理）跨协议无等价物，仅允许与客户端协议相同的上游；
  - reasoning 控制参数按 IR 映射跨协议转换（见第 4 节），不再要求同协议。

### 1.1 自适应降级与上游 4xx 分类

| 场景 | 行为 |
|---|---|
| 客户端流式 + 上游明确拒绝 `stream=true`（4xx 能力拒绝） | 同一候选自动改 `stream=false` 重试一次（同类 fallback 每请求最多一次，仍受 `max_attempts` 约束）；成功后网关把非流式响应合成为合法 SSE（含 usage/finish_reason 与工具调用分片）；记录 `streaming` 标记，后续请求直接非流式。 |
| 客户端非流式 + 上游只支持流式（默认出口仍请求 `stream=true`） | 上游 SSE 解码为 IR 事件后聚合为完整 JSON 响应，保留 usage。 |
| Responses WS 客户端 + 上游 WS 握手/升级被拒 | 同候选回退 HTTP/SSE（`gateway.allow_ws_http_fallback=true` 时）；记录 `websocket` 标记，后续请求直接 HTTP/SSE。 |
| 原生压缩 trigger 被拒（400/404/405/422 且非认证/限流/客户端非法） | 记录 `native_compaction` 标记并降级到 `/responses/compact`；后续请求直接跳过 trigger。 |
| tools / json_schema / vision / reasoning 等无降级能力的功能被拒 | 不写标记、不剔除候选；在尝试预算内切换下一候选，全部拒绝时透传上游原始状态码与文案；仅日志记录拒绝分类。 |

上游 4xx 分类（`classifyUpstreamError`）：

- **能力拒绝**：参数/模型不支持某功能；不重试同一路径，可走对应 fallback（上表），否则在预算内切换下一候选；全部拒绝时透传上游原始 HTTP 状态码与错误文案，不包装为网关 `unsupported_capability`。
- **客户端非法请求**（结构/字段非法、上下文超长等）：直接透传错误，不逐个候选尝试、不写标记。
- **不确定的 4xx**：最多换候选试一次，不学习标记。
- **401/403、408/429/5xx**：保持既有密钥失效/冷却/重试策略，不写能力标记。
- **404/405 且无功能特征**：保持协议级故障隔离（仅隔离 `(key, protocol)`）。

### 1.2 学习标记（`capability_markers`）

- 粒度：`provider_account + key + model + protocol + feature`（可学习 feature：`streaming`、`websocket`、`native_compaction`）；持久化于 SQLite 表 `capability_markers`（迁移 `0009_capability_markers.sql`）。
- TTL：`gateway.capability_marker_ttl_seconds` 默认 `86400`（范围 1..2592000）。到期后允许一次真实请求探测（`probe_until` 窗口默认 60s，并发请求看到 Active 走 fallback）：探测成功清除标记，失败续期 TTL。
- 配置指纹：标记绑定 `base_urls` + 协议选项 + 密钥密文 + `auth_style` 的 SHA-256 指纹；地址/协议/密钥/鉴权变更时旧标记自动失效（懒删除）。
- 管理：`GET /api/capability-markers` 查看（provider 名称、密钥前缀脱敏、model、protocol、feature、标记/到期时间、最近拒绝信息），`DELETE /api/capability-markers/{id}` 手动清除；后台 **系统设置 → 已学习不可用** 提供同样操作。
- 防滥用：单请求同类 fallback 最多触发一次；总尝试次数仍受策略 `max_attempts` 约束；探测复用真实请求，不额外放大流量。
- 可观测：日志记录 `upstream_error class=...`、`fallback_trigger ...`、`capability_marker_*` 与 `request_path transport=... streaming_mode=...`（不记录请求正文与密钥）。ResponseComplete 插件快照保留历史键名 `capabilities`，值改为实际路径信息：`{"outbound_transport":"ws|http","streaming_mode":"native|synthesized|aggregated"}`。

## 2. IR（中间表示）

IR 定义见 `backend/include/matrixrouter/protocol/ir.h`，以 Responses 的 item 模型为骨架。

### 2.1 请求

- `sourceProtocol`、`model`
- `input[]`：统一 item 序列（Message / Reasoning / FunctionCall / FunctionCallOutput /
  BuiltinToolCall / BuiltinToolOutput / Compaction / Unknown）
- `instructions` + `instructionBlocks[]`：system / developer 指令统一落点；`instructionBlocks`
  保留 Anthropic `cache_control`/developer 角色等细节
- `tools[]`：Function / Custom / Builtin（内置工具保留原生 JSON）
- `toolChoice`、`parallelToolCalls`
- `responseFormat`：text / json_object / json_schema
- `sampling`：temperature / top_p / top_k / frequency_penalty / presence_penalty / seed / stop
- `maxOutputTokens`、`reasoning`（effort / Anthropic thinking type / budget_tokens / summary /
  display）、`stream`、`streamIncludeUsage`、`store`、`generate`
- `previousResponseId`：入口解析后由执行层展开为完整 `input`，出口不再携带
- `metadata`、`user`、`cacheControl`
- `raw` + `ext`：原始请求 JSON 与 `协议名.字段路径` 扩展区；同协议往返时未映射字段原样透传，
  跨协议默认丢弃

Content part 统一为 `text / image / audio / file / refusal`；未知/协议特有 part 保留 `raw` 与
`rawProtocol`，同协议可原样回写。消息角色保留 `system / developer / user / assistant`。
Assistant 历史中的 thinking、tool_use、server tool 等按出现顺序拆成独立 IR item，出口到
Anthropic 时再合并回同一条 assistant 消息。

### 2.2 响应与用量

- `IRResponse`：`id`、`model`、`output[]`、`finishReason`、`usage`、`status`、`error`
- `finishReason` 为超集：`end_turn / max_tokens / tool_use / stop_sequence / content_filter /
  refusal / pause_turn / model_context_window_exceeded / schema_enforcement_failed`
- `Usage`：`promptTokens`（总输入，Anthropic 原名 `input_tokens` 不含缓存部分，内部会加上
  `cache_read_input_tokens` 与 `cache_creation_input_tokens`）、`completionTokens`、
  `cacheReadTokens`、`cacheWriteTokens`、`reasoningTokens`，以及原始 `raw` usage JSON。

### 2.3 流式事件

事件序列严格嵌套：

```
ResponseStarted → (ItemStarted → Delta* → ItemCompleted)* → ResponseCompleted | ResponseFailed
```

事件类型：`ResponseStarted`、`ItemStarted`、`TextDelta`、`ReasoningDelta`、
`FunctionCallArgsDelta`、`ItemCompleted`、`UsageUpdated`、`ResponseCompleted`、`ResponseFailed`、
`Ping`。Delta 拼接后可还原完整文本/推理文本/工具参数。Responses 客户端事件带每个 response
独立递增的 `sequence_number`；Responses WebSocket 命名 lane 额外带 `stream_id`。

## 3. 请求字段映射

| 语义 | Chat Completions | Responses | Anthropic Messages |
|---|---|---|---|
| 系统提示 | `messages[role=system/developer]` | `instructions` + input `system/developer` item | 顶层 `system`（字符串或 text block 数组） |
| 用户文本 | `messages[role=user].content` 字符串或 text part | `input` 字符串或 message `input_text` | user message `text` block |
| 图片 | `image_url`（url/detail） | `input_image`（image_url/detail/file_id） | `image`（base64/url/file source） |
| 音频 | `input_audio`（data/format） | `input_audio`（audio_url/file_id） | 不支持，路由过滤 |
| 文件 | `file`（filename/file_data/file_id） | `input_file`（file_id/file_data/file_url/filename） | `document`（base64/text/content/url/file） |
| 助手工具调用 | `tool_calls[{id,type,function/custom}]` | `function_call` / `custom_tool_call` item | `tool_use` block（input 为对象） |
| 工具结果 | `role=tool, tool_call_id, content` | `function_call_output` / `custom_tool_call_output` | user message 内 `tool_result` block |
| 工具定义 | `tools[{type:function,function:{...}}]` / custom | `tools[{type:function,name,...,parameters}]` / custom / 内置 | `tools[{name,description,input_schema}]` / 内置 |
| 工具选择 | 字符串或 `{type:function,custom}` | 字符串或 `{type:function/custom,name}` | `{type:auto/any/tool/none,name?}` |
| 并行工具 | `parallel_tool_calls` | `parallel_tool_calls` | `tool_choice.disable_parallel_tool_use`（取反） |
| 最大输出 | `max_completion_tokens`（兼容 `max_tokens`） | `max_output_tokens` | `max_tokens`（必填；跨协议缺省补 4096） |
| 采样参数 | `temperature/top_p/frequency_penalty/presence_penalty/seed/stop` | `temperature/top_p` | 接受 `temperature/top_p/top_k/stop_sequences`；GA 2026-10-21 上游发送时剥离 `temperature/top_p/top_k` |
| 结构化输出 | `response_format` | `text.format` | `output_config.format`（json_schema） |
| 推理控制 | `reasoning_effort` | `reasoning{effort,summary}` | `thinking{type,budget_tokens,display}` + `output_config.effort` |
| 元数据/用户 | `metadata`、`user` | `metadata`、`user` | `metadata.user_id` |
| 缓存断点 | `prompt_cache_breakpoint` | 透传 | 请求/系统块/content block/tool 上 `cache_control` |

跨协议推理映射（有损，Gateway 自定）：`none -> thinking.type=disabled`；`minimal/low/medium/
high/xhigh/max` 对应 budget_tokens `1024/2048/4096/8192/16384/32000`；`output_config.effort`
取 `low/medium/high/xhigh/max`（`minimal` 降为 `low`，`none` 降为 `low`）。反向映射按
budget 档位推断 effort。

工具调用与工具结果边界规则：

- `arguments` 在 OpenAI 侧是 JSON 字符串，Anthropic `tool_use.input` 是对象；转 Anthropic 时
  非对象/非法 JSON 参数返回 400 `invalid_tool_arguments`。
- 连续的 `FunctionCallOutput`（Chat 多条 `role=tool`、Responses 多个
  `function_call_output`）出口到 Anthropic 时合并进同一条 user 消息，紧跟 assistant
  tool_use。
- Anthropic 要求 user/assistant 交替，连续同角色 item 出口时合并且保持出现顺序。
- 工具定义/结果在转换中永不静默丢弃；能力不满足时在路由阶段过滤候选，无候选返回 400
  `unsupported_capability`。

## 4. 响应与流式映射

### 4.1 非流式响应

- Chat：`choices[0].message.{content, refusal, reasoning_content, tool_calls}`；
  `finish_reason`：`end_turn→stop`、`max_tokens→length`、`tool_use→tool_calls`、
  `content_filter/refusal→content_filter`、其余降级 `stop`。
- Responses：`output[]` 的 `message(content output_text/refusal)`、`reasoning(summary/encrypted_content)`、
  `function_call`/`custom_tool_call`、内置工具 item；`status` 由 finish reason 推导
  （`max_tokens/model_context_window_exceeded→incomplete/max_output_tokens`，
  `content_filter→incomplete/content_filter`）。
- Anthropic：`content[]` 的 `text`、`thinking{signature}`、`redacted_thinking`、`tool_use`、
  内置 block；`stop_reason` 保持 Anthropic 枚举（`content_filter→refusal`）。

### 4.2 流式事件

| IR 事件 | Chat SSE | Responses SSE / WS | Anthropic SSE |
|---|---|---|---|
| ResponseStarted | 首个 role chunk | `response.created` + `response.in_progress` | `message_start`（含输入 usage） |
| ItemStarted(Message) | 无 | `response.output_item.added` + `content_part.added` | 首个 delta 时 `content_block_start(text)` |
| TextDelta | `delta.content` | `response.output_text.delta` | `content_block_delta(text_delta)` |
| ItemStarted(Reasoning) | 无 | `output_item.added` + `reasoning_summary_part.added` | 首个 delta 时 `content_block_start(thinking)` |
| ReasoningDelta | `delta.reasoning_content` | `response.reasoning_summary_text.delta` | `content_block_delta(thinking_delta)` |
| ItemStarted(FunctionCall) | `delta.tool_calls[{index,id,name,arguments:""}]` | `output_item.added(function_call/custom_tool_call)` | `content_block_start(tool_use)` |
| FunctionCallArgsDelta | `delta.tool_calls[].function.arguments` | `function_call_arguments.delta` / `custom_tool_call_input.delta` | `content_block_delta(input_json_delta)` |
| ItemCompleted | 无 | `*_text.done`/`arguments.done`/`content_part.done`/`output_item.done` | `signature_delta`（如有）+ `content_block_stop` |
| ResponseCompleted | finish_reason chunk + 可选 usage chunk + `data: [DONE]` | `response.completed` / `response.incomplete`（含完整 response） | `message_delta`（stop_reason + 累计 usage）+ `message_stop` |
| ResponseFailed | `data: {"error":...}` + `[DONE]` | `error` 事件 + 终态 `response.failed` | `error` 事件 |
| Ping | 忽略 | 忽略 | `ping` |

- 上游解码：
  - Chat `data: {chunk}`：`delta.content` / `delta.reasoning_content|reasoning` /
    `delta.tool_calls[]`；`data: [DONE]` 终结，EOF 未见 `[DONE]` 视为流中断。
  - Responses SSE/WS：`response.created/in_progress`、`output_item.added/done`、
    `output_text.delta`、`reasoning_summary_text.delta`/`reasoning_text.delta`、
    `function_call_arguments.delta`、`custom_tool_call_input.delta`、`response.completed/incomplete`、
    `response.failed|error`。无 `[DONE]`。
  - Anthropic SSE：`message_start`、`content_block_start`、`content_block_delta`
    （`text_delta`/`thinking_delta`/`signature_delta`/`input_json_delta`）、`content_block_stop`、
    `message_delta`、`message_stop`、`ping`、`error`。无 `[DONE]`。
- Chat 流式 usage chunk 仅在客户端请求 `stream_options.include_usage=true` 时输出；上游 Chat
  请求由网关始终带 `stream_options.include_usage=true` 以保证计费。
- 流开始后的错误不切换供应商；按协议发送错误事件并终止（Responses 发送 `error` 后再发送
  `response.failed`；Chat 发送 error JSON 与 `[DONE]`；Anthropic 发送 `error`）。

## 5. Responses WebSocket（`/v1/responses`）

- 一条连接可发送多条 `{"type":"response.create", ...}`（载荷同 HTTP `POST /v1/responses`，
  去掉 `type`；`stream` 为隐式流式，发送也被忽略）。
- `stream_id`：可选，缺省为 default lane（事件不带 `stream_id`）；命名 lane 需匹配
  `^[A-Za-z0-9_.-]{1,256}$`，每条连接最多 32 个命名 lane；每条连接最多 16 个 in-flight
  response，超出排队；同 lane FIFO 且不重叠，不同 lane 可并发、事件交错。
- 服务端事件与 HTTP SSE 载荷相同（复用 58 种事件），额外带 per-response `sequence_number`；
  命名 lane 事件带匹配 `stream_id`。没有 `response.done`，终结事件为
  `response.completed` / `response.failed` / `response.incomplete`。
- `previous_response_id`：网关在入口把已存 response 的完整上下文（历史 input + output）展开到
  当前 IR input，再将当前增量 input 追加其后；`instructions` 不跨轮继承。状态存于进程内缓存
  （单节点）：`store=true` 可跨连接续接，`store=false` 仅在建立该 response 的同一连接上可续接，
  连接关闭即清理；缓存 TTL 24 小时、最多 4096 条。找不到返回 `previous_response_not_found`
  （`error.param="previous_response_id"`）。不实现 `conversation`（400）。
- `generate:false`：warmup，不调用上游，返回空 output 的 `response.completed`，其 response id
  可继续用于 `previous_response_id`。
- 其它客户端事件：`response.cancel` 作为网关扩展支持（取消指定 lane 当前请求）；官方
  `response.steer` 与 `content_part_buffer.*` 暂返回 `error` 事件
  `code="unsupported_event"`，连接保持可用。
- 错误事件格式：`{"type":"error","status":400,"stream_id"?, "sequence_number"?, "error":{
  "type","code","message","param"}}`；请求校验错误走该事件，不关闭连接。握手鉴权失败发送
  `status=401` 错误事件后以 1008 关闭。连接最长 60 分钟，到期发送
  `websocket_connection_limit_reached` 并以 1000 关闭。
- 上游 Responses WebSocket：当客户端为 Responses WS 且目标协议为 `openai_responses` 时，
  默认以 `wss://.../responses` Upgrade，发送 `{"type":"response.create", ...}`（不带 `stream`），
  读取同构 JSON 事件帧。握手/升级被拒时学习 `websocket` 标记；`gateway.allow_ws_http_fallback=true`
  （默认）时同候选回退上游 HTTP/SSE，后续请求按标记直接走 HTTP/SSE；为 false 时拒绝该候选。

## 6. 不支持/降级规则

| 项 | 规则 |
|---|---|
| `n != 1`、`audio` 输出、`modalities != ["text"]`、`prediction` | 400 `unsupported_parameter` |
| Responses `background:true`、`conversation` | 400 `unsupported_parameter`（WS 本就不支持 background） |
| Anthropic `mcp_servers`/`container` | 透传同协议；跨协议默认丢弃 |
| 内置工具（web_search 等）跨协议 | 路由过滤；仅同协议透传原生 item/tool JSON |
| 未知 input item / content block | 解析为 Unknown/保留 raw；同协议原样回写，跨协议按规则丢弃 |
| thinking 签名 / Responses `encrypted_content` | 同协议原样保留；跨协议无签名 Anthropic thinking 降级为 text block |
| Anthropic 采样参数 `temperature/top_p/top_k` | 接受但发往 Anthropic 上游时剥离（GA 2026-10-21 已移除） |
| Anthropic 缺少 `max_tokens`（跨协议） | 出口补默认值 4096 |
| Anthropic `json_object` | 协议表达能力不足，路由过滤 |
| 非流式入口 | 默认仍请求上游流式并聚合 IR 后输出一次 JSON；上游明确拒绝流式时自动改非流式重试并合成 SSE/聚合响应 |
| 流式入口 + 上游拒绝流式 | 同候选自动改 `stream=false` 重试一次并合成合法 SSE（含 usage/finish 与工具调用分片），记录 `streaming` 标记 |
| 上游仅流式 + 非流式入口 | 默认请求上游 `stream=true`，聚合 IR 事件后输出完整 JSON |
| Responses WS 上游拒绝升级 | 记录 `websocket` 标记并回退 HTTP/SSE（`allow_ws_http_fallback` 控制） |
| 响应状态缓存 | 进程内单节点缓存，不持久化；重启后旧 `previous_response_id` 返回 404/400 类错误 |
