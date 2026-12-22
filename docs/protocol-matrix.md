# 协议与事件映射矩阵（M0 冻结）

客户端协议（入口）与供应商模板协议（上游）均取以下三者：

| 代号 | 协议 | HTTP 端点 |
|---|---|---|
| `openai_chat` | OpenAI Chat Completions | `POST {base}/chat/completions`（`base_url` 含 `/v1`） |
| `openai_responses` | OpenAI Responses | `POST {base}/responses` |
| `anthropic_messages` | Anthropic Messages | `POST {base}/messages` |

网关将请求解析为统一内部模型，再按上游模板协议重新编码；响应与流式事件反向转换。相同协议也经过内部模型，保证插件/计费/会话行为一致。

## 1. 能力位（`provider_templates.capabilities_json`）

```json
{
  "streaming": true,
  "tools": true,
  "json_mode": true,
  "json_schema": false,
  "reasoning": false,
  "vision": false,
  "websocket": false,
  "native_compaction": false,
  "max_context_tokens": 128000,
  "models": ["gpt-4o", "gpt-4o-mini"]
}
```

- 缺省 `streaming=true, tools=true, json_mode=true`，其余 false；`models` 为空表示模板接受任意模型。
- `model_mapping_json`：`{"client-model": "upstream-model"}`；未命中时原样传给上游。
- 路由要求：请求流式 → `streaming`；含 tools → `tools`；`json_object` → `json_mode`；`json_schema` → `json_schema`；图片 → `vision`；reasoning 参数 → `reasoning` 且协议相同（Anthropic `thinking` 仅 Anthropic 上游；Chat `reasoning_effort`/Responses `reasoning` 仅对应同协议或 Chat/Responses 之间不透传时拒绝）；`stop` 序列在 Responses 上游不可用（过滤候选）；WS 客户端默认允许回退 HTTP/SSE，若配置禁止则要求 `websocket`。

## 2. 统一内部表示

- `system`：系统提示（多段拼接）。
- `messages[]`：`role ∈ {user, assistant, tool}`，内容为部件：
  - `text`、`image`（URL 或 base64 + media_type）
  - `tool_use`（id、name、input JSON / 原始参数字符串）
  - `tool_result`（tool_use_id、文本内容、is_error）
  - `thinking`（reasoning 文本）
- `tools[]`：`{name, description, parameters(JSON Schema), strict}`
- `tool_choice`：`auto | none | required | <tool name>`
- `max_tokens`、`temperature`、`top_p`、`stop[]`、`response_format`（text/json_object/json_schema + schema）、`stream`、`reasoning` 透传字段、`metadata`、`user`
- 终态 `stop_reason`：`end_turn | max_tokens | tool_use | stop_sequence | content_filter`

## 3. 请求字段映射

| 语义 | Chat Completions | Responses | Anthropic Messages |
|---|---|---|---|
| 系统提示 | `messages[role=system/developer]` | `instructions` + `input[role=system/developer]` | 顶层 `system`（字符串或 text block） |
| 用户文本 | `messages[role=user].content` 字符串或 `[{type:text}]` | `input` 字符串或 `input[]` 中 `message.content[{type:input_text}]` | `messages[role=user].content` 字符串或 `[{type:text}]` |
| 图片 | `content[{type:image_url,image_url:{url}}]` | `content[{type:input_image,image_url}]` | `content[{type:image,source:{type:base64|url,...}}]` |
| 助手工具调用 | `message.tool_calls[{id,type:function,function:{name,arguments}}]` | `input[{type:function_call,call_id,name,arguments}]` | `content[{type:tool_use,id,name,input}]` |
| 工具结果 | `messages[role=tool, tool_call_id, content]` | `input[{type:function_call_output,call_id,output}]` | `messages[role=user].content[{type:tool_result,tool_use_id,content,is_error}]` |
| 工具定义 | `tools[{type:function,function:{name,description,parameters}}]` | `tools[{type:function,name,description,parameters}]` | `tools[{name,description,input_schema}]` |
| 工具选择 | 字符串或 `{type:function,function:{name}}` | 字符串或 `{type:function,name}` | `{type:auto|any|tool|none, name?}` |
| 最大输出 | `max_tokens` / `max_completion_tokens` | `max_output_tokens` | `max_tokens`（必填；转换缺省用 4096） |
| 温度/TopP | `temperature` / `top_p` | `temperature` / `top_p` | `temperature` / `top_p` |
| 停止序列 | `stop` | 不支持（过滤 Responses 候选） | `stop_sequences` |
| JSON 模式 | `response_format:{type:json_object}` | `text.format:{type:json_object}` | 通过 `tools` 不可表达；请求 `json_object` 时过滤 Anthropic 候选 |
| JSON Schema | `response_format:{type:json_schema,json_schema:{name,schema,strict}}` | `text.format:{type:json_schema,name,schema,strict}` | 过滤（除非上游能力扩展声明；首发不映射） |
| 流式 | `stream:true` + `stream_options.include_usage` | `stream:true` | `stream:true` |
| reasoning | `reasoning_effort` | `reasoning:{effort}` | `thinking`（仅同协议透传） |

