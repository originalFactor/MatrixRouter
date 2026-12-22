#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace mr {

class WorkerPool {
 public:
  explicit WorkerPool(int threads);
  ~WorkerPool();

  WorkerPool(const WorkerPool&) = delete;
  WorkerPool& operator=(const WorkerPool&) = delete;

  bool submit(std::function<void()> task);
  void stopAccepting();
  void waitIdle();
  void shutdown();
  size_t activeTasks() const;

 private:
  void workerLoop();

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable idleCv_;
  std::queue<std::function<void()>> queue_;
  std::vector<std::thread> threads_;
  bool accepting_ = true;
  bool stopping_ = false;
  size_t active_ = 0;
};

} // namespace mr
