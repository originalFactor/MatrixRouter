#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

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

constexpr size_t kMaxWsInFlight = 16;
constexpr size_t kMaxWsNamedLanes = 32;
constexpr int kMaxWsLifetimeSeconds = 60 * 60;

struct WsConnState;
class WsFrameSink;

struct PendingRequest {
  std::string body;
  std::string streamId;
  std::shared_ptr<std::atomic<bool>> cancelFlag;
};

struct LaneState {
  bool busy = false;
  std::deque<PendingRequest> queue;
  std::shared_ptr<WsFrameSink> activeSink;
  std::shared_ptr<std::atomic<bool>> activeCancel;
};

struct WsConnState {
  std::string connectionId;
  bool authenticated = false;
  std::string userId;
  std::string credentialId;
  std::map<std::string, std::string> upgradeHeaders;
  std::atomic<bool> closed{false};
  trantor::EventLoop* loop = nullptr;

  std::mutex mutex;
  size_t activeCount = 0;
  std::set<std::string> namedLanes;
  std::map<std::string, LaneState> lanes;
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
    while (sent < 16 && queue_->pop(frame)) {
      conn_->send(frame, drogon::WebSocketMessageType::Text);
      sent++;
    }
    if (queue_->consumerClosed() || queue_->aborted()) {
      closeNow();
      return;
    }
    if (queue_->finished() && queue_->queuedChunks() == 0) {
      closeNow();
      return;
    }
    if (sent > 0 || queue_->finished()) scheduleDelayed();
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

void sendWsError(const drogon::WebSocketConnectionPtr& ws, int status, const std::string& code,
                 const std::string& message, const std::string& streamId = std::string(),
                 const std::string& param = std::string()) {
  if (!ws || !ws->connected()) return;
  Json::Value ev = responsesWsErrorEvent(status, code, message, streamId, param);
  ws->send(dumpJson(ev), drogon::WebSocketMessageType::Text);
}

void scheduleNext(const std::shared_ptr<WsConnState>& ctx,
                  const drogon::WebSocketConnectionPtr& ws);

struct SubmitJob {
  std::string body;
  std::string streamId;
  std::shared_ptr<std::atomic<bool>> cancelFlag;
};

void submitJob(const std::shared_ptr<WsConnState>& ctx, const drogon::WebSocketConnectionPtr& ws,
               SubmitJob job) {
  AppState& state = appState();
  auto completed = std::make_shared<std::atomic<bool>>(false);
  auto complete = [ctx, ws, streamId = job.streamId, completed]() {
    if (completed->exchange(true)) return;
    {
      std::lock_guard<std::mutex> lock(ctx->mutex);
      auto it = ctx->lanes.find(streamId);
      if (it != ctx->lanes.end()) {
        it->second.busy = false;
        it->second.activeSink.reset();
        it->second.activeCancel.reset();
      }
      if (ctx->activeCount > 0) ctx->activeCount--;
    }
    scheduleNext(ctx, ws);
  };

  GatewayRequest greq;
  greq.protocol = Protocol::OpenAIResponses;
  greq.body = std::move(job.body);
  greq.headers = ctx->upgradeHeaders;
  greq.wsFrames = true;
  greq.wsStreamId = job.streamId;
  greq.wsConnectionId = ctx->connectionId;
  greq.authUserId = ctx->userId;
  greq.authCredentialId = ctx->credentialId;
  auto cancelFlag = job.cancelFlag;
  greq.clientAlive = [ctx, cancelFlag, ws]() {
    return !ctx->closed.load() && !cancelFlag->load() && ws && ws->connected();
  };

  const size_t maxBuffer = state.cfg.gateway.max_buffer_bytes;
  const size_t maxChunks =
      static_cast<size_t>(std::max(1, state.cfg.gateway.max_sse_queue_chunks));
  const std::string streamId = greq.wsStreamId;
  StartStreamFn startStream = [ctx, ws, maxBuffer, maxChunks, streamId, complete](
                                  int, const std::map<std::string, std::string>&)
      -> std::shared_ptr<StreamSink> {
    auto queue = std::make_shared<BoundedStreamQueue>(maxBuffer, maxChunks);
    queue->setLivenessCheck([ctx, ws]() { return !ctx->closed.load() && ws && ws->connected(); });
    auto sink = std::make_shared<WsFrameSink>(queue, ws, ctx->loop, complete);
    {
      std::lock_guard<std::mutex> lock(ctx->mutex);
      auto it = ctx->lanes.find(streamId);
      if (it != ctx->lanes.end()) it->second.activeSink = sink;
    }
    sink->start();
    return queue;
  };

  FinishHttpFn finish = [ctx, ws, streamId, complete](HttpResult&& result) {
    std::string msg = "Request failed";
    std::string code = "request_failed";
    std::string param;
    Json::Value parsed;
    if (tryParseJson(result.body, parsed) && parsed.isObject()) {
      if (parsed["error"].isObject()) {
        const auto& err = parsed["error"];
        if (err["message"].isString()) msg = err["message"].asString();
        if (err["code"].isString()) code = err["code"].asString();
        else if (err["type"].isString()) code = err["type"].asString();
        if (err["param"].isString()) param = err["param"].asString();
      } else if (parsed["message"].isString()) {
        msg = parsed["message"].asString();
        if (parsed["code"].isString()) code = parsed["code"].asString();
      }
    }
    if (param.empty() && code == "previous_response_not_found") {
      param = "previous_response_id";
    }
    sendWsError(ws, result.status, code, msg, streamId, param);
    complete();
  };

  AppState* st = &state;
  bool submitted = state.pool->submit(
      [st, greq = std::move(greq), startStream, finish]() mutable {
        st->executor->execute(greq, startStream, finish);
      });
  if (!submitted) {
    sendWsError(ws, 503, "shutting_down", "Gateway is shutting down", streamId);
    complete();
  }
}

void scheduleNext(const std::shared_ptr<WsConnState>& ctx,
                  const drogon::WebSocketConnectionPtr& ws) {
  std::vector<SubmitJob> jobs;
  {
    std::lock_guard<std::mutex> lock(ctx->mutex);
    if (ctx->closed.load()) return;
    while (ctx->activeCount < kMaxWsInFlight) {
      bool found = false;
      for (auto& kv : ctx->lanes) {
        LaneState& lane = kv.second;
        if (!lane.busy && !lane.queue.empty()) {
          PendingRequest req = std::move(lane.queue.front());
          lane.queue.pop_front();
          lane.busy = true;
          ctx->activeCount++;
          lane.activeCancel = req.cancelFlag;
          SubmitJob job;
          job.body = std::move(req.body);
          job.streamId = kv.first;
          job.cancelFlag = lane.activeCancel;
          jobs.push_back(std::move(job));
          found = true;
          break;
        }
      }
      if (!found) break;
    }
  }
  for (auto& job : jobs) submitJob(ctx, ws, std::move(job));
}

bool validStreamId(const std::string& id) {
  if (id.empty() || id.size() > 256) return false;
  for (unsigned char c : id) {
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
          c == '_' || c == '-' || c == '.')) {
      return false;
    }
  }
  return true;
}

