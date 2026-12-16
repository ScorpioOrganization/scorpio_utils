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

#include "scorpio_utils/network/ethernet_radio_socket.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <tuple>
#include <utility>

#include "scorpio_utils/decorators.hpp"

using std::literals::string_literals::operator""s;
using scorpio_utils::Expected;
using scorpio_utils::Success;
using scorpio_utils::network::EthernetRadioSocket;

EthernetRadioSocket::EthernetRadioSocket(
  EthernetRadioSocketConfig config, std::shared_ptr<logger::Logger> logger,
  std::shared_ptr<time_provider::TimeProvider> time_provider)
: RadioSocket(config, std::move(logger), std::move(time_provider)),
  _config(config) { }

EthernetRadioSocket::~EthernetRadioSocket() {
  std::ignore = close_link();
}

Expected<Success, std::string> EthernetRadioSocket::open_link() {
  if (_config.converter_ip == Ipv4()) {
    return Unexpected("converter_ip of the radio socket is not set"s);
  }
  if (_config.converter_port == 0) {
    return Unexpected("converter_port of the radio socket is not set"s);
  }
  if (_config.local_port == 0) {
    return Unexpected("local_port of the radio socket is not set"s);
  }
  _receive_timeout = 0;
  auto result = _socket.open();
  if (result.is_ok()) {
    result = _socket.bind(Ipv4(0, 0, 0, 0), _config.local_port);
    if (result.is_err()) {
      std::ignore = _socket.close();
      return Unexpected("local_port " + std::to_string(_config.local_port) + " of the radio socket: " +
               std::move(result).err_value());
    }
  }
  return result;
}

bool EthernetRadioSocket::close_link() noexcept {
  return _socket.close();
}

SCU_HOT Expected<Success, std::string> EthernetRadioSocket::write_link(const uint8_t* data, size_t size) {
  auto sent = _socket.send(data, size, _config.converter_ip, _config.converter_port);
  if (SCU_UNLIKELY(sent.is_err())) {
    return Unexpected(std::move(sent).err_value());
  }
  return Success::instance();
}

SCU_HOT Expected<size_t, std::string> EthernetRadioSocket::read_link(uint8_t* data, size_t size, int64_t timeout) {
  using std::chrono::steady_clock;
  const auto deadline = steady_clock::now() + std::chrono::nanoseconds(timeout);
  for (auto left = timeout; left > 0;
    left = std::chrono::nanoseconds(deadline - steady_clock::now()).count()) {
    if (_receive_timeout != left) {
      auto set = _socket.set_receive_timeout(left);
      if (SCU_UNLIKELY(set.is_err())) {
        return Unexpected(std::move(set).err_value());
      }
      _receive_timeout = left;
    }
    auto received = _socket.receive(data, size);
    if (SCU_UNLIKELY(received.is_err())) {
      return Unexpected(std::move(received).err_value());
    }
    const auto& info = received.ok_value();
    if (SCU_UNLIKELY(!_socket.is_open())) {
      return Unexpected("Socket is closed"s);
    }
    if (info.byte_count != 0 && info.remote_ip == _config.converter_ip && info.remote_port == _config.converter_port) {
      return info.byte_count;
    }
  }
  return size_t{ 0 };
}
