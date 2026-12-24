#include "matrixrouter/mail/service.h"

#include <algorithm>
#include <utility>

#include "app/log.h"
#include "matrixrouter/core/util.h"
#include "matrixrouter/mail/mime.h"

namespace mr {

MailService::MailService(MailConfigProvider configProvider, MailServiceOptions options)
    : MailService(std::move(configProvider),
                  [](const SmtpConfig& cfg, const std::string& recipient,
                     const std::string& mime, std::atomic<bool>* abortFlag) {
                    return sendSmtpMessage(cfg, recipient, mime, abortFlag);
                  },
                  options, true) {}

MailService::MailService(MailConfigProvider configProvider, SmtpSendFunction sender,
                         MailServiceOptions options, bool autoStart)
    : configProvider_(std::move(configProvider)),
      sender_(std::move(sender)),
      options_(options) {
  if (options_.queueCapacity == 0) options_.queueCapacity = 1;
  if (options_.maxAttempts < 1) options_.maxAttempts = 1;
  if (options_.shutdownDrainMs < 0) options_.shutdownDrainMs = 0;
  if (autoStart) start();
}

MailService::~MailService() { shutdown(); }

void MailService::start() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (started_) return;
  startLocked();
}

void MailService::startLocked() {
  started_ = true;
  accepting_ = true;
  stopRequested_ = false;
  hardAbort_ = false;
  abortCurrent_.store(false);
  worker_ = std::thread([this]() { workerLoop(); });
}

void MailService::setStats(std::function<void(Stats&)> fn) {
  std::lock_guard<std::mutex> lock(mutex_);
  fn(stats_);
}

MailService::Stats MailService::stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_;
}

size_t MailService::queuedCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return queue_.size();
}

bool MailService::enqueue(Job job, std::string* error) {
  bool full = false;
  bool notRunning = false;
  size_t qsize = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || !accepting_ || stopRequested_) {
      notRunning = true;
    } else if (queue_.size() >= options_.queueCapacity) {
      stats_.rejected++;
      full = true;
      qsize = queue_.size();
    } else {
      queue_.push_back(std::move(job));
      stats_.queued++;
    }
  }
  if (notRunning) {
    if (error) *error = "Mail service is not accepting messages";
    return false;
  }
  if (full) {
    if (error) {
      *error = "Mail queue is full (capacity " + std::to_string(options_.queueCapacity) + ")";
    }
    logWarn("mail queue full (size=" + std::to_string(qsize) +
            "); rejecting message (fail-closed)");
    return false;
  }
  cv_.notify_one();
  return true;
}

void MailService::discardQueueLocked() {
  while (!queue_.empty()) {
    queue_.pop_front();
    stats_.dropped++;
  }
}

bool MailService::send(const std::string& to, const std::string& subject,
                       const std::string& textBody, const std::string& htmlBody,
                       std::string* error) {
  SmtpConfig cfg;
  try {
    cfg = configProvider_();
  } catch (const std::exception& e) {
    if (error) *error = "SMTP configuration is unavailable";
    logWarn(std::string("mail config error: ") + sanitizeForLog(e.what(), 200));
    return false;
  }
  if (!cfg.enabled) {
    if (error) *error = "SMTP is not enabled";
    return false;
  }
  MailEnvelope env;
  env.to = trim(to);
  env.subject = subject;
  env.textBody = textBody;
  env.htmlBody = htmlBody;
  MimeBuildOptions build;
  build.fromAddress = cfg.fromAddress;
  build.fromDisplayName = cfg.fromDisplayName;
  build.replyTo = cfg.replyTo;
  std::string mime;
  try {
    if (!isValidEmailAddress(env.to)) throw MailFormatError("invalid recipient address");
    mime = buildMimeMessage(env, build);
  } catch (const MailFormatError& e) {
    if (error) *error = std::string("Invalid mail message: ") + e.what();
    return false;
  } catch (const std::exception&) {
    if (error) *error = "Failed to build mail message";
    return false;
  }
  Job job;
  job.cfg = std::move(cfg);
  job.recipient = env.to;
  job.mime = std::move(mime);
  job.maxAttempts = options_.maxAttempts;
  return enqueue(std::move(job), error);
}

bool MailService::sendTest(const std::string& to, const std::string& subject,
                           const std::string& textBody, const std::string& htmlBody,
                           TestCallback onDone, std::string* error) {
  SmtpConfig cfg;
  try {
    cfg = configProvider_();
  } catch (const std::exception& e) {
    if (error) *error = "SMTP configuration is unavailable";
    logWarn(std::string("mail config error: ") + sanitizeForLog(e.what(), 200));
    return false;
  }
  if (cfg.host.empty() || cfg.fromAddress.empty()) {
    if (error) *error = "SMTP host and sender address must be configured first";
    return false;
  }
  MailEnvelope env;
  env.to = trim(to);
  env.subject = subject;
  env.textBody = textBody;
  env.htmlBody = htmlBody;
  MimeBuildOptions build;
  build.fromAddress = cfg.fromAddress;
  build.fromDisplayName = cfg.fromDisplayName;
  build.replyTo = cfg.replyTo;
  std::string mime;
  try {
    if (!isValidEmailAddress(env.to)) throw MailFormatError("invalid recipient address");
    mime = buildMimeMessage(env, build);
  } catch (const MailFormatError& e) {
    if (error) *error = std::string("Invalid mail message: ") + e.what();
    return false;
  } catch (const std::exception&) {
    if (error) *error = "Failed to build mail message";
    return false;
  }
  Job job;
  job.cfg = std::move(cfg);
  job.recipient = env.to;
  job.mime = std::move(mime);
  job.maxAttempts = 1;
  job.onDone = std::move(onDone);
  job.isTest = true;
  return enqueue(std::move(job), error);
}

