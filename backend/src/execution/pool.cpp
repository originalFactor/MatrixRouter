#include "matrixrouter/execution/pool.h"

#include <exception>

#include "app/log.h"

namespace mr {

WorkerPool::WorkerPool(int threads) {
  if (threads < 1) threads = 1;
  for (int i = 0; i < threads; ++i) {
    threads_.emplace_back([this]() { workerLoop(); });
  }
}

WorkerPool::~WorkerPool() { shutdown(); }

bool WorkerPool::submit(std::function<void()> task) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!accepting_ || stopping_) return false;
    queue_.push(std::move(task));
  }
  cv_.notify_one();
  return true;
}

void WorkerPool::stopAccepting() {
  std::lock_guard<std::mutex> lock(mutex_);
  accepting_ = false;
}

void WorkerPool::waitIdle() {
  std::unique_lock<std::mutex> lock(mutex_);
  idleCv_.wait(lock, [this]() { return queue_.empty() && active_ == 0; });
}

void WorkerPool::shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    accepting_ = false;
    if (stopping_) return;
    stopping_ = true;
  }
  cv_.notify_all();
  for (auto& t : threads_) {
    if (t.joinable()) t.join();
  }
  threads_.clear();
}

size_t WorkerPool::activeTasks() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return active_;
}

void WorkerPool::workerLoop() {
  while (true) {
    std::function<void()> task;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
      if (stopping_ && queue_.empty()) return;
      task = std::move(queue_.front());
      queue_.pop();
      active_++;
    }
    try {
      task();
    } catch (const std::exception& e) {
      logError(std::string("worker task exception: ") + e.what());
    } catch (...) {
      logError("worker task exception: unknown exception");
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      active_--;
      if (queue_.empty() && active_ == 0) idleCv_.notify_all();
    }
  }
}

} // namespace mr
