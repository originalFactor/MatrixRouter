#!/usr/bin/env node
// Local mock provider for MatrixRouter e2e tests and manual development.
// Supports OpenAI Chat, OpenAI Responses, Anthropic Messages (stream + non-stream),
// sidecar check-in/balance endpoints, and deterministic failure injection.
import http from "node:http";
import { pathToFileURL } from "node:url";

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
  const state = { requests: [] };

  const server = http.createServer(async (req, res) => {
    const url = new URL(req.url, "http://127.0.0.1");
    const { text, json: body } = await readBody(req);
    state.requests.push({
      method: req.method,
      path: url.pathname,
      headers: req.headers,
      body: body ?? text,
    });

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

    const model = body && typeof body.model === "string" ? body.model : "";
    if (model.startsWith("fail-")) {
      return sendJson(res, 500, {
        error: { message: "mock upstream failure", type: "server_error", code: "mock_failure" },
      });
    }

    // OpenAI Chat Completions ----------------------------------------------
    if (url.pathname === "/v1/chat/completions" && req.method === "POST") {
      if (req.headers.authorization !== `Bearer ${chatKey}`) {
        return sendJson(res, 401, {
          error: { message: "bad bearer key", type: "authentication_error", code: "invalid_api_key" },
        });
      }
      const created = Math.floor(Date.now() / 1000);
      if (body.stream) {
        startSse(res);
        sseData(res, {
          id: "chatcmpl-mock",
          object: "chat.completion.chunk",
          created,
          model,
          choices: [{ index: 0, delta: { role: "assistant", content: "Hello " }, finish_reason: null }],
        });
        sseData(res, {
          id: "chatcmpl-mock",
          object: "chat.completion.chunk",
          created,
          model,
          choices: [{ index: 0, delta: { content: "from mock" }, finish_reason: null }],
        });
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

    // OpenAI Responses ------------------------------------------------------
    if (url.pathname === "/v1/responses" && req.method === "POST") {
      if (req.headers.authorization !== `Bearer ${chatKey}`) {
        return sendJson(res, 401, {
          error: { message: "bad bearer key", type: "authentication_error", code: "invalid_api_key" },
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

    sendJson(res, 404, { error: { message: `mock upstream: unknown path ${url.pathname}` } });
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
