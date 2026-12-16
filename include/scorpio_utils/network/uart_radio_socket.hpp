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

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <string>

#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/logger/logger.hpp"
#include "scorpio_utils/network/radio_socket.hpp"
#include "scorpio_utils/time_provider/steady_time_provider.hpp"
#include "scorpio_utils/time_provider/time_provider.hpp"
#include "scorpio_utils/types.hpp"

namespace scorpio_utils::network {
struct UartRadioSocketConfig : RadioSocketConfig {
  /// The serial port, e.g. /dev/ttyTHS1. Has to be set.
  std::string device;
  /// SERIAL_SPEED of the modem: 57600 (its default), 115200, 230400, 460800 or 921600. Not the speed of the radio, that
  /// is `byte_rate`.
  uint32_t baud_rate = 57600;
  /// RTS/CTS, so the modem can stop this side when its buffer is full. Needs both wires, and RTSCTS set to 1 on the
  /// modem. Without the wires nothing is sent at all.
  bool hardware_flow_control = false;
};

/// A radio modem on a serial port of this computer
class UartRadioSocket final : public RadioSocket {
  const UartRadioSocketConfig _config;
  std::atomic<bool> _is_open{ false };
  // Shared by everything that uses the descriptors, so close_link() cannot close them meanwhile
  mutable std::shared_mutex _descriptors_mutex;
  int _fd{ -1 };
  // Readable once the socket is closed, wakes read_link()
  int _closed_fd{ -1 };
  // The kernel took only a part of the last frame. Only used by open() and the sending thread.
  bool _unfinished_frame{ false };

  Expected<Success, std::string> configure_port();
  // Returns how many bytes the kernel took, less than `size` when its buffer is full
  Expected<size_t, std::string> write_some(const uint8_t* data, size_t size);

protected:
  Expected<Success, std::string> open_link() override;
  bool close_link() noexcept override;
  Expected<Success, std::string> write_link(const uint8_t* data, size_t size) override;
  Expected<size_t, std::string> read_link(uint8_t* data, size_t size, int64_t timeout) override;
  size_t unsent_bytes() const noexcept override;

public:
  explicit UartRadioSocket(
    UartRadioSocketConfig config, std::shared_ptr<logger::Logger> logger = nullptr,
    std::shared_ptr<time_provider::TimeProvider> time_provider =
    std::make_shared<time_provider::SteadyTimeProvider>());
  ~UartRadioSocket() override;

  bool is_open() const noexcept override {
    return _is_open.load(std::memory_order_relaxed);
  }
};
}  // namespace scorpio_utils::network
