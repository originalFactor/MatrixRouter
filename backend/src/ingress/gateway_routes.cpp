#include "ingress/gateway_routes.h"

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

#include <drogon/drogon.h>
#include <trantor/net/EventLoop.h>
#include <trantor/net/TcpConnection.h>

#include "app/app_state.h"
#include "app/log.h"
#include "ingress/http_helpers.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/execution/stream_sink.h"
#include "matrixrouter/protocol/normalized.h"
#include "matrixrouter/protocol/protocol.h"

namespace mr {
namespace {

size_t hexLength(size_t n) {
  char buf[32];
  return static_cast<size_t>(
      std::snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(n)));
}

// Bridges the bounded queue to a Drogon async HTTP stream. Runs on the Drogon
// IO loop. At most one SSE chunk is in flight in Trantor's connection buffer at
// a time; the next chunk is only submitted after the previous framed bytes have
// been written to the socket (TcpConnection::bytesSent).
class SseTransportSink : public std::enable_shared_from_this<SseTransportSink> {
 public:
  SseTransportSink(std::shared_ptr<BoundedStreamQueue> queue,
                   drogon::ResponseStreamPtr stream,
                   std::weak_ptr<trantor::TcpConnection> conn)
      : queue_(std::move(queue)), stream_(std::move(stream)), conn_(std::move(conn)) {
    if (auto c = conn_.lock()) loop_ = c->getLoop();
  }

  void start() {
    selfRef_ = shared_from_this();
    std::weak_ptr<SseTransportSink> weak = shared_from_this();
    queue_->setOnDataAvailable([weak]() {
      if (auto s = weak.lock()) s->schedulePump();
    });
    schedulePump();
  }

 private:
  void schedulePump() {
    bool expected = false;
    if (!pumpScheduled_.compare_exchange_strong(expected, true)) return;
    if (!loop_) {
      pumpScheduled_.store(false);
      closeNow();
      return;
    }
    std::weak_ptr<SseTransportSink> weak = shared_from_this();
    loop_->queueInLoop([weak]() {
      if (auto s = weak.lock()) {
        s->pumpScheduled_.store(false);
        s->pump();
      }
    });
  }

  void scheduleDelayed(double seconds) {
    if (timerPending_ || !loop_) return;
    timerPending_ = true;
    std::weak_ptr<SseTransportSink> weak = shared_from_this();
    loop_->runAfter(seconds, [weak]() {
      if (auto s = weak.lock()) {
        s->timerPending_ = false;
        s->pump();
      }
    });
  }

  void pump() {
    if (closed_) return;
    auto conn = conn_.lock();
    if (!conn || !conn->connected()) {
      closeNow();
      return;
    }
    if (inFlight_) {
      if (conn->bytesSent() < flushTarget_) {
        scheduleDelayed(0.005);
        return;
      }
      inFlight_ = false;
    }
    std::string chunk;
    if (queue_->pop(chunk)) {
      uint64_t base = conn->bytesSent();
      bool ok = stream_ && stream_->send(chunk);
      if (!ok) {
        closeNow();
        return;
      }
      flushTarget_ = base + chunk.size() + hexLength(chunk.size()) + 4;
      inFlight_ = true;
      scheduleDelayed(0.001);
      return;
    }
    if (queue_->consumerClosed() || queue_->aborted()) {
      closeNow();
      return;
    }
    if (queue_->finished()) {
      closed_ = true;
      if (stream_) {
        stream_->close();
        stream_.reset();
      }
      auto keepAlive = std::move(selfRef_);
    }
  }

  void closeNow() {
    if (closed_) return;
    closed_ = true;
    queue_->closeConsumer();
    if (stream_) {
      stream_->close();
      stream_.reset();
    }
    auto keepAlive = std::move(selfRef_);
  }

  std::shared_ptr<BoundedStreamQueue> queue_;
  drogon::ResponseStreamPtr stream_;
  std::weak_ptr<trantor::TcpConnection> conn_;
  trantor::EventLoop* loop_ = nullptr;
  std::shared_ptr<SseTransportSink> selfRef_;
  std::atomic<bool> pumpScheduled_{false};
  bool timerPending_ = false;
  bool inFlight_ = false;
  bool closed_ = false;
  uint64_t flushTarget_ = 0;
};

drogon::HttpResponsePtr makeHttpResultResponse(HttpResult&& result) {
  auto resp = drogon::HttpResponse::newHttpResponse();
  resp->setStatusCode(static_cast<drogon::HttpStatusCode>(result.status));
  if (result.contentType == "application/json") {
    resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
  } else if (!result.contentType.empty()) {
    resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, result.contentType.c_str());
  }
  for (const auto& kv : result.headers) {
    if (toLower(kv.first) == "content-type") continue;
    resp->addHeader(kv.first, kv.second);
  }
  resp->setBody(result.body);
  return resp;
}

