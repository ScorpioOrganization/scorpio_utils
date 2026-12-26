/*
 * scorpio_utils - Scorpio Utility Library for C++
 * Copyright (C) 2026 Igor Zaworski
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "scorpio_utils/network/uart_radio_socket.hpp"

extern "C" {
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
}

#include <fmt/format.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>

#include "scorpio_utils/decorators.hpp"

using std::literals::string_literals::operator""s;
using scorpio_utils::Expected;
using scorpio_utils::Success;
using scorpio_utils::network::UartRadioSocket;

static std::optional<speed_t> speed_of(uint32_t baud_rate) {
  switch (baud_rate) {
    case 57600: return B57600;
    case 115200: return B115200;
    case 230400: return B230400;
    case 460800: return B460800;
    case 921600: return B921600;
    default: return std::nullopt;
  }
}

static std::string error_text(const std::string& what, const std::string& device) {
  return what + ' ' + device + ": " + std::strerror(errno);
}

UartRadioSocket::UartRadioSocket(
  UartRadioSocketConfig config, std::shared_ptr<logger::Logger> logger,
  std::shared_ptr<time_provider::TimeProvider> time_provider)
: RadioSocket(config, std::move(logger), std::move(time_provider)),
  _config(std::move(config)) { }

UartRadioSocket::~UartRadioSocket() {
  std::ignore = close_link();
}

Expected<Success, std::string> UartRadioSocket::open_link() {
  if (_config.device.empty()) {
    return Unexpected("device of the radio socket is not set"s);
  }
  std::unique_lock lock(_descriptors_mutex);
  // O_NONBLOCK: opening must not wait for a carrier, and writing not for a modem that stopped the port
  _fd = ::open(_config.device.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
  if (_fd < 0) {
    if (errno == EBUSY) {
      return Unexpected("Serial port " + _config.device + " is in use");
    }
    return Unexpected(error_text("Failed to open serial port", _config.device));
  }
  _closed_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  auto result = _closed_fd < 0 ?
    Expected<Success, std::string>(Unexpected(error_text("Failed to create an event for serial port",
    _config.device))) : configure_port();
  if (result.is_err()) {
    for (auto* const fd : { &_fd, &_closed_fd }) {
      if (*fd >= 0) {
        std::ignore = ::close(std::exchange(*fd, -1));
      }
    }
    return result;
  }
  _unfinished_frame = false;
  _is_open.store(true, std::memory_order_relaxed);
  return result;
}

Expected<Success, std::string> UartRadioSocket::configure_port() {
  if (::isatty(_fd) == 0) {
    return Unexpected(_config.device + " is not a serial port");
  }
  // The lock stops other sockets of this kind, TIOCEXCL every other program that is not run by root
  if (::flock(_fd, LOCK_EX | LOCK_NB) != 0) {
    return Unexpected("Serial port " + _config.device + " is in use");
  }
  std::ignore = ::ioctl(_fd, TIOCEXCL);

  const auto speed = speed_of(_config.baud_rate);
  if (!speed) {
    return Unexpected(fmt::format(
      "baud_rate {} of the radio socket is not one of 57600, 115200, 230400, 460800 and 921600", _config.baud_rate));
  }
  termios attributes;
  if (::tcgetattr(_fd, &attributes) != 0) {
    return Unexpected(error_text("Failed to read the settings of", _config.device));
  }
  // Bytes as they are: no echo, no lines, no special characters, 8 bits without parity
  ::cfmakeraw(&attributes);
  attributes.c_cflag |= SCU_AS(tcflag_t, CLOCAL | CREAD);
  attributes.c_cflag &= ~SCU_AS(tcflag_t, CSTOPB);
  attributes.c_cflag &= ~SCU_AS(tcflag_t, CRTSCTS);
  if (_config.hardware_flow_control) {
    attributes.c_cflag |= SCU_AS(tcflag_t, CRTSCTS);
  }
  attributes.c_cc[VMIN] = 1;
  attributes.c_cc[VTIME] = 0;
  termios applied;
  if (::cfsetspeed(&attributes, *speed) != 0 || ::tcsetattr(_fd, TCSANOW, &attributes) != 0 ||
    ::tcgetattr(_fd, &applied) != 0) {
    return Unexpected(error_text("Failed to set up", _config.device));
  }
  // tcsetattr() is content when it could change anything at all
  if (::cfgetospeed(&applied) != *speed || (applied.c_cflag & CRTSCTS) != (attributes.c_cflag & CRTSCTS)) {
    return Unexpected(fmt::format("{} does not support {} baud{}", _config.device, _config.baud_rate,
      _config.hardware_flow_control ? " with RTS/CTS" : ""));
  }
  std::ignore = ::tcflush(_fd, TCIOFLUSH);
  return Success::instance();
}

bool UartRadioSocket::close_link() noexcept {
  if (!_is_open.exchange(false, std::memory_order_relaxed)) {
    return false;
  }
  // Nobody else closes the descriptors, the exchange lets only one thread get here
  std::ignore = ::eventfd_write(_closed_fd, 1);
  std::unique_lock lock(_descriptors_mutex);
  // ScorpioUdp has just sent its last packets, which tell the peer that it stops
  constexpr int drain_time_ms = 100;
  int unsent = 0;
  for (int i = 0; i < drain_time_ms && ::ioctl(_fd, TIOCOUTQ, &unsent) == 0 && unsent > 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (unsent > 0) {
    // The modem stopped the port. close() would wait 30 s for it.
    std::ignore = ::tcflush(_fd, TCOFLUSH);
  }
  std::ignore = ::close(std::exchange(_fd, -1));
  std::ignore = ::close(std::exchange(_closed_fd, -1));
  return true;
}

Expected<size_t, std::string> UartRadioSocket::write_some(const uint8_t* data, size_t size) {
  size_t written = 0;
  while (written < size) {
    const auto count = ::write(_fd, data + written, size - written);
    if (count >= 0) {
      written += SCU_AS(size_t, count);
    } else if (errno == EAGAIN) {
      break;
    } else if (errno != EINTR) {
      return Unexpected(error_text("Failed to write to", _config.device));
    }
  }
  return written;
}

SCU_HOT Expected<Success, std::string> UartRadioSocket::write_link(const uint8_t* data, size_t size) {
  std::shared_lock lock(_descriptors_mutex);
  if (SCU_UNLIKELY(_fd < 0)) {
    return Unexpected("Serial port is closed"s);
  }
  if (SCU_UNLIKELY(_unfinished_frame)) {
    // The end of a frame, so that only the unfinished one is lost and not this one with it
    constexpr uint8_t end_of_frame = 0;
    auto ended = write_some(&end_of_frame, 1);
    if (ended.is_err()) {
      return Unexpected(std::move(ended).err_value());
    }
    if (ended.ok_value() == 0) {
      return Success::instance();
    }
    _unfinished_frame = false;
  }
  auto written = write_some(data, size);
  if (SCU_UNLIKELY(written.is_err())) {
    return Unexpected(std::move(written).err_value());
  }
  _unfinished_frame = written.ok_value() != 0 && written.ok_value() != size;
  return Success::instance();
}

SCU_HOT Expected<size_t, std::string> UartRadioSocket::read_link(uint8_t* data, size_t size, int64_t timeout) {
  std::shared_lock lock(_descriptors_mutex);
  if (SCU_UNLIKELY(_fd < 0)) {
    return Unexpected("Serial port is closed"s);
  }
  pollfd descriptors[]{ { _fd, POLLIN, 0 }, { _closed_fd, POLLIN, 0 } };
  // Rounded up, or the last part of a millisecond would be waited for in a busy loop
  const auto timeout_ms = std::clamp<int64_t>((timeout + 999'999) / 1'000'000, 0, std::numeric_limits<int>::max());
  const auto ready = ::poll(descriptors, 2, SCU_AS(int, timeout_ms));
  if (ready < 0 && errno != EINTR) {
    return Unexpected(error_text("Failed to wait for", _config.device));
  }
  if (ready <= 0) {
    return size_t{ 0 };
  }
  if (descriptors[1].revents != 0) {
    return Unexpected("Serial port is closed"s);
  }
  const auto count = ::read(_fd, data, size);
  if (count > 0) {
    return SCU_AS(size_t, count);
  }
  if (count == 0) {
    return Unexpected("Serial port " + _config.device + " is gone");
  }
  if (errno == EAGAIN || errno == EINTR) {
    return size_t{ 0 };
  }
  return Unexpected(error_text("Failed to read from", _config.device));
}

size_t UartRadioSocket::unsent_bytes() const noexcept {
  std::shared_lock lock(_descriptors_mutex);
  int unsent = 0;
  if (_fd < 0 || ::ioctl(_fd, TIOCOUTQ, &unsent) != 0 || unsent < 0) {
    return 0;
  }
  return SCU_AS(size_t, unsent);
}