工具调用边界规则：工具定义或工具结果在转换中永不静默丢弃；若上游能力不满足，路由阶段过滤候选，无候选返回 400 `unsupported_capability`。工具结果顺序与配对在 Chat 的 `role=tool` 与 Anthropic 的 user content 之间按出现顺序保持。

## 4. 不支持字段策略

| 字段 | 策略 |
|---|---|
| `n != 1`、`logprobs`、`top_logprobs`、`audio`、`modalities != ["text"]`、`prediction` | 400 `unsupported_parameter` |
| 非 function 类型工具（`web_search`、`file_search`、`computer_use`、`mcp`、Anthropic server tools 等） | 400 `unsupported_tool_type` |
| Responses `previous_response_id`、`conversation`、`background:true`、`store` 语义 | `background`/`previous_response_id`/`conversation` 400 `unsupported_parameter`；`store` 忽略（网关会话由 `X-MatrixRouter-Session-Id` 管理） |
| Responses `input[]` 未知/不透明 item（`reasoning`、`item_reference` 等） | 400 `unsupported_input_item`（不重写不透明内容） |
| Anthropic `thinking` 跨协议、Chat/Responses reasoning 跨协议 | 过滤候选；无候选 400 `unsupported_capability` |
| Anthropic `metadata`/`top_k`/`service_tier` | 忽略并记录（不影响工具边界） |
| 其他未知非语义字段 | 忽略并记录 debug 日志 |

## 5. 响应映射

- Chat：`choices[0].message.{content, tool_calls, reasoning_content}`；`finish_reason`：`stop→end_turn`、`length→max_tokens`、`tool_calls→tool_use`、`content_filter→content_filter`。
- Responses：`output[]` 的 `message.content[output_text]`、`function_call`、`reasoning.summary`；`status=incomplete` 映射 `max_tokens`/`content_filter`。
- Anthropic：`content[]` 的 `text`、`tool_use`、`thinking`；`stop_reason` 直接对应 `end_turn/max_tokens/tool_use/stop_sequence/refusal→content_filter`。
- usage 统一字段：`prompt_tokens`（input）、`completion_tokens`（output）、`cache_read_tokens`、`cache_write_tokens`、`reasoning_tokens`、`total_tokens`。供应商未返回的字段不回填为供应商值；结算时估算部分在 `usage_source` 体现。

## 6. SSE 事件映射

### 6.1 上游 → 归一化事件

- Chat：`data: {chunk}`：`delta.content`→text，`delta.reasoning_content|reasoning`→reasoning，`delta.tool_calls[]`→tool_start/tool_delta，`finish_reason` 缓存，`usage` 解析；`data: [DONE]` 触发 `finish`+`done`。未收到 `[DONE]` 的 EOF 视为流不完整错误。
- Responses：`response.created/in_progress`→start；`response.output_text.delta`→text；`response.reasoning_summary_text.delta|response.reasoning_text.delta`→reasoning；`response.output_item.added(function_call)`→tool_start；`response.function_call_arguments.delta`→tool_delta；`response.completed|response.incomplete`→finish；`response.failed|error`→error。以终态事件结束。
- Anthropic：`message_start`→start+input usage；`content_block_start(tool_use)`→tool_start；`content_block_delta(text_delta|thinking_delta|input_json_delta)`→text/reasoning/tool_delta；`content_block_stop`；`message_delta`→stop_reason+output usage；`message_stop`→finish+done；`ping` 忽略；`error`→error。

