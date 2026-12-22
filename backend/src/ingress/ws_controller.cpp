#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include <drogon/WebSocketConnection.h>
#include <drogon/WebSocketController.h>
#include <drogon/drogon.h>
#include <trantor/net/EventLoop.h>
#include <trantor/net/TcpConnection.h>

#include "app/app_state.h"
#include "app/log.h"
#include "ingress/http_helpers.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/execution/stream_sink.h"
#include "matrixrouter/protocol/protocol.h"
#include "matrixrouter/protocol/stream.h"

namespace mr {
namespace {

struct WsConnState;
class WsFrameSink;

struct WsConnState {
  Protocol protocol = Protocol::OpenAIChat;
  bool authenticated = false;
  std::string userId;
  std::string credentialId;
  std::string sessionId;
  std::map<std::string, std::string> upgradeHeaders;
  std::atomic<bool> closed{false};
  trantor::EventLoop* loop = nullptr;

  std::mutex mutex;
  bool active = false;
  std::shared_ptr<std::atomic<bool>> cancelFlag;
  std::shared_ptr<WsFrameSink> activeSink;
};

class WsFrameSink : public StreamSink, public std::enable_shared_from_this<WsFrameSink> {
 public:
  WsFrameSink(std::shared_ptr<BoundedStreamQueue> queue, drogon::WebSocketConnectionPtr conn,
              trantor::EventLoop* loop, std::function<void()> onComplete)
      : queue_(std::move(queue)),
        conn_(std::move(conn)),
        loop_(loop),
        onComplete_(std::move(onComplete)) {}

  void start() {
    selfRef_ = shared_from_this();
    std::weak_ptr<WsFrameSink> weak = shared_from_this();
    queue_->setOnDataAvailable([weak]() {
      if (auto s = weak.lock()) s->schedulePump();
    });
    schedulePump();
  }

  bool push(const std::string& data) override { return queue_->push(data); }
  void finish() override { queue_->finish(); }
  void abort() override { queue_->abort(); }
  bool isClosed() const override {
    return queue_->isClosed() || !conn_ || !conn_->connected();
  }

 private:
  void schedulePump() {
    bool expected = false;
    if (!pumpScheduled_.compare_exchange_strong(expected, true)) return;
    trantor::EventLoop* loop = loop_;
    if (!loop) {
      pumpScheduled_.store(false);
      closeNow();
      return;
    }
    std::weak_ptr<WsFrameSink> weak = shared_from_this();
    loop->queueInLoop([weak]() {
      if (auto s = weak.lock()) {
        s->pumpScheduled_.store(false);
        s->pump();
      }
    });
  }

  void scheduleDelayed() {
    if (timerPending_ || !loop_) return;
    timerPending_ = true;
    std::weak_ptr<WsFrameSink> weak = shared_from_this();
    loop_->runAfter(0.001, [weak]() {
      if (auto s = weak.lock()) {
        s->timerPending_ = false;
        s->pump();
      }
    });
  }

  void pump() {
    if (closed_) return;
    if (!conn_ || !conn_->connected()) {
      closeNow();
      return;
    }
    std::string frame;
    int sent = 0;
    while (sent < 8 && queue_->pop(frame)) {
      conn_->send(frame, drogon::WebSocketMessageType::Text);
      sent++;
    }
    if (!queue_->pop(frame)) {
      // nothing more to inspect unless finished/aborted
      if (queue_->consumerClosed() || queue_->aborted() || queue_->finished()) {
        closeNow();
        return;
      }
    } else {
      // push the popped frame back is not supported; send it now.
      conn_->send(frame, drogon::WebSocketMessageType::Text);
    }
    if (sent > 0 || queue_->queuedChunks() > 0) scheduleDelayed();
  }

  void closeNow() {
    if (closed_) return;
    closed_ = true;
    queue_->closeConsumer();
    if (onComplete_) onComplete_();
    auto keepAlive = std::move(selfRef_);
  }

