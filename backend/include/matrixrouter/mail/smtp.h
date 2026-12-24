#pragma once

#include <atomic>
#include <string>

#include "matrixrouter/core/settings.h"

namespace mr {

enum class SmtpFailureKind {
  None,
  Connection,
  Tls,
  Auth,
  Rejected,
  Config,
  Unknown,
};

const char* smtpFailureKindName(SmtpFailureKind kind);

struct MailSendResult {
  bool ok = false;
  SmtpFailureKind kind = SmtpFailureKind::Unknown;
  std::string message;
  long curlCode = 0;
};

// Maps a libcurl result code + error buffer text to a user-facing failure
// category. Never includes credentials.
SmtpFailureKind classifySmtpFailure(long curlCode, const std::string& errorText);

// Blocking SMTP send via libcurl (OpenSSL backend). Callers must run this off
// request/IO threads (MailService owns a dedicated worker thread). TLS
// certificate verification is always enabled. AUTH PLAIN/LOGIN are negotiated
// by libcurl; XOAUTH2 negotiation is reserved for a future iteration.
MailSendResult sendSmtpMessage(const SmtpConfig& cfg, const std::string& recipient,
                               const std::string& mimeMessage,
                               std::atomic<bool>* abortFlag = nullptr);

} // namespace mr
