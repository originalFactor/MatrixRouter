#!/usr/bin/env node
// Local mock provider for MatrixRouter e2e tests and manual development.
// Supports OpenAI Chat, OpenAI Responses, Anthropic Messages (stream + non-stream),
// sidecar check-in/balance endpoints, and deterministic failure injection.
import crypto from "node:crypto";
import http from "node:http";
import { pathToFileURL } from "node:url";

const WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

function wsTextFrame(text) {
  const payload = Buffer.from(text, "utf8");
  let header;
  if (payload.length < 126) {
    header = Buffer.from([0x81, payload.length]);
  } else if (payload.length < 65536) {
    header = Buffer.alloc(4);
    header[0] = 0x81;
    header[1] = 126;
    header.writeUInt16BE(payload.length, 2);
  } else {
    header = Buffer.alloc(10);
    header[0] = 0x81;
    header[1] = 127;
    header.writeBigUInt64BE(BigInt(payload.length), 2);
  }
  return Buffer.concat([header, payload]);
}

function readBody(req) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    req.on("data", (c) => chunks.push(c));
    req.on("end", () => {
      const text = Buffer.concat(chunks).toString("utf8");
      if (!text) return resolve({ text: "", json: null });
      try {
        resolve({ text, json: JSON.parse(text) });
      } catch {
        resolve({ text, json: null });
      }
    });
    req.on("error", reject);
  });
}

function sendJson(res, status, body) {
  res.writeHead(status, { "content-type": "application/json" });
  res.end(JSON.stringify(body));
}

function startSse(res) {
  res.writeHead(200, {
    "content-type": "text/event-stream; charset=utf-8",
    "cache-control": "no-cache",
    connection: "keep-alive",
  });
}

function sseData(res, obj) {
  res.write(`data: ${JSON.stringify(obj)}\n\n`);
}

function sseEvent(res, name, obj) {
  res.write(`event: ${name}\ndata: ${JSON.stringify(obj)}\n\n`);
}

