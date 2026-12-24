#include "matrixrouter/mail/mime.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>

#include "matrixrouter/core/util.h"

namespace mr {
namespace {

bool isAsciiPrintable(const std::string& s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c > 0x7e) return false;
  }
  return true;
}

bool isSimpleDisplayName(const std::string& s) {
  if (s.empty()) return false;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == ' ' || c == '.' || c == '_' || c == '-') continue;
    return false;
  }
  return true;
}

std::string quoteDisplayName(const std::string& s) {
  std::string out = "\"";
  for (char c : s) {
    if (c == '\\' || c == '"') out.push_back('\\');
    out.push_back(c);
  }
  out.push_back('"');
  return out;
}

std::string formatRfc2822Date(int64_t ms) {
  if (ms == 0) ms = nowMs();
  std::time_t secs = static_cast<std::time_t>(ms / 1000);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &secs);
#else
  gmtime_r(&secs, &tm);
#endif
  static const char* kDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  int wday = tm.tm_wday;
  int mon = tm.tm_mon;
  if (wday < 0 || wday > 6) wday = 0;
  if (mon < 0 || mon > 11) mon = 0;
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d +0000", kDays[wday],
                tm.tm_mday, kMonths[mon], tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
  return std::string(buf);
}

std::vector<std::string> splitUtf8Chunks(const std::string& text, size_t maxBytes) {
  std::vector<std::string> chunks;
  std::string cur;
  size_t i = 0;
  while (i < text.size()) {
    unsigned char c = static_cast<unsigned char>(text[i]);
    size_t step = 1;
    if ((c & 0x80) == 0) step = 1;
    else if ((c & 0xE0) == 0xC0) step = 2;
    else if ((c & 0xF0) == 0xE0) step = 3;
    else if ((c & 0xF8) == 0xF0) step = 4;
    if (i + step > text.size()) step = text.size() - i;
    if (!cur.empty() && cur.size() + step > maxBytes) {
      chunks.push_back(cur);
      cur.clear();
    }
    cur.append(text, i, step);
    i += step;
  }
  if (!cur.empty()) chunks.push_back(cur);
  return chunks;
}

std::string base64SingleLine(const std::string& data) {
  return base64Encode(data);
}

} // namespace

std::string normalizeEmail(const std::string& raw) {
  return toLower(trim(raw));
}

bool hasHeaderInjectionChars(const std::string& value) {
  for (unsigned char c : value) {
    if (c == '\r' || c == '\n' || c == '\0' || c < 0x20 || c == 0x7f) return true;
  }
  return false;
}

void validateHeaderText(const std::string& value, const char* fieldName) {
  if (hasHeaderInjectionChars(value)) {
    throw MailFormatError(std::string(fieldName) + " contains control characters");
  }
}

bool isValidDomainName(const std::string& domain) {
  if (domain.empty() || domain.size() > 253) return false;
  if (domain.front() == '.' || domain.back() == '.') return false;
  if (domain.find("..") != std::string::npos) return false;
  int labels = 0;
  size_t start = 0;
  while (start <= domain.size()) {
    size_t dot = domain.find('.', start);
    if (dot == std::string::npos) dot = domain.size();
    std::string label = domain.substr(start, dot - start);
    if (label.empty() || label.size() > 63) return false;
    if (label.front() == '-' || label.back() == '-') return false;
    for (unsigned char c : label) {
      if (!(std::isalnum(c) || c == '-')) return false;
    }
    labels++;
    if (dot == domain.size()) break;
    start = dot + 1;
  }
  return labels >= 2;
}

bool isValidEmailAddress(const std::string& raw) {
  if (raw.empty() || raw.size() > 254) return false;
  if (hasHeaderInjectionChars(raw)) return false;
  for (unsigned char c : raw) {
    if (c == ' ' || c == '\t') return false;
  }
  size_t at = raw.find('@');
  if (at == std::string::npos || at == 0 || at + 1 >= raw.size()) return false;
  if (raw.find('@', at + 1) != std::string::npos) return false;
  std::string local = raw.substr(0, at);
  std::string domain = toLower(raw.substr(at + 1));
  if (local.size() > 64) return false;
  if (local.front() == '.' || local.back() == '.' || local.find("..") != std::string::npos) {
    return false;
  }
  static const std::string kAllowedLocal = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.!#$%&'*+/=?^_`{|}~-";
  for (char c : local) {
    if (kAllowedLocal.find(c) == std::string::npos) return false;
  }
  return isValidDomainName(domain);
}

std::string emailDomain(const std::string& normalizedEmail) {
  size_t at = normalizedEmail.find('@');
  if (at == std::string::npos) return std::string();
  return toLower(normalizedEmail.substr(at + 1));
}

std::string encodeRfc2047(const std::string& text) {
  validateHeaderText(text, "encoded header");
  if (text.empty()) return std::string();
  if (isAsciiPrintable(text)) return text;
  std::vector<std::string> chunks = splitUtf8Chunks(text, 36);
  std::string out;
  for (size_t i = 0; i < chunks.size(); ++i) {
    if (i) out += "\r\n ";
    out += "=?UTF-8?B?" + base64SingleLine(chunks[i]) + "?=";
  }
  return out;
}

