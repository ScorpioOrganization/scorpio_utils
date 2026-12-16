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

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/logger/logger.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/network/radio_socket.hpp"
#include "scorpio_utils/network/udp.hpp"
#include "scorpio_utils/time_provider/steady_time_provider.hpp"
#include "scorpio_utils/time_provider/time_provider.hpp"
#include "scorpio_utils/types.hpp"

namespace scorpio_utils::network {
struct EthernetRadioSocketConfig : RadioSocketConfig {
  /// The IP address of the converter. Has to be set. Packets from anyone else are ignored.
  Ipv4 converter_ip;
  /// The "local port" in the settings of the converter. Has to be set.
  Port converter_port = 0;
  /// The UDP port of this computer, the "remote port" in the settings of the converter. Has to be set: the converter
  /// ignores packets from another one.
  Port local_port = 0;
};

/**
 * A radio modem on a UART-Ethernet converter (USR-TCP232-E2), which has to be in UDP client mode with this computer as
 * its remote address. RADIO_LINK.md lists its settings. A datagram between here and the converter is a piece of the
 * byte stream of the serial port, cut anywhere.
 */
class EthernetRadioSocket final : public RadioSocket {
  const EthernetRadioSocketConfig _config;
  UdpSocket _socket;
  // What `_socket` is set to. Only used by open() and the receiving thread.
  int64_t _receive_timeout{ 0 };

protected:
  Expected<Success, std::string> open_link() override;
  bool close_link() noexcept override;
  Expected<Success, std::string> write_link(const uint8_t* data, size_t size) override;
  Expected<size_t, std::string> read_link(uint8_t* data, size_t size, int64_t timeout) override;

public:
  explicit EthernetRadioSocket(
    EthernetRadioSocketConfig config, std::shared_ptr<logger::Logger> logger = nullptr,
    std::shared_ptr<time_provider::TimeProvider> time_provider =
    std::make_shared<time_provider::SteadyTimeProvider>());
  ~EthernetRadioSocket() override;

  bool is_open() const noexcept override {
    return _socket.is_open();
  }
};
}  // namespace scorpio_utils::network
