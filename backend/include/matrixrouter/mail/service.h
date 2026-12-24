#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "matrixrouter/mail/smtp.h"

namespace mr {

struct MailServiceOptions {
  size_t queueCapacity = 128;
  int maxAttempts = 3;
  int retryBaseDelayMs = 1000;
  int shutdownDrainMs = 2000;
};

using MailConfigProvider = std::function<SmtpConfig()>;
using SmtpSendFunction = std::function<MailSendResult(const SmtpConfig& cfg,
                                                      const std::string& recipient,
                                                      const std::string& mimeMessage,
                                                      std::atomic<bool>* abortFlag)>;

class MailService {
 public:
  struct Stats {
    uint64_t queued = 0;
    uint64_t sent = 0;
    uint64_t failed = 0;
    uint64_t rejected = 0;
    uint64_t dropped = 0;
  };

  using TestCallback = std::function<void(const MailSendResult&)>;

  explicit MailService(MailConfigProvider configProvider, MailServiceOptions options = {});
  MailService(MailConfigProvider configProvider, SmtpSendFunction sender,
              MailServiceOptions options = {}, bool autoStart = true);
  ~MailService();
  MailService(const MailService&) = delete;
  MailService& operator=(const MailService&) = delete;

  void start();
  // Stops accepting new jobs, drains queued work up to shutdownDrainMs, then
  // aborts the in-flight transfer and drops remaining jobs with a log entry.
  // Idempotent and safe to call from shutdown paths.
  void shutdown();

  // Non-blocking enqueue. Returns false with a readable error when SMTP is
  // disabled/unconfigured, headers are invalid, or the bounded queue is full.
  bool send(const std::string& to, const std::string& subject, const std::string& textBody,
            const std::string& htmlBody, std::string* error = nullptr);

  // Same queue but single-attempt so admin test-mail API can report the exact
  // failure category. The callback runs on the mail worker thread.
  bool sendTest(const std::string& to, const std::string& subject, const std::string& textBody,
                const std::string& htmlBody, TestCallback onDone, std::string* error = nullptr);

  Stats stats() const;
  size_t queuedCount() const;

 private:
  struct Job {
    SmtpConfig cfg;
    std::string recipient;
    std::string mime;
    int maxAttempts = 1;
    TestCallback onDone;
    bool isTest = false;
  };

  void startLocked();
  bool enqueue(Job job, std::string* error);
  void workerLoop();
  void runJob(Job& job, int maxAttempts);
  void setStats(std::function<void(Stats&)> fn);
  void discardQueueLocked();

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Job> queue_;
  std::thread worker_;
  bool started_ = false;
  bool accepting_ = false;
  bool stopRequested_ = false;
  bool hardAbort_ = false;
  std::chrono::steady_clock::time_point drainDeadline_{};
  size_t active_ = 0;
  std::atomic<bool> abortCurrent_{false};

  MailConfigProvider configProvider_;
  SmtpSendFunction sender_;
  MailServiceOptions options_;
  Stats stats_;
};

} // namespace mr
