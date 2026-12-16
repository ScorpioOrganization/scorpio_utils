#pragma once

#include <gtest/gtest.h>

extern "C" {
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
}

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "fake_modem.hpp"

// What the modem is connected to the computer with. A descriptor that gives and takes the bytes of the serial port.
class SerialLine {
protected:
  int _fd = -1;

public:
  SerialLine() = default;
  SerialLine(const SerialLine&) = delete;
  SerialLine& operator=(const SerialLine&) = delete;
  virtual ~SerialLine() { hang_up(); }

  // Empty when nothing comes within `timeout`
  std::string read(std::chrono::milliseconds timeout) {
    pollfd descriptor{ _fd, POLLIN, 0 };
    char buffer[2048];
    if (_fd < 0 || ::poll(&descriptor, 1, static_cast<int>(timeout.count())) <= 0 ||
      (descriptor.revents & POLLIN) == 0) {
      // A terminal nobody has open reports an error at once
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      return { };
    }
    const auto count = ::read(_fd, buffer, sizeof(buffer));
    return count > 0 ? std::string(buffer, static_cast<size_t>(count)) : std::string();
  }

  virtual void write(const std::string& bytes) = 0;

  // The cable is pulled out
  void hang_up() {
    if (_fd >= 0) {
      ::close(std::exchange(_fd, -1));
    }
  }
};

// A pseudo terminal, the other end looks like a serial port
class Pty final : public SerialLine {
  std::string _device;

public:
  Pty() {
    _fd = ::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    EXPECT_GE(_fd, 0);
    EXPECT_EQ(::grantpt(_fd), 0);
    EXPECT_EQ(::unlockpt(_fd), 0);
    char name[100];
    EXPECT_EQ(::ptsname_r(_fd, name, sizeof(name)), 0);
    _device = name;
  }

  const std::string& device() const { return _device; }

  void write(const std::string& bytes) override {
    EXPECT_EQ(::write(_fd, bytes.data(), bytes.size()), static_cast<ssize_t>(bytes.size()));
  }
};

// The UART-Ethernet converter in UDP client mode: it talks to one address only and ignores everything else. Every
// datagram is a piece of the byte stream, cut anywhere.
class FakeConverter final : public SerialLine {
  uint16_t _port = 0;

public:
  explicit FakeConverter(uint16_t computer_port) {
    _fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    EXPECT_GE(_fd, 0);
    auto address = loopback(0);
    EXPECT_EQ(::bind(_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    socklen_t size = sizeof(address);
    EXPECT_EQ(::getsockname(_fd, reinterpret_cast<sockaddr*>(&address), &size), 0);
    _port = ntohs(address.sin_port);
    address = loopback(computer_port);
    EXPECT_EQ(::connect(_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
  }

  static sockaddr_in loopback(uint16_t port) {
    sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    return address;
  }

  uint16_t port() const { return _port; }

  size_t packing_length = 1460;

  void write(const std::string& bytes) override {
    for (size_t i = 0; i < bytes.size(); i += packing_length) {
      const auto piece = bytes.substr(i, packing_length);
      std::ignore = ::send(_fd, piece.data(), piece.size(), 0);  // Nobody may listen yet
    }
  }
};

// Runs a FakeModem on a serial line
class ModemThread {
  SerialLine* const _line;
  FakeModem _modem;
  std::mutex _mutex;
  std::atomic<bool> _stop{ false };
  std::atomic<bool> _reading{ true };
  std::thread _thread;

  static int64_t now() {
    return std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  void run() {
    while (!_stop.load()) {
      const auto bytes = _reading.load() ? _line->read(std::chrono::milliseconds(2)) : std::string();
      std::string answer;
      {
        std::lock_guard lock(_mutex);
        _modem.update(now());
        _modem.write(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), now());
        answer = _modem.take_for_host();
      }
      if (!answer.empty()) {
        _line->write(answer);
      }
      if (!_reading.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  }

public:
  explicit ModemThread(SerialLine* line)
  : _line(line), _thread([this] { run(); }) { }

  ~ModemThread() { stop(); }

  void stop() {
    _stop.store(true);
    if (_thread.joinable()) {
      _thread.join();
    }
  }

  // A modem that does not read its serial port any more
  void set_reading(bool reading) { _reading.store(reading); }

  template<typename Function>
  auto with_modem(Function&& function) {
    std::lock_guard lock(_mutex);
    return function(_modem);
  }
};
