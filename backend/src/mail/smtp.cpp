#include "matrixrouter/mail/smtp.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string>

#include <curl/curl.h>

#include "matrixrouter/core/util.h"
#include "matrixrouter/mail/mime.h"

namespace mr {
namespace {

void ensureCurlGlobalInit() {
  static std::once_flag once;
  std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct UploadState {
  const std::string* data = nullptr;
  size_t offset = 0;
};

size_t readCallback(char* buffer, size_t size, size_t nitems, void* userdata) {
  auto* state = static_cast<UploadState*>(userdata);
  if (!state || !state->data || size == 0 || nitems == 0) return 0;
  size_t capacity = size * nitems;
  size_t remaining = state->data->size() - state->offset;
  size_t n = std::min(capacity, remaining);
  if (n > 0) {
    std::memcpy(buffer, state->data->data() + state->offset, n);
    state->offset += n;
  }
  return n;
}

int xferInfoCallback(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto* abortFlag = static_cast<std::atomic<bool>*>(clientp);
  if (abortFlag && abortFlag->load()) return 1; // abort transfer
  return 0;
}

bool containsAny(const std::string& haystack, std::initializer_list<const char*> needles) {
  for (const char* needle : needles) {
    if (haystack.find(needle) != std::string::npos) return true;
  }
  return false;
}

std::string sanitizeDetail(const std::string& detail, const SmtpConfig& cfg) {
  std::string out = detail;
  if (!cfg.password.empty()) {
    size_t pos = 0;
    while ((pos = out.find(cfg.password, pos)) != std::string::npos) {
      out.replace(pos, cfg.password.size(), "***");
      pos += 3;
    }
  }
  out = trim(out);
  if (out.empty()) return out;
  return sanitizeForLog(out, 240);
}

} // namespace

const char* smtpFailureKindName(SmtpFailureKind kind) {
  switch (kind) {
    case SmtpFailureKind::None: return "none";
    case SmtpFailureKind::Connection: return "connection";
    case SmtpFailureKind::Tls: return "tls";
    case SmtpFailureKind::Auth: return "auth";
    case SmtpFailureKind::Rejected: return "rejected";
    case SmtpFailureKind::Config: return "config";
    case SmtpFailureKind::Unknown:
    default: return "unknown";
  }
}

SmtpFailureKind classifySmtpFailure(long curlCode, const std::string& errorText) {
  std::string text = toLower(errorText);
  switch (curlCode) {
    case CURLE_LOGIN_DENIED:
    case CURLE_AUTH_ERROR:
      return SmtpFailureKind::Auth;
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_USE_SSL_FAILED:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CIPHER:
    case CURLE_SSL_ISSUER_ERROR:
    case CURLE_SSL_INVALIDCERTSTATUS:
      return SmtpFailureKind::Tls;
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_GOT_NOTHING:
      return SmtpFailureKind::Connection;
    case CURLE_URL_MALFORMAT:
    case CURLE_UNSUPPORTED_PROTOCOL:
      return SmtpFailureKind::Config;
    default:
      break;
  }
  if (containsAny(text, {"starttls", "ssl_connect", "ssl connect", "certificate", "self-signed",
                         "self signed", "tls handshake", "peer verification", "ssl peer",
                         "ssl_write", "ssl_read"})) {
    return SmtpFailureKind::Tls;
  }
  if (containsAny(text, {"535", "530", "authentication failed", "auth failed", "login denied",
                         "invalid credentials", "auth_error", "authentication"})) {
    return SmtpFailureKind::Auth;
  }
  if (containsAny(text, {"550", "551", "552", "553", "554", "rejected", "recipient refused",
                         "relay denied", "rcpt", "mail from"})) {
    return SmtpFailureKind::Rejected;
  }
  if (curlCode == CURLE_SEND_ERROR || curlCode == CURLE_RECV_ERROR ||
      curlCode == CURLE_UPLOAD_FAILED || curlCode == CURLE_REMOTE_ACCESS_DENIED ||
      curlCode == CURLE_WEIRD_SERVER_REPLY || curlCode == CURLE_SEND_FAIL_REWIND) {
    return SmtpFailureKind::Rejected;
  }
  if (containsAny(text, {"resolve", "connect", "timed out", "timeout", "network"})) {
    return SmtpFailureKind::Connection;
  }
  return SmtpFailureKind::Unknown;
}

MailSendResult sendSmtpMessage(const SmtpConfig& cfg, const std::string& recipient,
                               const std::string& mimeMessage,
                               std::atomic<bool>* abortFlag) {
  ensureCurlGlobalInit();
  MailSendResult result;
  if (cfg.host.empty() || cfg.port < 1 || cfg.port > 65535 ||
      (cfg.security != "none" && cfg.security != "starttls" && cfg.security != "ssl")) {
    result.kind = SmtpFailureKind::Config;
    result.message = "Invalid SMTP configuration";
    return result;
  }
  if (!isValidEmailAddress(cfg.fromAddress)) {
    result.kind = SmtpFailureKind::Config;
    result.message = "Invalid SMTP sender address";
    return result;
  }
  std::string to = trim(recipient);
  if (!isValidEmailAddress(to)) {
    result.kind = SmtpFailureKind::Config;
    result.message = "Invalid SMTP recipient address";
    return result;
  }

  CURL* curl = curl_easy_init();
  if (!curl) {
    result.kind = SmtpFailureKind::Unknown;
    result.message = "Failed to initialise SMTP client";
    return result;
  }

  char errorBuffer[CURL_ERROR_SIZE];
  errorBuffer[0] = '\0';

  std::string scheme = cfg.security == "ssl" ? "smtps://" : "smtp://";
  std::string url = scheme + cfg.host + ":" + std::to_string(cfg.port);
  std::string mailFrom = "<" + trim(cfg.fromAddress) + ">";
  curl_slist* rcpt = curl_slist_append(nullptr, ("<" + to + ">").c_str());

  curl_blob caBlob{};
  UploadState upload;
  upload.data = &mimeMessage;
  upload.offset = 0;

  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errorBuffer);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(cfg.connectTimeoutMs));
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(cfg.sendTimeoutMs));
  // Certificate verification is on by default. An administrator can either
  // provide a custom CA PEM (verification stays on) or explicitly opt in to
  // skipping verification; the latter is warned about in the admin UI.
  if (cfg.insecureSkipTlsVerify) {
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
  } else {
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    if (!cfg.caCertificatePem.empty()) {
      caBlob.data = const_cast<char*>(cfg.caCertificatePem.data());
      caBlob.len = cfg.caCertificatePem.size();
      caBlob.flags = CURL_BLOB_NOCOPY;
      curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &caBlob);
    } else if (!cfg.caBundlePath.empty()) {
      curl_easy_setopt(curl, CURLOPT_CAINFO, cfg.caBundlePath.c_str());
    }
  }
  if (cfg.security == "starttls") {
    curl_easy_setopt(curl, CURLOPT_USE_SSL, static_cast<long>(CURLUSESSL_ALL));
  }
  if (!cfg.username.empty()) {
    curl_easy_setopt(curl, CURLOPT_USERNAME, cfg.username.c_str());
    curl_easy_setopt(curl, CURLOPT_PASSWORD, cfg.password.c_str());
    // Leave login options at libcurl's default so PLAIN/LOGIN are negotiated
    // automatically. XOAUTH2 is intentionally not enabled in this release.
  }
  curl_easy_setopt(curl, CURLOPT_MAIL_FROM, mailFrom.c_str());
  curl_easy_setopt(curl, CURLOPT_MAIL_RCPT, rcpt);
  curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
  curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE,
                   static_cast<curl_off_t>(mimeMessage.size()));
  curl_easy_setopt(curl, CURLOPT_READFUNCTION, readCallback);
  curl_easy_setopt(curl, CURLOPT_READDATA, &upload);
  if (abortFlag) {
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferInfoCallback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, abortFlag);
  }

  CURLcode code = curl_easy_perform(curl);
  long responseCode = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &responseCode);
  std::string errorDetail = errorBuffer[0] ? std::string(errorBuffer)
                                           : std::string(curl_easy_strerror(code));
  curl_slist_free_all(rcpt);
  curl_easy_cleanup(curl);

  result.curlCode = static_cast<long>(code);
  if (code == CURLE_OK) {
    result.ok = true;
    result.kind = SmtpFailureKind::None;
    result.message = "SMTP message accepted";
    return result;
  }
  if (abortFlag && abortFlag->load()) {
    result.kind = SmtpFailureKind::Connection;
    result.message = "SMTP transfer aborted during shutdown";
    return result;
  }
  result.kind = classifySmtpFailure(static_cast<long>(code), errorDetail);
  std::string safe = sanitizeDetail(errorDetail, cfg);
  if (safe.empty()) safe = "curl error " + std::to_string(static_cast<long>(code));
  switch (result.kind) {
    case SmtpFailureKind::Connection:
      result.message = "SMTP connection failed: " + safe;
      break;
    case SmtpFailureKind::Tls:
      result.message = "SMTP TLS verification/handshake failed: " + safe;
      break;
    case SmtpFailureKind::Auth:
      result.message = "SMTP authentication failed: " + safe;
      break;
    case SmtpFailureKind::Rejected:
      result.message = "SMTP message rejected by server: " + safe;
      break;
    case SmtpFailureKind::Config:
      result.message = "SMTP configuration error: " + safe;
      break;
    default:
      result.message = "SMTP send failed: " + safe;
      break;
  }
  (void)responseCode;
  return result;
}

} // namespace mr
