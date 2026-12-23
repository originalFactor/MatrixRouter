#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace mr {

// Blocking producer / non-blocking consumer bounded queue used between a
// worker thread reading upstream and the Drogon IO thread writing downstream.
class StreamSink {
 public:
  virtual ~StreamSink() = default;
  // Blocks while the queue is full. Returns false if the client is gone.
  virtual bool push(const std::string& data) = 0;
  // Marks the stream complete (consumer drains remaining chunks then closes).
  virtual void finish() = 0;
  // Aborts the stream and discards queued data.
  virtual void abort() = 0;
  virtual bool isClosed() const = 0;
};

class BoundedStreamQueue : public StreamSink, public std::enable_shared_from_this<BoundedStreamQueue> {
 public:
  BoundedStreamQueue(size_t maxBytes, size_t maxChunks);

  bool push(const std::string& data) override;
  void finish() override;
  void abort() override;
  bool isClosed() const override;

  // Consumer side (IO thread).
  bool pop(std::string& out);
  bool finished() const;
  bool aborted() const;
  bool consumerClosed() const;
  size_t queuedBytes() const;
  size_t queuedChunks() const;
  void closeConsumer();
  void setOnDataAvailable(std::function<void()> callback);
  // Optional liveness probe checked while a producer is blocked on a full queue.
  void setLivenessCheck(std::function<bool()> check);
  // Absolute monotonic deadline (nowMs()) after which a blocked push() gives up
  // and returns false. 0 disables the deadline.
  void setPushDeadlineMs(int64_t deadlineMs);

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::string> queue_;
  size_t bytes_ = 0;
  size_t maxBytes_;
  size_t maxChunks_;
  bool finished_ = false;
  bool aborted_ = false;
  bool consumerClosed_ = false;
  int64_t pushDeadlineMs_ = 0;
  std::function<void()> onData_;
  std::function<bool()> livenessCheck_;
};

} // namespace mr
