#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace mr {

struct SseEvent {
  std::string event;
  std::string data;
  std::string id;
};

// Incremental SSE parser. Handles arbitrary network chunk boundaries, LF/CRLF/CR
// line endings, multi-line data fields, comments, and event/id fields.
class SseParser {
 public:
  explicit SseParser(size_t maxBufferBytes = 2 * 1024 * 1024);

  std::vector<SseEvent> feed(const char* data, size_t len);
  std::vector<SseEvent> finish();
  void reset();
  size_t bufferedBytes() const { return buffer_.size(); }

 private:
  void processLine(const std::string& line, std::vector<SseEvent>& out);
  void dispatch(std::vector<SseEvent>& out);

  size_t maxBufferBytes_;
  std::string buffer_;
  std::string curEvent_;
  std::string curData_;
  std::string curId_;
  bool hasData_ = false;
  bool lastWasCr_ = false;
};

std::string encodeSse(const std::string& event, const std::string& data);
std::string encodeSseData(const std::string& data);

} // namespace mr