void wsHandleNewConnection(const drogon::HttpRequestPtr& req,
                           const drogon::WebSocketConnectionPtr& ws) {
  AppState& state = appState();
  auto ctx = std::make_shared<WsConnState>();
  ctx->connectionId = newId();
  ctx->upgradeHeaders = lowerHeaders(req);
  if (auto c = req->getConnectionPtr().lock()) ctx->loop = c->getLoop();
  if (!ctx->loop) ctx->loop = drogon::app().getLoop();

  AuthResult auth = state.executor->authenticateHeaders(ctx->upgradeHeaders);
  if (!auth.ok) {
    ctx->authenticated = false;
    ws->setContext(ctx);
    sendWsError(ws, auth.status, auth.code, auth.message);
    ws->shutdown(drogon::CloseCode::kViolation, "authentication failed");
    logWarn("websocket connection rejected: " + auth.code);
    return;
  }
  ctx->authenticated = true;
  ctx->userId = auth.userId;
  ctx->credentialId = auth.credentialId;
  ws->setContext(ctx);
  logInfo("responses websocket connected user=" + auth.userId);

  std::weak_ptr<WsConnState> weak = ctx;
  if (ctx->loop) {
    ctx->loop->runAfter(static_cast<double>(kMaxWsLifetimeSeconds), [weak, ws]() {
      auto alive = weak.lock();
      if (!alive || alive->closed.load()) return;
      if (ws && ws->connected()) {
        sendWsError(ws, 400, "websocket_connection_limit_reached",
                    "WebSocket connection lifetime limit reached");
        alive->closed.store(true);
        ws->shutdown(drogon::CloseCode::kNormalClosure, "connection limit reached");
      }
    });
  }
}