void handleGatewayHttp(Protocol protocol, const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
  AppState& state = appState();
  auto cb = std::make_shared<std::function<void(const drogon::HttpResponsePtr&)>>(
      std::move(callback));

  std::string body = bodyString(req);
  if (body.size() > state.cfg.gateway.max_request_bytes) {
    std::string proto = protocolName(protocol);
    auto resp = jsonResponse(413, protocolErrorBody(proto, 413, "Request body too large",
                                                    "request_too_large"));
    (*cb)(resp);
    return;
  }

  GatewayRequest greq;
  greq.protocol = protocol;
  greq.body = std::move(body);
  greq.headers = lowerHeaders(req);
  greq.wsFrames = false;
  std::weak_ptr<trantor::TcpConnection> weakConn = req->getConnectionPtr();
  greq.clientAlive = [weakConn]() {
    auto c = weakConn.lock();
    return c && c->connected();
  };

  const size_t maxBuffer = state.cfg.gateway.max_buffer_bytes;
  const size_t maxChunks = static_cast<size_t>(std::max(1, state.cfg.gateway.max_sse_queue_chunks));

  StartStreamFn startStream = [cb, weakConn, maxBuffer, maxChunks](
                                  int status, const std::map<std::string, std::string>& headers)
      -> std::shared_ptr<StreamSink> {
    auto queue = std::make_shared<BoundedStreamQueue>(maxBuffer, maxChunks);
    queue->setLivenessCheck([weakConn]() {
      auto c = weakConn.lock();
      return c && c->connected();
    });
    auto resp = drogon::HttpResponse::newAsyncStreamResponse(
        [queue, weakConn](drogon::ResponseStreamPtr stream) {
          if (!stream) {
            queue->closeConsumer();
            return;
          }
          auto sink = std::make_shared<SseTransportSink>(queue, std::move(stream), weakConn);
          sink->start();
        },
        true);
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(status));
    for (const auto& kv : headers) {
      if (toLower(kv.first) == "content-type") {
        resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, kv.second.c_str());
      } else {
        resp->addHeader(kv.first, kv.second);
      }
    }
    (*cb)(resp);
    return queue;
  };

  FinishHttpFn finish = [cb](HttpResult&& result) {
    (*cb)(makeHttpResultResponse(std::move(result)));
  };

  AppState* st = &state;
  bool submitted = state.pool->submit(
      [st, greq = std::move(greq), startStream, finish]() mutable {
        st->executor->execute(greq, startStream, finish);
      });
  if (!submitted) {
    std::string proto = protocolName(protocol);
    HttpResult hr;
    hr.status = 503;
    hr.contentType = "application/json";
    hr.body = protocolErrorBody(proto, 503, "Gateway is shutting down", "shutting_down");
    (*cb)(makeHttpResultResponse(std::move(hr)));
  }
}

void registerModelsRoute() {
  drogon::app().registerHandler(
      "/v1/models",
      [](const drogon::HttpRequestPtr& req,
         std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
        AppState& state = appState();
        auto headers = lowerHeaders(req);
        AuthResult auth = state.executor->authenticateHeaders(headers);
        if (!auth.ok) {
          (*std::make_shared<std::function<void(const drogon::HttpResponsePtr&)>>(
              std::move(callback)))(jsonResponse(
              auth.status, protocolErrorBody("openai_chat", auth.status, auth.message, auth.code)));
          return;
        }
        auto cb = std::make_shared<std::function<void(const drogon::HttpResponsePtr&)>>(
            std::move(callback));
        if (!state.pool->submit([cb, &state] {
          try {
            Json::Value root(Json::objectValue);
            root["object"] = "list";
            Json::Value data(Json::arrayValue);
            int64_t created = nowMs() / 1000;
            for (const auto& model : state.executor->listModels()) {
              Json::Value m(Json::objectValue);
              m["id"] = model;
              m["object"] = "model";
              m["created"] = static_cast<Json::Int64>(created);
              m["owned_by"] = "matrixrouter";
              data.append(m);
            }
            root["data"] = data;
            (*cb)(jsonResponse(200, root));
          } catch (...) {
            (*cb)(jsonResponse(500, protocolErrorBody("openai_chat", 500, "Internal error", "internal_error")));
          }
        })) {
          (*cb)(jsonResponse(503, protocolErrorBody("openai_chat", 503, "Gateway unavailable", "unavailable")));
        }
      },
      {drogon::Get});
}

void registerHealthRoute() {
  drogon::app().registerHandler(
      "/health",
      [](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        AppState& state = appState();
        Json::Value root(Json::objectValue);
        root["status"] = "ok";
        root["version"] = "0.1.0";
        root["time"] = nowIso();
        root["plugins_loaded"] = state.plugins->hasPlugins();
        cb(jsonResponse(200, root));
      },
      {drogon::Get});
}

} // namespace

void registerGatewayRoutes() {
  auto post = [](Protocol p) {
    return [p](const drogon::HttpRequestPtr& req,
               std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
      handleGatewayHttp(p, req, std::move(callback));
    };
  };
  drogon::app().registerHandler("/v1/chat/completions", post(Protocol::OpenAIChat), {drogon::Post});
  drogon::app().registerHandler("/v1/responses", post(Protocol::OpenAIResponses), {drogon::Post});
  drogon::app().registerHandler("/v1/messages", post(Protocol::AnthropicMessages),
                                {drogon::Post});
  registerModelsRoute();
  registerHealthRoute();
}

} // namespace mr