export function createMockUpstream(options = {}) {
  const chatKey = options.chatKey || "sk-e2e-key";
  const anthropicKey = options.anthropicKey || "sk-e2e-anthropic";
  const state = {
    requests: [],
    // Mutable failure switches used by compaction e2e scenarios.
    failNativeTrigger: false,
    failCompactEndpoint: false,
    failSummary: false,
    // Capability-rejection / adaptive fallback switches.
    rejectNativeTrigger: false,
    rejectWebSocketUpgrade: false,
    wsUpgradeAttempts: 0,
  };

  const server = http.createServer(async (req, res) => {
    const url = new URL(req.url, "http://127.0.0.1");
    const { text, json: body } = await readBody(req);
    state.requests.push({
      method: req.method,
      path: url.pathname,
      headers: req.headers,
      body: body ?? text,
    });

    if (url.pathname === "/v1/models" && req.method === "GET") {
      if (req.headers.authorization !== `Bearer ${chatKey}`) {
        return sendJson(res, 401, { error: { message: "missing auth" } });
      }
      return sendJson(res, 200, { data: [{ id: "layer-chat-model" }, { id: "discovered" }] });
    }

    // Sidecar endpoints -----------------------------------------------------
    if (url.pathname === "/checkin" && req.method === "POST") {
      if (!String(req.headers.authorization || "").startsWith("Bearer ")) {
        return sendJson(res, 401, { error: { message: "missing auth" } });
      }
      return sendJson(res, 200, { data: { checked_in: true, at: new Date().toISOString() } });
    }
    if (url.pathname === "/balance" && req.method === "GET") {
      if (!String(req.headers.authorization || "").startsWith("Bearer ")) {
        return sendJson(res, 401, { error: { message: "missing auth" } });
      }
      return sendJson(res, 200, { data: { balance: 12.5 }, currency: "CNY" });
    }
    if (url.pathname === "/catalog" && req.method === "GET") {
      // Minimal pi.dev-shaped catalog for sync-catalog tests: provider ->
      // {modelId: {cost:{input,output,cacheRead,cacheWrite}}}, USD per million.
      return sendJson(res, 200, {
        "amazon-bedrock": {
          "us.anthropic.claude-sync-model": {
            cost: { input: 2, output: 8, cacheRead: 0.2, cacheWrite: 2.5 },
          },
        },
        openrouter: {
          "anthropic/claude-sync-model": {
            cost: { input: 2.5, output: 9, cacheRead: 0.25, cacheWrite: 3 },
          },
          "~vendor/sync-latest": {
            cost: { input: 1, output: 2, cacheRead: 0, cacheWrite: 0 },
          },
        },
      });
    }

    const model = body && typeof body.model === "string" ? body.model : "";
    if (model.startsWith("fail-")) {
      return sendJson(res, 500, {
        error: { message: "mock upstream failure", type: "server_error", code: "mock_failure" },
      });
    }

    // OpenAI Chat Completions ----------------------------------------------
    if (url.pathname === "/v1/chat/completions" && req.method === "POST") {
      const acceptedChatKeys = new Set([
        chatKey,
        "sk-reject-tools",
        "sk-reject-tools2",
        "sk-rate-limit",
      ]);
      if (!acceptedChatKeys.has(String(req.headers.authorization || "").replace(/^Bearer /, ""))) {
        return sendJson(res, 401, {
          error: { message: "bad bearer key", type: "authentication_error", code: "invalid_api_key" },
        });
      }
      if (model === "rate-limit-model") {
        return sendJson(res, 429, {
          error: { message: "rate limit exceeded", type: "rate_limit_error", code: "rate_limit_exceeded" },
        });
      }
      if (model === "stream-reject-model" || model === "stream-reject-tools-model") {
        if (body.stream) {
          return sendJson(res, 400, {
            error: {
              message: "stream is not supported for this model",
              type: "invalid_request_error",
              param: "stream",
              code: "stream_unsupported",
            },
          });
        }
        const created = Math.floor(Date.now() / 1000);
        if (model === "stream-reject-tools-model") {
          return sendJson(res, 200, {
            id: "chatcmpl-mock",
            object: "chat.completion",
            created,
            model,
            choices: [
              {
                index: 0,
                message: {
                  role: "assistant",
                  content: null,
                  tool_calls: [
                    {
                      id: "call_mock_tool",
                      type: "function",
                      function: { name: "lookup", arguments: '{"q":"x"}' },
                    },
                  ],
                },
                finish_reason: "tool_calls",
              },
            ],
            usage: { prompt_tokens: 10, completion_tokens: 5, total_tokens: 15 },
          });
        }
        return sendJson(res, 200, {
          id: "chatcmpl-mock",
          object: "chat.completion",
          created,
          model,
          choices: [
            {
              index: 0,
              message: { role: "assistant", content: "Hello from non-stream fallback" },
              finish_reason: "stop",
            },
          ],
          usage: { prompt_tokens: 10, completion_tokens: 5, total_tokens: 15 },
        });
      }
      if (model === "stream-only-model" && !body.stream) {
        return sendJson(res, 400, {
          error: {
            message: "non-streaming is not supported for this model",
            type: "invalid_request_error",
            param: "stream",
            code: "stream_required",
          },
        });
      }
      if (
        model === "tools-switch-model" &&
        req.headers.authorization === "Bearer sk-reject-tools" &&
        Array.isArray(body.tools) &&
        body.tools.length > 0
      ) {
        return sendJson(res, 400, {
          error: {
            message: "tools are not supported by this model",
            type: "invalid_request_error",
            param: "tools",
            code: "tools_unsupported",
          },
        });
      }
      if (model === "all-reject-model") {
        return sendJson(res, 400, {
          error: {
            message: "all-reject-model does not support tools",
            type: "invalid_request_error",
            param: "tools",
            code: "tools_not_supported",
          },
        });
      }
      if (model === "summary-model") {
        if (state.failSummary) {
          // 400 is non-retryable and does not trigger provider-key cooldown,
          // keeping the level-c failure observable across e2e scenarios.
          return sendJson(res, 400, {
            error: { message: "mock summary failure", type: "invalid_request_error", code: "mock_summary_failure" },
          });
        }
        return sendJson(res, 200, {
          id: "chatcmpl-summary",
          object: "chat.completion",
          created: Math.floor(Date.now() / 1000),
          model,
          choices: [
            {
              index: 0,
              message: { role: "assistant", content: "SUMMARY_OK" },
              finish_reason: "stop",
            },
          ],
          usage: { prompt_tokens: 10, completion_tokens: 5, total_tokens: 15 },
        });
      }
      const created = Math.floor(Date.now() / 1000);
      if (body.stream) {
        startSse(res);
        const delay = model.startsWith("slow-") ? 400 : 0;
        const wait = (ms) => (ms > 0 ? new Promise((r) => setTimeout(r, ms)) : Promise.resolve());
        if (delay > 0) await wait(delay);
        sseData(res, {
          id: "chatcmpl-mock",
          object: "chat.completion.chunk",
          created,
          model,
          choices: [{ index: 0, delta: { role: "assistant", content: "Hello " }, finish_reason: null }],
        });
        if (delay > 0) await wait(delay);
        sseData(res, {
          id: "chatcmpl-mock",
          object: "chat.completion.chunk",
          created,
          model,
          choices: [{ index: 0, delta: { content: "from mock" }, finish_reason: null }],
        });
        if (delay > 0) await wait(delay);
        sseData(res, {
          id: "chatcmpl-mock",
          object: "chat.completion.chunk",
          created,
          model,
          choices: [{ index: 0, delta: {}, finish_reason: "stop" }],
          usage: { prompt_tokens: 10, completion_tokens: 5, total_tokens: 15 },
        });
        res.write("data: [DONE]\n\n");
        return res.end();
      }
      return sendJson(res, 200, {
        id: "chatcmpl-mock",
        object: "chat.completion",
        created,
        model,
        choices: [
          { index: 0, message: { role: "assistant", content: "Hello from mock" }, finish_reason: "stop" },
        ],
        usage: { prompt_tokens: 10, completion_tokens: 5, total_tokens: 15 },
      });
    }

    // OpenAI Responses compact endpoint -------------------------------------
    if (url.pathname === "/v1/responses/compact" && req.method === "POST") {
      if (req.headers.authorization !== `Bearer ${chatKey}`) {
        return sendJson(res, 401, {
          error: { message: "bad bearer key", type: "authentication_error", code: "invalid_api_key" },
        });
      }
      if (state.failCompactEndpoint) {
        return sendJson(res, 500, {
          error: { message: "mock compact endpoint failure", type: "server_error", code: "mock_compact_failure" },
        });
      }
      return sendJson(res, 200, {
        id: "cmp_resp_mock",
        object: "response.compaction",
        model,
        output: [
          {
            type: "compaction",
            id: "cmp_endpoint_mock",
            encrypted_content: "enc_endpoint_mock",
          },
        ],
        usage: { input_tokens: 20, output_tokens: 2, total_tokens: 22 },
      });
    }

    // OpenAI Responses ------------------------------------------------------
    if (url.pathname === "/v1/responses" && req.method === "POST") {
      if (req.headers.authorization !== `Bearer ${chatKey}`) {
        return sendJson(res, 401, {
          error: { message: "bad bearer key", type: "authentication_error", code: "invalid_api_key" },
        });
      }
      const inputArr = Array.isArray(body?.input) ? body.input : [];
      const lastInput = inputArr.length ? inputArr[inputArr.length - 1] : null;
      if (lastInput && typeof lastInput === "object" && lastInput.type === "compaction_trigger") {
        if (state.rejectNativeTrigger) {
          return sendJson(res, 400, {
            error: {
              message: "compaction_trigger is not supported",
              type: "invalid_request_error",
              param: "input",
              code: "compaction_trigger_unsupported",
            },
          });
        }
        if (state.failNativeTrigger) {
          return sendJson(res, 500, {
            error: { message: "mock native trigger failure", type: "server_error", code: "mock_trigger_failure" },
          });
        }
        return sendJson(res, 200, {
          id: "resp_trigger_mock",
          object: "response",
          status: "completed",
          model,
          output: [
            {
              type: "compaction",
              id: "cmp_trigger_mock",
              encrypted_content: "enc_trigger_mock",
            },
          ],
          usage: { input_tokens: 18, output_tokens: 2, total_tokens: 20 },
        });
      }
      const responseObj = {
        id: "resp-mock",
        object: "response",
        status: "completed",
        model,
        output: [
          {
            type: "message",
            id: "msg_mock",
            role: "assistant",
            status: "completed",
            content: [{ type: "output_text", text: "Hello from responses", annotations: [] }],
          },
        ],
        usage: { input_tokens: 12, output_tokens: 6, total_tokens: 18 },
      };
      if (body.stream) {
        startSse(res);
        sseEvent(res, "response.created", {
          type: "response.created",
          response: { id: "resp-mock", object: "response", status: "in_progress", model, output: [] },
        });
        sseEvent(res, "response.output_text.delta", {
          type: "response.output_text.delta",
          item_id: "msg_mock",
          output_index: 0,
          content_index: 0,
          delta: "Hello ",
        });
        sseEvent(res, "response.output_text.delta", {
          type: "response.output_text.delta",
          item_id: "msg_mock",
          output_index: 0,
          content_index: 0,
          delta: "from responses",
        });
        sseEvent(res, "response.completed", { type: "response.completed", response: responseObj });
        return res.end();
      }
      return sendJson(res, 200, responseObj);
    }

    // Anthropic Messages ----------------------------------------------------
    if (url.pathname === "/v1/messages" && req.method === "POST") {
      if (req.headers["x-api-key"] !== anthropicKey) {
        return sendJson(res, 401, {
          type: "error",
          error: { type: "authentication_error", message: "bad x-api-key" },
        });
      }
      const msg = {
        id: "msg_mock",
        type: "message",
        role: "assistant",
        model,
        content: [{ type: "text", text: "Hello from anthropic" }],
        stop_reason: "end_turn",
        stop_sequence: null,
        usage: { input_tokens: 8, output_tokens: 4 },
      };
      if (body.stream) {
        startSse(res);
        sseEvent(res, "message_start", {
          type: "message_start",
          message: {
            id: "msg_mock",
            type: "message",
            role: "assistant",
            model,
            content: [],
            stop_reason: null,
            stop_sequence: null,
            usage: { input_tokens: 8, output_tokens: 0 },
          },
        });
        sseEvent(res, "content_block_start", {
          type: "content_block_start",
          index: 0,
          content_block: { type: "text", text: "" },
        });
        sseEvent(res, "content_block_delta", {
          type: "content_block_delta",
          index: 0,
          delta: { type: "text_delta", text: "Hello " },
        });
        sseEvent(res, "content_block_delta", {
          type: "content_block_delta",
          index: 0,
          delta: { type: "text_delta", text: "from anthropic" },
        });
        sseEvent(res, "content_block_stop", { type: "content_block_stop", index: 0 });
        sseEvent(res, "message_delta", {
          type: "message_delta",
          delta: { stop_reason: "end_turn", stop_sequence: null },
          usage: { output_tokens: 4 },
        });
        sseEvent(res, "message_stop", { type: "message_stop" });
        return res.end();
      }
      return sendJson(res, 200, msg);
    }

    // Phase 4 custom protocol / provider demo endpoints ----------------------
    if (url.pathname === "/custom/chat" && req.method === "POST") {
      if (req.headers.authorization !== `Bearer ${chatKey}`) {
        return sendJson(res, 401, { error: { message: "bad bearer key" } });
      }
      startSse(res);
      const created = Math.floor(Date.now() / 1000);
      sseData(res, {
        id: "chatcmpl-custom",
        object: "chat.completion.chunk",
        created,
        model,
        choices: [{ index: 0, delta: { role: "assistant", content: "custom-mode-a" }, finish_reason: null }],
      });
      sseData(res, {
        id: "chatcmpl-custom",
        object: "chat.completion.chunk",
        created,
        model,
        choices: [{ index: 0, delta: {}, finish_reason: "stop" }],
        usage: { prompt_tokens: 3, completion_tokens: 2, total_tokens: 5 },
      });
      res.write("data: [DONE]\n\n");
      return res.end();
    }
    if (url.pathname === "/custom/proto" && req.method === "POST") {
      if (req.headers.authorization !== `Bearer ${chatKey}`) {
        return sendJson(res, 401, { error: { message: "bad bearer key" } });
      }
      return sendJson(res, 200, { custom: true, text: "custom-mode-b", usage: { prompt_tokens: 4, completion_tokens: 3 } });
    }
    sendJson(res, 404, { error: { message: `mock upstream: unknown path ${url.pathname}` } });
  });

  // OpenAI Responses WebSocket upstream -------------------------------------
  server.on("upgrade", (req, socket) => {
    const url = new URL(req.url, "http://127.0.0.1");
    if (url.pathname !== "/v1/responses") {
      socket.destroy();
      return;
    }
    state.requests.push({
      method: "GET",
      path: url.pathname,
      headers: req.headers,
      body: null,
      websocket: true,
      websocketRejected: Boolean(state.rejectWebSocketUpgrade),
    });
    state.wsUpgradeAttempts = (state.wsUpgradeAttempts || 0) + 1;
    if (state.rejectWebSocketUpgrade) {
      socket.write(
        "HTTP/1.1 400 Bad Request\r\n" +
          "Content-Type: application/json\r\n" +
          "Content-Length: 2\r\n" +
          "Connection: close\r\n\r\n{}",
      );
      socket.end();
      return;
    }
    const key = req.headers["sec-websocket-key"] || "";
    const accept = crypto.createHash("sha1").update(key + WS_GUID).digest("base64");
    socket.write(
      "HTTP/1.1 101 Switching Protocols\r\n" +
        "Upgrade: websocket\r\n" +
        "Connection: Upgrade\r\n" +
        `Sec-WebSocket-Accept: ${accept}\r\n\r\n`,
    );

    const sendEvent = (obj) => socket.write(wsTextFrame(JSON.stringify(obj)));
    let buffer = Buffer.alloc(0);
    let fragment = null;

    const handleText = (text) => {
      let msg;
      try {
        msg = JSON.parse(text);
      } catch {
        return;
      }
      state.wsMessages = state.wsMessages || [];
      state.wsMessages.push(msg);
      if (msg.type !== "response.create") {
        sendEvent({
          type: "error",
          status: 400,
          error: {
            type: "invalid_request_error",
            code: "unsupported_event",
            message: "Expected response.create",
          },
        });
        return;
      }
      const model = typeof msg.model === "string" ? msg.model : "resp-model";
      const responseObj = {
        id: "resp_ws_mock",
        object: "response",
        status: "completed",
        model,
        output: [
          {
            type: "message",
            id: "msg_ws_mock",
            role: "assistant",
            status: "completed",
            content: [{ type: "output_text", text: "Hello from responses ws", annotations: [] }],
          },
        ],
        usage: { input_tokens: 12, output_tokens: 6, total_tokens: 18 },
      };
      sendEvent({
        type: "response.created",
        sequence_number: 0,
        response: { id: "resp_ws_mock", object: "response", status: "in_progress", model, output: [] },
      });
      sendEvent({
        type: "response.output_item.added",
        sequence_number: 1,
        output_index: 0,
        item: { type: "message", id: "msg_ws_mock", role: "assistant", status: "in_progress", content: [] },
      });
      sendEvent({
        type: "response.content_part.added",
        sequence_number: 2,
        item_id: "msg_ws_mock",
        output_index: 0,
        content_index: 0,
        part: { type: "output_text", text: "", annotations: [] },
      });
      sendEvent({
        type: "response.output_text.delta",
        sequence_number: 3,
        item_id: "msg_ws_mock",
        output_index: 0,
        content_index: 0,
        delta: "Hello ",
      });
      sendEvent({
        type: "response.output_text.delta",
        sequence_number: 4,
        item_id: "msg_ws_mock",
        output_index: 0,
        content_index: 0,
        delta: "from responses ws",
      });
      sendEvent({
        type: "response.output_item.done",
        sequence_number: 5,
        output_index: 0,
        item: responseObj.output[0],
      });
      sendEvent({ type: "response.completed", sequence_number: 6, response: responseObj });
    };

    const processFrames = () => {
      while (buffer.length >= 2) {
        const b0 = buffer[0];
        const b1 = buffer[1];
        let len = b1 & 0x7f;
        let off = 2;
        if (len === 126) {
          if (buffer.length < 4) return;
          len = buffer.readUInt16BE(2);
          off = 4;
        } else if (len === 127) {
          if (buffer.length < 10) return;
          len = Number(buffer.readBigUInt64BE(2));
          off = 10;
        }
        const masked = (b1 & 0x80) !== 0;
        let mask = null;
        if (masked) {
          if (buffer.length < off + 4) return;
          mask = buffer.subarray(off, off + 4);
          off += 4;
        }
        if (buffer.length < off + len) return;
        const payload = Buffer.from(buffer.subarray(off, off + len));
        if (masked) {
          for (let i = 0; i < payload.length; i++) payload[i] ^= mask[i % 4];
        }
        const opcode = b0 & 0x0f;
        const fin = (b0 & 0x80) !== 0;
        buffer = buffer.subarray(off + len);
        if (opcode === 0x1 || opcode === 0x0) {
          fragment = fragment ? Buffer.concat([fragment, payload]) : payload;
          if (fin) {
            const text = fragment.toString("utf8");
            fragment = null;
            handleText(text);
          }
        } else if (opcode === 0x8) {
          try {
            socket.end(Buffer.from([0x88, 0x00]));
          } catch {}
          return;
        } else if (opcode === 0x9) {
          socket.write(Buffer.from([0x8a, 0x80, 0, 0, 0, 0]));
        }
      }
    };

    socket.on("data", (chunk) => {
      buffer = Buffer.concat([buffer, chunk]);
      processFrames();
    });
    socket.on("error", () => {});
    processFrames();
  });

  return {
    server,
    state,
    listen(port = 0) {
      return new Promise((resolve) => {
        server.listen(port, "127.0.0.1", () => resolve(server.address().port));
      });
    },
    close() {
      return new Promise((resolve) => server.close(resolve));
    },
  };
}

const isDirectRun =
  process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href;
if (isDirectRun) {
  const port = Number(process.env.PORT || 18081);
  const mock = createMockUpstream();
  mock.listen(port).then((p) => {
    console.log(`mock upstream listening on http://127.0.0.1:${p}`);
  });
}