### 6.2 归一化事件 → 客户端 SSE

| 归一化事件 | Chat SSE | Responses SSE | Anthropic SSE |
|---|---|---|---|
| start | 首个 role chunk（可选） | `response.created` + `response.in_progress` | `message_start` |
| text | `chat.completion.chunk` delta.content | `response.output_item.added`（首次）+ `response.content_part.added` + `response.output_text.delta` | `content_block_start(text)` + `content_block_delta(text_delta)` |
| reasoning | delta.reasoning_content | `response.reasoning_summary_text.delta` | `content_block_start(thinking)` + `thinking_delta` |
| tool_start | delta.tool_calls[{index,id,type,function:{name,arguments:""}}] | `response.output_item.added(function_call)` | `content_block_start(tool_use)` |
| tool_delta | delta.tool_calls[{index,function:{arguments}}] | `response.function_call_arguments.delta` | `content_block_delta(input_json_delta)` |
| finish | finish_reason chunk + usage | 各 done 事件 + `response.completed`（含完整 response+usage） | content_block_stop + `message_delta`（stop_reason+usage）+ `message_stop` |
| done | `data: [DONE]` | 无额外帧（completed 已终止） | 无额外帧（message_stop 已终止） |
| error（已提交后） | `data: {"error":{...}}` + `[DONE]` | `event: error` / `response.failed` | `event: error` |

已向客户端发送任何响应头/事件后不再切换供应商。未提交前的上游错误按 `docs/state-machine.md` 重试或返回协议化 HTTP 错误体（OpenAI `{error:{message,type,code}}`；Anthropic `{type:"error",error:{type,message}}`）。

## 7. WebSocket wire protocol（首发）

路径：`/v1/ws/chat/completions`、`/v1/ws/responses`、`/v1/ws/messages`。鉴权在 HTTP Upgrade 请求上使用 `Authorization: Bearer mr_...` 或 `x-api-key: mr_...`。所有帧为文本 JSON。

- **openai_chat**：客户端发送完整 Chat Completions 请求 JSON（视为流式请求）；服务端按顺序发送与 SSE `data:` 内容相同的 chunk JSON 文本帧，最后发送文本帧 `[DONE]`。取消帧：`{"type":"cancel"}`。
- **openai_responses**：客户端发送 `{"type":"response.create", ...请求字段}`；服务端发送与 Responses SSE 相同的 JSON 事件帧（带 `type`），以 `response.completed` / `response.incomplete` / `response.failed` 结束。取消帧：`{"type":"response.cancel"}`。
- **anthropic_messages**：客户端发送 `{"type":"message.create", ...请求字段}`（或直接发送请求体 JSON）；服务端发送 Anthropic 事件 JSON 帧（带 `type`），以 `message_stop` 或 `error` 结束。取消帧：`{"type":"message.cancel"}`。

规则：
- 每个连接串行处理一个活动请求；处理中再收到请求帧返回协议错误帧并忽略。
- 握手成功即连接已提交，但每个请求在输出首帧前仍可按未提交规则重试；首帧输出后不切换供应商。
- 未知客户端事件：返回协议错误帧（不关闭连接）；畸形 JSON 同样处理。
- 客户端关闭/取消：取消上游、按已产生 usage 结算一次；服务端关闭用 WS close 1000（正常）或 1011（内部错误）。
- 上游 WS：模板 `capabilities.websocket=true` 且未禁用 HTTP 回退时优先 WS；否则回退 HTTP/SSE 上游并把事件转换为上述客户端帧。不提供断线重连恢复。