void MailService::runJob(Job& job, int maxAttempts) {
  MailSendResult result;
  int attempts = std::max(1, maxAttempts);
  auto invokeCallback = [&](const MailSendResult& r) {
    if (!job.onDone) return;
    auto cb = job.onDone;
    job.onDone = nullptr;
    try {
      cb(r);
    } catch (const std::exception& e) {
      logWarn(std::string("mail callback error: ") + sanitizeForLog(e.what(), 160));
    } catch (...) {
      logWarn("mail callback error");
    }
  };
  for (int attempt = 1; attempt <= attempts; ++attempt) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (hardAbort_) {
        stats_.dropped++;
        logWarn("mail job dropped during shutdown");
        return;
      }
    }
    abortCurrent_.store(false);
    try {
      result = sender_(job.cfg, job.recipient, job.mime, &abortCurrent_);
    } catch (const std::exception& e) {
      result = MailSendResult();
      result.kind = SmtpFailureKind::Unknown;
      result.message = std::string("Mail transport error: ") + sanitizeForLog(e.what(), 160);
    } catch (...) {
      result = MailSendResult();
      result.kind = SmtpFailureKind::Unknown;
      result.message = "Mail transport error";
    }
    if (result.ok) {
      setStats([](Stats& s) { s.sent++; });
      if (job.isTest) logInfo("SMTP test message accepted");
      invokeCallback(result);
      return;
    }
    bool aborted = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (hardAbort_ || abortCurrent_.load()) {
        stats_.dropped++;
        aborted = true;
      }
    }
    if (aborted) {
      logWarn("mail job aborted during shutdown");
      MailSendResult abortedResult = result;
      abortedResult.ok = false;
      abortedResult.message = "SMTP transfer aborted during shutdown";
      invokeCallback(abortedResult);
      return;
    }
    if (attempt >= attempts) break;
    // Exponential backoff: base, 2*base, 4*base, ... capped by the shutdown
    // drain deadline when shutting down. The wait is interruptible.
    int64_t delayMs = static_cast<int64_t>(options_.retryBaseDelayMs) * (int64_t(1) << (attempt - 1));
    if (delayMs < 0) delayMs = 0;
    auto wakeAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(delayMs);
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
      if (hardAbort_) {
        stats_.dropped++;
        logWarn("mail retry aborted during shutdown");
        return;
      }
      auto now = std::chrono::steady_clock::now();
      if (stopRequested_ && drainDeadline_ <= now) {
        stats_.dropped++;
        logWarn("mail retry discarded at shutdown deadline");
        return;
      }
      auto until = wakeAt;
      if (stopRequested_ && drainDeadline_ < until) until = drainDeadline_;
      if (now >= until) break;
      cv_.wait_until(lock, until);
    }
  }
  setStats([](Stats& s) { s.failed++; });
  logWarn(std::string("mail send failed after ") + std::to_string(attempts) +
          " attempt(s) [" + smtpFailureKindName(result.kind) + "]: " +
          sanitizeForLog(result.message, 240));
  invokeCallback(result);
}

void MailService::workerLoop() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this]() { return !queue_.empty() || stopRequested_; });
      if (queue_.empty()) {
        if (stopRequested_) break;
        continue;
      }
      if (hardAbort_) {
        discardQueueLocked();
        break;
      }
      job = std::move(queue_.front());
      queue_.pop_front();
      active_++;
    }
    runJob(job, job.maxAttempts);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (active_ > 0) active_--;
      if (stopRequested_ && queue_.empty() && active_ == 0) cv_.notify_all();
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (hardAbort_) {
        discardQueueLocked();
        break;
      }
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    active_ = 0;
    cv_.notify_all();
  }
}

void MailService::shutdown() {
  std::unique_lock<std::mutex> lock(mutex_);
  if (!started_) return;
  if (!worker_.joinable()) return;
  accepting_ = false;
  if (!stopRequested_) {
    stopRequested_ = true;
    drainDeadline_ =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(options_.shutdownDrainMs);
    cv_.notify_all();
  }
  bool drained = cv_.wait_until(lock, drainDeadline_, [this]() {
    return queue_.empty() && active_ == 0;
  });
  if (!drained) {
    hardAbort_ = true;
    abortCurrent_.store(true);
    discardQueueLocked();
    cv_.notify_all();
  }
  lock.unlock();
  if (worker_.joinable()) {
    // Wait for the current transfer to observe the abort flag and unwind. The
    // libcurl progress callback returns non-zero on abort, so this cannot hang
    // on a live network socket.
    worker_.join();
  }
  lock.lock();
  hardAbort_ = false;
  abortCurrent_.store(false);
}

} // namespace mr
