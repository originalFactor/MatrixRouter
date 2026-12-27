#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio.hpp>

#include "matrixrouter/core/util.h"

// Minimal asynchronous mock SMTP server for tests. Supports EHLO/HELO,
// AUTH PLAIN and AUTH LOGIN, MAIL/RCPT/DATA capture, rejected recipients and a
// STARTTLS failure path (advertise STARTTLS then close after 220).
class MockSmtpServer {
 public:
  struct Options {
    bool advertiseStarttls = false;
    bool failStarttlsHandshake = false;
    bool rejectRcpt = false;
    std::string username = "smtp-user";
    std::string password = "smtp-pass";
  };

  MockSmtpServer() : MockSmtpServer(Options{}) {}

  explicit MockSmtpServer(Options options) : options_(std::move(options)) {
    using boost::asio::ip::tcp;
    acceptor_ = std::make_unique<tcp::acceptor>(
        ioc_, tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
    port_ = acceptor_->local_endpoint().port();
    startAccept();
    thread_ = std::thread([this]() {
      try {
        ioc_.run();
      } catch (...) {
      }
    });
  }

  ~MockSmtpServer() { stop(); }

  MockSmtpServer(const MockSmtpServer&) = delete;
  MockSmtpServer& operator=(const MockSmtpServer&) = delete;

  int port() const { return port_; }

  void stop() {
    if (stopped_.exchange(true)) return;
    if (thread_.joinable()) {
      boost::asio::post(ioc_, [this]() {
        boost::system::error_code ec;
        if (acceptor_) acceptor_->close(ec);
        ioc_.stop();
      });
      thread_.join();
    }
    cv_.notify_all();
  }

  bool waitForMessages(size_t count, int timeoutMs = 5000) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                        [&]() { return messages_.size() >= count; });
  }

  std::vector<std::string> messages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return messages_;
  }

  int connections() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return connections_;
  }

 private:
  struct Session {
    std::unique_ptr<boost::asio::ip::tcp::socket> socket;
    boost::asio::streambuf buffer;
    bool inData = false;
    int authStep = 0; // 0 none, 1 LOGIN username, 2 LOGIN password, 3 PLAIN line
    std::string authUsername;
  };

  void startAccept() {
    using boost::asio::ip::tcp;
    auto session = std::make_shared<Session>();
    session->socket = std::make_unique<tcp::socket>(ioc_);
    acceptor_->async_accept(*session->socket, [this, session](boost::system::error_code ec) {
      if (ec) return;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        connections_++;
      }
      startAccept();
      writeLine(session, "220 mock ESMTP\r\n", true);
    });
  }

  void writeLine(const std::shared_ptr<Session>& session, const std::string& payload,
                 bool thenRead) {
    auto data = std::make_shared<std::string>(payload);
    boost::asio::async_write(
        *session->socket, boost::asio::buffer(*data),
        [this, session, data, thenRead](boost::system::error_code ec, std::size_t) {
          if (ec) return;
          if (thenRead) readLine(session);
        });
  }

  void writeAndRead(const std::shared_ptr<Session>& session, const std::string& payload) {
    auto data = std::make_shared<std::string>(payload);
    boost::asio::async_write(
        *session->socket, boost::asio::buffer(*data),
        [this, session, data](boost::system::error_code ec, std::size_t) {
          if (ec) return;
          readLine(session);
        });
  }

  void closeSession(const std::shared_ptr<Session>& session) {
    boost::system::error_code ec;
    if (session && session->socket) {
      session->socket->shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
      session->socket->close(ec);
    }
  }

  void readLine(const std::shared_ptr<Session>& session) {
    if (session->inData) {
      readData(session);
      return;
    }
    boost::asio::async_read_until(
        *session->socket, session->buffer, "\r\n",
        [this, session](boost::system::error_code ec, std::size_t n) {
          if (ec) return;
          std::string line(boost::asio::buffers_begin(session->buffer.data()),
                           boost::asio::buffers_begin(session->buffer.data()) + n);
          session->buffer.consume(n);
          while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
          handleLine(session, line);
        });
  }

  void readData(const std::shared_ptr<Session>& session) {
    boost::asio::async_read_until(
        *session->socket, session->buffer, "\r\n.\r\n",
        [this, session](boost::system::error_code ec, std::size_t n) {
          if (ec) return;
          std::string data(boost::asio::buffers_begin(session->buffer.data()),
                           boost::asio::buffers_begin(session->buffer.data()) + n);
          session->buffer.consume(n);
          const std::string terminator = "\r\n.\r\n";
          if (data.size() >= terminator.size() &&
              data.compare(data.size() - terminator.size(), terminator.size(), terminator) == 0) {
            data.resize(data.size() - terminator.size());
          }
          // Undo SMTP dot-stuffing.
          std::string out;
          out.reserve(data.size());
          bool lineStart = true;
          for (size_t i = 0; i < data.size(); ++i) {
            if (lineStart && data[i] == '.' && i + 1 < data.size() && data[i + 1] == '.') {
              out.push_back('.');
              i++;
              lineStart = false;
              continue;
            }
            out.push_back(data[i]);
            lineStart = data[i] == '\n';
          }
          {
            std::lock_guard<std::mutex> lock(mutex_);
            messages_.push_back(out);
          }
          cv_.notify_all();
          session->inData = false;
          writeAndRead(session, "250 2.0.0 OK queued\r\n");
        });
  }

  static std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
  }

  bool credentialsOk(const std::string& user, const std::string& pass) const {
    return user == options_.username && pass == options_.password;
  }

  bool authPlainDecodedOk(const std::string& b64, std::string* userOut,
                          std::string* passOut) const {
    std::string decoded;
    try {
      decoded = mr::base64Decode(b64);
    } catch (...) {
      return false;
    }
    std::vector<std::string> parts = mr::split(decoded, '\0');
    if (parts.size() < 3) return false;
    if (userOut) *userOut = parts[1];
    if (passOut) *passOut = parts[2];
    return credentialsOk(parts[1], parts[2]);
  }

  void handleLine(const std::shared_ptr<Session>& session, const std::string& line) {
    if (session->authStep == 1) {
      try {
        session->authUsername = mr::base64Decode(line);
      } catch (...) {
        session->authUsername.clear();
      }
      session->authStep = 2;
      writeAndRead(session, "334 UGFzc3dvcmQ6\r\n");
      return;
    }
    if (session->authStep == 2) {
      std::string pass;
      try {
        pass = mr::base64Decode(line);
      } catch (...) {
        pass.clear();
      }
      session->authStep = 0;
      if (credentialsOk(session->authUsername, pass)) {
        writeAndRead(session, "235 2.7.0 Authentication successful\r\n");
      } else {
        writeAndRead(session, "535 5.7.8 Authentication failed\r\n");
      }
      return;
    }
    if (session->authStep == 3) {
      session->authStep = 0;
      if (authPlainDecodedOk(line, nullptr, nullptr)) {
        writeAndRead(session, "235 2.7.0 Authentication successful\r\n");
      } else {
        writeAndRead(session, "535 5.7.8 Authentication failed\r\n");
      }
      return;
    }
    std::string up = upper(line);
    if (up.rfind("EHLO", 0) == 0) {
      std::string reply = "250-mock\r\n";
      if (options_.advertiseStarttls) reply += "250-STARTTLS\r\n";
      reply += "250 AUTH PLAIN LOGIN\r\n";
      writeAndRead(session, reply);
      return;
    }
    if (up.rfind("HELO", 0) == 0) {
      writeAndRead(session, "250 mock\r\n");
      return;
    }
    if (up.rfind("STARTTLS", 0) == 0) {
      if (options_.advertiseStarttls) {
        auto data = std::make_shared<std::string>("220 2.0.0 Ready to start TLS\r\n");
        boost::asio::async_write(
            *session->socket, boost::asio::buffer(*data),
            [this, session, data](boost::system::error_code ec, std::size_t) {
              if (ec) return;
              if (options_.failStarttlsHandshake) {
                closeSession(session);
              } else {
                readLine(session);
              }
            });
      } else {
        writeAndRead(session, "454 4.7.0 TLS not available\r\n");
      }
      return;
    }
    if (up.rfind("AUTH PLAIN", 0) == 0) {
      std::string arg = mr::trim(line.substr(10));
      if (!arg.empty()) {
        if (authPlainDecodedOk(arg, nullptr, nullptr)) {
          writeAndRead(session, "235 2.7.0 Authentication successful\r\n");
        } else {
          writeAndRead(session, "535 5.7.8 Authentication failed\r\n");
        }
      } else {
        session->authStep = 3;
        writeAndRead(session, "334 \r\n");
      }
      return;
    }
    if (up.rfind("AUTH LOGIN", 0) == 0) {
      session->authStep = 1;
      writeAndRead(session, "334 VXNlcm5hbWU6\r\n");
      return;
    }
    if (up.rfind("MAIL FROM", 0) == 0) {
      writeAndRead(session, "250 2.1.0 OK\r\n");
      return;
    }
    if (up.rfind("RCPT TO", 0) == 0) {
      if (options_.rejectRcpt) {
        writeAndRead(session, "550 5.1.1 Recipient rejected\r\n");
      } else {
        writeAndRead(session, "250 2.1.5 OK\r\n");
      }
      return;
    }
    if (up == "DATA") {
      session->inData = true;
      writeAndRead(session, "354 End data with <CR><LF>.<CR><LF>\r\n");
      return;
    }
    if (up == "QUIT") {
      writeLine(session, "221 2.0.0 Bye\r\n", false);
      closeSession(session);
      return;
    }
    writeAndRead(session, "500 5.5.1 Unknown command\r\n");
  }

  Options options_;
  boost::asio::io_context ioc_;
  std::unique_ptr<boost::asio::ip::tcp::acceptor> acceptor_;
  int port_ = 0;
  std::thread thread_;
  std::atomic<bool> stopped_{false};
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<std::string> messages_;
  int connections_ = 0;
};
