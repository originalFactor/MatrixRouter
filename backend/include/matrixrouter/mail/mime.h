#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace mr {

struct MailFormatError : std::runtime_error {
  explicit MailFormatError(const std::string& message) : std::runtime_error(message) {}
};

struct MailEnvelope {
  std::string to;
  std::string subject;
  std::string textBody;
  std::string htmlBody;
};

// Normalises an email address for storage/lookup (trimmed + lower-case).
std::string normalizeEmail(const std::string& raw);
// Strict single-address validation: rejects control characters, whitespace,
// multiple @, invalid/empty labels and CR/LF injection.
bool isValidEmailAddress(const std::string& raw);
bool isValidDomainName(const std::string& domain);
// Returns the lower-case domain part of a normalised email, or "".
std::string emailDomain(const std::string& normalizedEmail);

// Rejects CR, LF, NUL and other control characters (header injection).
bool hasHeaderInjectionChars(const std::string& value);
void validateHeaderText(const std::string& value, const char* fieldName);

// RFC 2047 encoded-word encoder for UTF-8 header text (subject/display name).
std::string encodeRfc2047(const std::string& text);
// Base64 body encoder with 76-character CRLF separated lines.
std::string base64BodyLines(const std::string& data);

struct MimeBuildOptions {
  std::string fromAddress;
  std::string fromDisplayName;
  std::string replyTo;
  // 0 = use current wall clock.
  int64_t dateMs = 0;
};

// Builds a complete RFC 5322 / MIME multipart/alternative message (UTF-8,
// base64 bodies, RFC 2047 subject and display name, generated Date/Message-ID).
// Throws MailFormatError when any header field contains CR/LF or an invalid
// address.
std::string buildMimeMessage(const MailEnvelope& envelope, const MimeBuildOptions& options);

// Verification email templates (text + HTML, no secrets or internal URLs).
void renderVerificationEmail(const std::string& productName, const std::string& code,
                             int ttlSeconds, std::string& textBody, std::string& htmlBody);
void renderExistingAccountNotice(const std::string& productName, std::string& textBody,
                                 std::string& htmlBody);

std::string htmlEscape(const std::string& in);

} // namespace mr
