#include "matrixrouter/protocol/sse.h"

#include <stdexcept>

namespace mr {

SseParser::SseParser(size_t maxBufferBytes) : maxBufferBytes_(maxBufferBytes) {}

void SseParser::reset() {
  buffer_.clear();
  curEvent_.clear();
  curData_.clear();
  curId_.clear();
  hasData_ = false;
  lastWasCr_ = false;
}

void SseParser::dispatch(std::vector<SseEvent>& out) {
  if (!hasData_) {
    curEvent_.clear();
    curId_.clear();
    return;
  }
  SseEvent ev;
  ev.event = curEvent_;
  ev.data = curData_;
  ev.id = curId_;
  if (!ev.data.empty() && ev.data.back() == '\n') ev.data.pop_back();
  out.push_back(std::move(ev));
  curEvent_.clear();
  curData_.clear();
  curId_.clear();
  hasData_ = false;
}

void SseParser::processLine(const std::string& line, std::vector<SseEvent>& out) {
  if (line.empty()) {
    dispatch(out);
    return;
  }
  if (line[0] == ':') return; // comment
  size_t colon = line.find(':');
  std::string field;
  std::string value;
  if (colon == std::string::npos) {
    field = line;
  } else {
    field = line.substr(0, colon);
    value = line.substr(colon + 1);
    if (!value.empty() && value[0] == ' ') value.erase(0, 1);
  }
  if (field == "event") {
    curEvent_ = value;
  } else if (field == "data") {
    if (hasData_) curData_.push_back('\n');
    curData_ += value;
    hasData_ = true;
  } else if (field == "id") {
    curId_ = value;
  }
  // "retry" and unknown fields are ignored.
}

std::vector<SseEvent> SseParser::feed(const char* data, size_t len) {
  std::vector<SseEvent> out;
  if (!data || len == 0) return out;
  buffer_.append(data, len);
  if (buffer_.size() > maxBufferBytes_) {
    throw std::runtime_error("SSE line buffer limit exceeded");
  }
  size_t pos = 0;
  size_t consumed = 0;
  while (pos < buffer_.size()) {
    char c = buffer_[pos];
    if (c == '\n') {
      if (lastWasCr_) {
        // The preceding '\r' already terminated a line; swallow the paired '\n'.
        lastWasCr_ = false;
        pos++;
        consumed = pos;
        continue;
      }
      processLine(buffer_.substr(consumed, pos - consumed), out);
      pos++;
      consumed = pos;
    } else if (c == '\r') {
      // Could be CRLF split across network chunks: only defer when it is the
      // last byte currently buffered.
      if (pos + 1 == buffer_.size()) {
        lastWasCr_ = true;
        pos++;
        break;
      }
      processLine(buffer_.substr(consumed, pos - consumed), out);
      if (buffer_[pos + 1] == '\n') {
        pos += 2;
      } else {
        pos += 1;
      }
      consumed = pos;
      lastWasCr_ = false;
    } else {
      pos++;
    }
  }
  if (consumed > 0) buffer_.erase(0, consumed);
  if (buffer_.size() > maxBufferBytes_) {
    throw std::runtime_error("SSE line buffer limit exceeded");
  }
  return out;
}

std::vector<SseEvent> SseParser::finish() {
  std::vector<SseEvent> out;
  if (!buffer_.empty()) {
    processLine(buffer_, out);
    buffer_.clear();
  }
  lastWasCr_ = false;
  dispatch(out);
  return out;
}

std::string encodeSse(const std::string& event, const std::string& data) {
  std::string out;
  if (!event.empty()) {
    out += "event: ";
    out += event;
    out += "\n";
  }
  out += "data: ";
  out += data;
  out += "\n\n";
  return out;
}

std::string encodeSseData(const std::string& data) {
  std::string out = "data: ";
  out += data;
  out += "\n\n";
  return out;
}

} // namespace mr
