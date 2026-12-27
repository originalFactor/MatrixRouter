#include "matrixrouter/execution/stream_sink.h"

#include <algorithm>
#include <chrono>

#include "matrixrouter/core/util.h"

namespace mr {

BoundedStreamQueue::BoundedStreamQueue(size_t maxBytes, size_t maxChunks)
    : maxBytes_(maxBytes), maxChunks_(maxChunks) {}

bool BoundedStreamQueue::push(const std::string& data) {
  std::function<void()> cb;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (consumerClosed_ || aborted_) return false;
    if (data.size() > maxBytes_) return false;
    while (!consumerClosed_ && !aborted_ &&
           (bytes_ + data.size() > maxBytes_ || queue_.size() >= maxChunks_)) {
      if (pushDeadlineMs_ > 0) {
        int64_t remaining = pushDeadlineMs_ - steadyNowMs();
        if (remaining <= 0) {
          consumerClosed_ = true;
          aborted_ = true;
          queue_.clear();
          bytes_ = 0;
          break;
        }
        cv_.wait_for(lock, std::chrono::milliseconds(std::min<int64_t>(50, remaining)));
      } else {
        cv_.wait_for(lock, std::chrono::milliseconds(50));
      }
      if (!consumerClosed_ && !aborted_ && livenessCheck_ && !livenessCheck_()) {
        consumerClosed_ = true;
        aborted_ = true;
        queue_.clear();
        bytes_ = 0;
      }
    }
    if (consumerClosed_ || aborted_) return false;
    if (!data.empty()) {
      queue_.push_back(data);
      bytes_ += data.size();
    }
    cb = onData_;
  }
  if (cb) cb();
  return true;
}

void BoundedStreamQueue::finish() {
  std::function<void()> cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    finished_ = true;
    cb = onData_;
  }
  cv_.notify_all();
  if (cb) cb();
}

void BoundedStreamQueue::abort() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    aborted_ = true;
    queue_.clear();
    bytes_ = 0;
  }
  cv_.notify_all();
}

bool BoundedStreamQueue::isClosed() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return consumerClosed_ || aborted_;
}

bool BoundedStreamQueue::pop(std::string& out) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (queue_.empty()) return false;
  out = std::move(queue_.front());
  queue_.pop_front();
  bytes_ -= out.size();
  cv_.notify_all();
  return true;
}

bool BoundedStreamQueue::finished() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return finished_;
}

bool BoundedStreamQueue::aborted() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return aborted_;
}

bool BoundedStreamQueue::consumerClosed() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return consumerClosed_;
}

size_t BoundedStreamQueue::queuedBytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return bytes_;
}

size_t BoundedStreamQueue::queuedChunks() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return queue_.size();
}

void BoundedStreamQueue::closeConsumer() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    consumerClosed_ = true;
    aborted_ = true;
    queue_.clear();
    bytes_ = 0;
  }
  cv_.notify_all();
}

void BoundedStreamQueue::setOnDataAvailable(std::function<void()> callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  onData_ = std::move(callback);
}

void BoundedStreamQueue::setLivenessCheck(std::function<bool()> check) {
  std::lock_guard<std::mutex> lock(mutex_);
  livenessCheck_ = std::move(check);
}

void BoundedStreamQueue::setPushDeadlineMs(int64_t deadlineMs) {
  std::lock_guard<std::mutex> lock(mutex_);
  pushDeadlineMs_ = deadlineMs;
}

} // namespace mr