  std::shared_ptr<BoundedStreamQueue> queue_;
  drogon::WebSocketConnectionPtr conn_;
  trantor::EventLoop* loop_ = nullptr;
  std::function<void()> onComplete_;
  std::shared_ptr<WsFrameSink> selfRef_;
  std::atomic<bool> pumpScheduled_{false};
  bool timerPending_ = false;
  bool closed_ = false;
};

void sendWsError(const drogon::WebSocketConnectionPtr& ws, Protocol protocol, int status,
                 const std::string& message, const std::string& code) {
  if (!ws) return;
  StreamEncoder encoder(protocol, "unknown", newId());
  auto outs = encoder.encodeError(status, message, code);
  if (!outs.empty() && !outs[0].wsFrame.empty()) {
    ws->send(outs[0].wsFrame, drogon::WebSocketMessageType::Text);
  }
}

void wsHandleNewConnection(Protocol protocol, const drogon::HttpRequestPtr& req,
                         const drogon::WebSocketConnectionPtr& ws) {
  AppState& state = appState();
  auto ctx = std::make_shared<WsConnState>();
  ctx->protocol = protocol;
  ctx->upgradeHeaders = lowerHeaders(req);
  if (auto c = req->getConnectionPtr().lock()) {
    ctx->loop = c->getLoop();
  }
  if (!ctx->loop) ctx->loop = drogon::app().getLoop();

  AuthResult auth = state.executor->authenticateHeaders(ctx->upgradeHeaders);
  if (!auth.ok) {
    ctx->authenticated = false;
    ws->setContext(ctx);
    sendWsError(ws, protocol, auth.status, auth.message, auth.code);
    ws->shutdown(drogon::CloseCode::kViolation, "authentication failed");
    logWarn("websocket connection rejected: " + auth.code);
    return;
  }
  ctx->authenticated = true;
  ctx->userId = auth.userId;
  ctx->credentialId = auth.credentialId;
  if (state.cfg.session.enabled) {
    ctx->sessionId = state.executor->createSessionForUser(auth.userId, protocol);
  }
  ws->setContext(ctx);
  logInfo("websocket connected protocol=" + protocolName(protocol) + " user=" + auth.userId);
}

void wsHandleMessage(Protocol protocol, const drogon::WebSocketConnectionPtr& ws,
                   std::string&& message, const drogon::WebSocketMessageType& type) {
  AppState& state = appState();
  auto ctx = ws->getContext<WsConnState>();
  if (!ctx) return;
  if (!ctx->authenticated) {
    sendWsError(ws, protocol, 401, "Unauthenticated", "invalid_api_key");
    return;
  }
  if (type != drogon::WebSocketMessageType::Text) {
    sendWsError(ws, protocol, 400, "Only text JSON frames are supported", "invalid_frame");
    return;
  }
  Json::Value frame;
  if (!tryParseJson(message, frame) || !frame.isObject()) {
    sendWsError(ws, protocol, 400, "Frame is not a valid JSON object", "invalid_json");
    return;
  }
  std::string frameType = frame["type"].isString() ? frame["type"].asString() : "";

  // Cancellation frames.
  if (frameType == "cancel" || frameType == "response.cancel" || frameType == "message.cancel") {
    std::lock_guard<std::mutex> lock(ctx->mutex);
    if (ctx->cancelFlag) ctx->cancelFlag->store(true);
    if (ctx->activeSink) ctx->activeSink->abort();
    return;
  }

  // Extract the protocol request payload.
  Json::Value requestBody = frame;
  if (protocol == Protocol::OpenAIResponses) {
    if (frameType != "response.create") {
      sendWsError(ws, protocol, 400, "Expected a response.create frame", "unsupported_event");
      return;
    }
    requestBody.removeMember("type");
  } else if (protocol == Protocol::AnthropicMessages) {
    if (frameType == "message.create") {
      requestBody.removeMember("type");
    } else if (!frameType.empty()) {
      sendWsError(ws, protocol, 400, "Expected a message.create frame", "unsupported_event");
      return;
    }
  }

  std::shared_ptr<std::atomic<bool>> cancelFlag = std::make_shared<std::atomic<bool>>(false);
  {
    std::lock_guard<std::mutex> lock(ctx->mutex);
    if (ctx->active) {
      sendWsError(ws, protocol, 429, "A request is already in progress on this connection",
                  "request_in_progress");
      return;
    }
    ctx->active = true;
    ctx->cancelFlag = cancelFlag;
  }

  GatewayRequest greq;
  greq.protocol = protocol;
  greq.body = dumpJson(requestBody);
  greq.headers = ctx->upgradeHeaders;
  if (!ctx->sessionId.empty()) {
    greq.headers["x-matrixrouter-session-id"] = ctx->sessionId;
  }
  greq.wsFrames = true;
  greq.authUserId = ctx->userId;
  greq.authCredentialId = ctx->credentialId;
  greq.clientAlive = [ctx, cancelFlag]() {
    return !ctx->closed.load() && !cancelFlag->load();
  };

  auto clearActive = [ctx]() {
    std::lock_guard<std::mutex> lock(ctx->mutex);
    ctx->active = false;
    ctx->activeSink.reset();
    ctx->cancelFlag.reset();
  };

  const size_t maxBuffer = state.cfg.gateway.max_buffer_bytes;
  const size_t maxChunks =
      static_cast<size_t>(std::max(1, state.cfg.gateway.max_sse_queue_chunks));

  StartStreamFn startStream = [ctx, ws, maxBuffer, maxChunks, clearActive](
                                  int, const std::map<std::string, std::string>&)
      -> std::shared_ptr<StreamSink> {
    auto queue = std::make_shared<BoundedStreamQueue>(maxBuffer, maxChunks);
    queue->setLivenessCheck([ctx, ws]() {
      return !ctx->closed.load() && ws && ws->connected();
    });
    auto sink = std::make_shared<WsFrameSink>(queue, ws, ctx->loop, clearActive);
    {
      std::lock_guard<std::mutex> lock(ctx->mutex);
      ctx->activeSink = sink;
    }
    sink->start();
    return queue;
  };

  FinishHttpFn finish = [ctx, ws, protocol, clearActive](HttpResult&& result) {
    // Pre-commit error: send a protocol-appropriate error frame.
    std::string msg = "Request failed";
    std::string code = "request_failed";
    Json::Value parsed;
    if (tryParseJson(result.body, parsed) && parsed.isObject()) {
      if (parsed["error"].isObject()) {
        if (parsed["error"]["message"].isString()) msg = parsed["error"]["message"].asString();
        if (parsed["error"]["code"].isString()) code = parsed["error"]["code"].asString();
        else if (parsed["error"]["type"].isString()) code = parsed["error"]["type"].asString();
      } else if (parsed["message"].isString()) {
        msg = parsed["message"].asString();
        if (parsed["code"].isString()) code = parsed["code"].asString();
      }
    }
    sendWsError(ws, protocol, result.status, msg, code);
    clearActive();
  };

  AppState* st = &state;
  bool submitted = state.pool->submit(
      [st, greq = std::move(greq), startStream, finish]() mutable {
        st->executor->execute(greq, startStream, finish);
      });
  if (!submitted) {
    sendWsError(ws, protocol, 503, "Gateway is shutting down", "shutting_down");
    clearActive();
  }
}

void wsHandleClosed(const drogon::WebSocketConnectionPtr& ws) {
  auto ctx = ws->getContext<WsConnState>();
  if (!ctx) return;
  ctx->closed.store(true);
  std::lock_guard<std::mutex> lock(ctx->mutex);
  if (ctx->cancelFlag) ctx->cancelFlag->store(true);
  if (ctx->activeSink) ctx->activeSink->abort();
  ctx->active = false;
}

class ChatWsController : public drogon::WebSocketController<ChatWsController> {
 public:
  void handleNewConnection(const drogon::HttpRequestPtr& req,
                           const drogon::WebSocketConnectionPtr& ws) override {
    wsHandleNewConnection(Protocol::OpenAIChat, req, ws);
  }
  void handleNewMessage(const drogon::WebSocketConnectionPtr& ws, std::string&& message,
                        const drogon::WebSocketMessageType& type) override {
    wsHandleMessage(Protocol::OpenAIChat, ws, std::move(message), type);
  }
  void handleConnectionClosed(const drogon::WebSocketConnectionPtr& ws) override {
    wsHandleClosed(ws);
  }
  WS_PATH_LIST_BEGIN
  WS_PATH_ADD("/v1/ws/chat/completions", drogon::Get);
  WS_PATH_LIST_END
};

class ResponsesWsController : public drogon::WebSocketController<ResponsesWsController> {
 public:
  void handleNewConnection(const drogon::HttpRequestPtr& req,
                           const drogon::WebSocketConnectionPtr& ws) override {
    wsHandleNewConnection(Protocol::OpenAIResponses, req, ws);
  }
  void handleNewMessage(const drogon::WebSocketConnectionPtr& ws, std::string&& message,
                        const drogon::WebSocketMessageType& type) override {
    wsHandleMessage(Protocol::OpenAIResponses, ws, std::move(message), type);
  }
  void handleConnectionClosed(const drogon::WebSocketConnectionPtr& ws) override {
    wsHandleClosed(ws);
  }
  WS_PATH_LIST_BEGIN
  WS_PATH_ADD("/v1/ws/responses", drogon::Get);
  WS_PATH_LIST_END
};

class AnthropicWsController : public drogon::WebSocketController<AnthropicWsController> {
 public:
  void handleNewConnection(const drogon::HttpRequestPtr& req,
                           const drogon::WebSocketConnectionPtr& ws) override {
    wsHandleNewConnection(Protocol::AnthropicMessages, req, ws);
  }
  void handleNewMessage(const drogon::WebSocketConnectionPtr& ws, std::string&& message,
                        const drogon::WebSocketMessageType& type) override {
    wsHandleMessage(Protocol::AnthropicMessages, ws, std::move(message), type);
  }
  void handleConnectionClosed(const drogon::WebSocketConnectionPtr& ws) override {
    wsHandleClosed(ws);
  }
  WS_PATH_LIST_BEGIN
  WS_PATH_ADD("/v1/ws/messages", drogon::Get);
  WS_PATH_LIST_END
};

} // namespace
} // namespace mr
