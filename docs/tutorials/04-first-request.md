# 教程 4：第一次请求与跨协议转换

目标：用同一个网关 API key 调用 OpenAI Chat、OpenAI Responses、Anthropic Messages 三种入口，并演示跨协议转换。

前提：已完成教程 2（供应商与定价）和教程 3（用户与 key）。假设：

```bash
BASE=http://127.0.0.1:8080
KEY=mr_<12hex>_<40hex>
```

## 1. OpenAI Chat Completions（非流式）

```bash
curl -s $BASE/v1/chat/completions \
  -H "Authorization: Bearer $KEY" \
  -H 'Content-Type: application/json' \
  -d '{
    "model": "gpt-4o",
    "messages": [{"role": "user", "content": "用一句话解释什么是 API 网关"}]
  }'
```

## 2. 跨协议：Anthropic Messages 入口 → OpenAI Chat 上游

同一个上游只要模板 `protocol=openai_chat`，即可接受 Anthropic 格式请求（响应按 Anthropic 格式返回）：

```bash
curl -s $BASE/v1/messages \
  -H "x-api-key: $KEY" \
  -H 'Content-Type: application/json' \
  -H 'anthropic-version: 2026-10-21' \
  -d '{
    "model": "gpt-4o",
    "max_tokens": 256,
    "system": "你是简洁的助手。",
    "messages": [{"role": "user", "content": "你好"}]
  }'
```

网关把 Anthropic 请求解析为统一 IR，再按上游协议（Chat）编码；响应反向转换。不支持的语义字段会返回 400，不会静默丢弃。映射规则见 [`docs/protocol-matrix.md`](../protocol-matrix.md)。

## 3. OpenAI Responses（非流式）

```bash
curl -s $BASE/v1/responses \
  -H "Authorization: Bearer $KEY" \
  -H 'Content-Type: application/json' \
  -d '{
    "model": "gpt-4o",
    "input": "Write a haiku about gateways."
  }'
```

## 4. 观察结果

- 响应头 `X-MatrixRouter-Request-Id` 对应请求记录 ID；`X-MatrixRouter-Trace-Id` 为 trace。
- 管理后台 `/admin/requests` 可见请求与 attempts；`/admin/account`（用户视角）可见用量与扣费。
- 失败时查看错误码：`402 insufficient_balance` 表示余额不足；`400 price_not_configured` 表示缺少价格；`503 no_candidate` 表示无可用上游。

下一步：[教程 5：流式、WebSocket 与工具调用](05-multi-protocol-and-streaming.md)。