void wsHandleMessage(const drogon::WebSocketConnectionPtr& ws, std::string&& message,
                     const drogon::WebSocketMessageType& type) {
  auto ctx = ws->getContext<WsConnState>();
  if (!ctx) return;
  if (!ctx->authenticated) {
    sendWsError(ws, 401, "invalid_api_key", "Unauthenticated");
    return;
  }
  if (type != drogon::WebSocketMessageType::Text) {
    sendWsError(ws, 400, "invalid_frame", "Only text JSON frames are supported");
    return;
  }
  Json::Value frame;
  if (!tryParseJson(message, frame) || !frame.isObject()) {
    sendWsError(ws, 400, "invalid_json", "Frame is not a valid JSON object");
    return;
  }
  const std::string frameType = frame["type"].isString() ? frame["type"].asString() : "";
  if (frameType != "response.create") {
    if (frameType == "response.cancel") {
      std::string streamId = frame["stream_id"].isString() ? frame["stream_id"].asString() : "";
      if (!streamId.empty() && !validStreamId(streamId)) {
        sendWsError(ws, 400, "invalid_stream_id", "Invalid stream_id", "", "stream_id");
        return;
      }
      std::shared_ptr<WsFrameSink> sink;
      std::shared_ptr<std::atomic<bool>> cancelFlag;
      {
        std::lock_guard<std::mutex> lock(ctx->mutex);
        auto it = ctx->lanes.find(streamId);
        if (it != ctx->lanes.end() && it->second.busy) {
          cancelFlag = it->second.activeCancel;
          sink = it->second.activeSink;
        }
      }
      if (cancelFlag) cancelFlag->store(true);
      if (sink) sink->abort();
      return;
    }
    std::string streamId;
    if (frame["stream_id"].isString()) streamId = frame["stream_id"].asString();
    sendWsError(ws, 400, "unsupported_event",
                "Unsupported WebSocket event type: " +
                    (frameType.empty() ? std::string("<missing>") : frameType),
                validStreamId(streamId) ? streamId : std::string());
    return;
  }

  std::string streamId;
  if (frame.isMember("stream_id") && !frame["stream_id"].isNull()) {
    if (!frame["stream_id"].isString()) {
      sendWsError(ws, 400, "invalid_stream_id", "stream_id must be a string", "", "stream_id");
      return;
    }
    streamId = frame["stream_id"].asString();
    if (!validStreamId(streamId)) {
      sendWsError(ws, 400, "invalid_stream_id", "Invalid stream_id", "", "stream_id");
      return;
    }
  }

  Json::Value requestBody = frame;
  requestBody.removeMember("type");
  requestBody.removeMember("stream_id");
  // stream is implicit over WebSocket; ignore/remove if a client sent it.
  requestBody.removeMember("stream");
  requestBody.removeMember("stream_options");

  std::shared_ptr<std::atomic<bool>> cancelFlag = std::make_shared<std::atomic<bool>>(false);
  {
    std::lock_guard<std::mutex> lock(ctx->mutex);
    if (ctx->closed.load()) return;
    if (!streamId.empty() && ctx->namedLanes.find(streamId) == ctx->namedLanes.end()) {
      if (ctx->namedLanes.size() >= kMaxWsNamedLanes) {
        sendWsError(ws, 400, "websocket_stream_limit_reached",
                    "Too many named stream_id lanes on this connection", streamId, "stream_id");
        return;
      }
      ctx->namedLanes.insert(streamId);
    }
    PendingRequest pending;
    pending.body = dumpJson(requestBody);
    pending.streamId = streamId;
    pending.cancelFlag = std::move(cancelFlag);
    ctx->lanes[streamId].queue.push_back(std::move(pending));
  }
  scheduleNext(ctx, ws);
}

void wsHandleClosed(const drogon::WebSocketConnectionPtr& ws) {
  auto ctx = ws->getContext<WsConnState>();
  if (!ctx) return;
  ctx->closed.store(true);
  std::vector<std::shared_ptr<WsFrameSink>> sinks;
  {
    std::lock_guard<std::mutex> lock(ctx->mutex);
    for (auto& kv : ctx->lanes) {
      LaneState& lane = kv.second;
      if (lane.activeCancel) lane.activeCancel->store(true);
      if (lane.activeSink) sinks.push_back(lane.activeSink);
      lane.queue.clear();
    }
  }
  for (auto& sink : sinks) sink->abort();
  try {
    if (!ctx->connectionId.empty() && appState().executor) {
      appState().executor->dropConnectionResponses(ctx->connectionId);
    }
  } catch (...) {
  }
}

class ResponsesWsController : public drogon::WebSocketController<ResponsesWsController> {
 public:
  void handleNewConnection(const drogon::HttpRequestPtr& req,
                           const drogon::WebSocketConnectionPtr& ws) override {
    wsHandleNewConnection(req, ws);
  }
  void handleNewMessage(const drogon::WebSocketConnectionPtr& ws, std::string&& message,
                        const drogon::WebSocketMessageType& type) override {
    wsHandleMessage(ws, std::move(message), type);
  }
  void handleConnectionClosed(const drogon::WebSocketConnectionPtr& ws) override {
    wsHandleClosed(ws);
  }
  WS_PATH_LIST_BEGIN
  WS_PATH_ADD("/v1/responses", drogon::Get);
  WS_PATH_LIST_END
};

} // namespace
} // namespace mr