std::string base64BodyLines(const std::string& data) {
  std::string encoded = base64Encode(data);
  std::string out;
  out.reserve(encoded.size() + encoded.size() / 76 * 2 + 2);
  for (size_t i = 0; i < encoded.size(); i += 76) {
    out.append(encoded, i, std::min<size_t>(76, encoded.size() - i));
    out += "\r\n";
  }
  return out;
}

std::string buildMimeMessage(const MailEnvelope& envelope, const MimeBuildOptions& options) {
  validateHeaderText(envelope.to, "to");
  validateHeaderText(envelope.subject, "subject");
  validateHeaderText(options.fromAddress, "from");
  validateHeaderText(options.fromDisplayName, "from display name");
  validateHeaderText(options.replyTo, "reply-to");

  std::string to = trim(envelope.to);
  std::string from = trim(options.fromAddress);
  std::string replyTo = trim(options.replyTo);
  if (!isValidEmailAddress(to)) throw MailFormatError("invalid recipient address");
  if (!isValidEmailAddress(from)) throw MailFormatError("invalid sender address");
  if (!replyTo.empty() && !isValidEmailAddress(replyTo)) {
    throw MailFormatError("invalid reply-to address");
  }
  if (options.fromDisplayName.size() > 256) throw MailFormatError("from display name too long");
  if (envelope.subject.size() > 2000) throw MailFormatError("subject too long");

  std::string fromDomain = emailDomain(normalizeEmail(from));
  if (fromDomain.empty()) fromDomain = "matrixrouter.local";
  std::string boundary = "mr-alt-" + randomHex(12);
  std::string messageId = "<" + newId() + "@" + fromDomain + ">";

  std::string fromHeader;
  if (options.fromDisplayName.empty()) {
    fromHeader = from;
  } else if (isSimpleDisplayName(options.fromDisplayName)) {
    fromHeader = options.fromDisplayName + " <" + from + ">";
  } else if (isAsciiPrintable(options.fromDisplayName)) {
    fromHeader = quoteDisplayName(options.fromDisplayName) + " <" + from + ">";
  } else {
    fromHeader = encodeRfc2047(options.fromDisplayName) + " <" + from + ">";
  }

  std::string msg;
  msg.reserve(envelope.textBody.size() * 2 + envelope.htmlBody.size() * 2 + 1024);
  msg += "From: " + fromHeader + "\r\n";
  msg += "To: <" + to + ">\r\n";
  if (!replyTo.empty()) msg += "Reply-To: <" + replyTo + ">\r\n";
  msg += "Subject: " + encodeRfc2047(envelope.subject) + "\r\n";
  msg += "Date: " + formatRfc2822Date(options.dateMs) + "\r\n";
  msg += "Message-ID: " + messageId + "\r\n";
  msg += "MIME-Version: 1.0\r\n";
  msg += "Content-Type: multipart/alternative; boundary=\"" + boundary + "\"\r\n";
  msg += "\r\n";
  msg += "--" + boundary + "\r\n";
  msg += "Content-Type: text/plain; charset=UTF-8\r\n";
  msg += "Content-Transfer-Encoding: base64\r\n";
  msg += "\r\n";
  msg += base64BodyLines(envelope.textBody);
  msg += "--" + boundary + "\r\n";
  msg += "Content-Type: text/html; charset=UTF-8\r\n";
  msg += "Content-Transfer-Encoding: base64\r\n";
  msg += "\r\n";
  msg += base64BodyLines(envelope.htmlBody);
  msg += "--" + boundary + "--\r\n";
  return msg;
}

std::string htmlEscape(const std::string& in) {
  std::string out;
  out.reserve(in.size() + 16);
  for (char c : in) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

void renderVerificationEmail(const std::string& productName, const std::string& code,
                             int ttlSeconds, std::string& textBody, std::string& htmlBody) {
  int minutes = (ttlSeconds + 59) / 60;
  if (minutes < 1) minutes = 1;
  std::string product = productName.empty() ? "MatrixRouter" : productName;
  textBody = "Your " + product + " verification code is: " + code + "\r\n\r\n"
             "This code is valid for " + std::to_string(minutes) + " minute(s).\r\n"
             "If you did not request this, please ignore this email.\r\n"
             "Do not share this code with anyone.\r\n";
  std::string p = htmlEscape(product);
  std::string c = htmlEscape(code);
  htmlBody = "<!doctype html><html><body style=\"font-family:Arial,sans-serif;color:#111\">"
             "<p>Your " + p + " verification code is:</p>"
             "<p style=\"font-size:28px;font-weight:700;letter-spacing:4px\">" + c + "</p>"
             "<p>This code is valid for " + std::to_string(minutes) + " minute(s).</p>"
             "<p>If you did not request this, please ignore this email. "
             "Do not share this code with anyone.</p>"
             "</body></html>";
}

void renderExistingAccountNotice(const std::string& productName, std::string& textBody,
                                 std::string& htmlBody) {
  std::string product = productName.empty() ? "MatrixRouter" : productName;
  textBody = "An account for this email already exists on " + product + ".\r\n\r\n"
             "If you did not request this, please ignore this email.\r\n";
  std::string p = htmlEscape(product);
  htmlBody = "<!doctype html><html><body style=\"font-family:Arial,sans-serif;color:#111\">"
             "<p>An account for this email already exists on " + p + ".</p>"
             "<p>If you did not request this, please ignore this email.</p>"
             "</body></html>";
}

} // namespace mr
