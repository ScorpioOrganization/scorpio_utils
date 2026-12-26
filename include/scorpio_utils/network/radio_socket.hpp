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

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/logger/logger.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/network/serial_framing.hpp"
#include "scorpio_utils/time_provider/steady_time_provider.hpp"
#include "scorpio_utils/time_provider/time_provider.hpp"
#include "scorpio_utils/types.hpp"

namespace scorpio_utils::network {
/// What every RadioSocket needs to know about its link. RADIO_LINK.md says which values suit which radio.
struct RadioSocketConfig {
  /// Bytes the modem sends in one radio packet, has to be the AIR_FRAMELEN it is set to. A datagram with its framing
  /// has to fit into one, so this decides `max_datagram_size()`: 114 bytes for 120.
  size_t air_frame_size = 120;
  /// Bytes per second this side may send, framing included. What the radio can send on average and not the baud rate:
  /// the modem and the converter throw away what is too much. Has to be set, `open()` fails with 0.
  size_t byte_rate = 0;
  /// How long a datagram may take to leave, in nanoseconds, including the ones before it. One that would take longer is
  /// dropped, so that old packets do not delay new ones. Only an idle link takes it in any case. Two full air frames
  /// should fit into this time at `byte_rate`.
  int64_t max_queue_time = 200'000'000;
  /// The address of the peer. The link has no addresses and only one peer, so any will do, and only this side uses it:
  /// it is the sender of everything received, and the one to pass to `ScorpioUdp::connect()`. Sending to another one is
  /// an error.
  Ipv4 peer_ip = localhost;
  /// The port of the peer, like `peer_ip`
  Port peer_port = 1;
};

/**
 * Datagrams over a pair of RFD868x or RFD900x radio modems, which carry a stream of bytes. This class has everything
 * that does not depend on how the modem is connected: UartRadioSocket and EthernetRadioSocket only read and write bytes.
 *
 * It sends every datagram as one frame (serial_framing.hpp) and never splits or joins them. Damaged ones are dropped.
 * A datagram is also dropped when the link is busy for too long, see RadioSocketConfig::max_queue_time. `send()` never
 * waits for the radio: it would fill the queue of ScorpioUdp with old packets.
 *
 * `open()` asks the modem for its settings and fails when it does not answer or when they do not fit. That takes about
 * 3 s, up to 15 s when it does not answer. The peer notices nothing, but nothing from it is received meanwhile.
 */
class RadioSocket : public DatagramSocket {
public:
  /// Counted since the creation, for range tests and diagnostics
  struct Statistics {
    /// Datagrams handed to the modem
    uint64_t sent;
    /// Datagrams not sent because the link was busy
    uint64_t dropped;
    /// Datagrams received
    uint64_t received;
    /// Received frames that were damaged, also anything else that is not a frame
    uint64_t corrupted;
  };

private:
  const RadioSocketConfig _config;
  const size_t _max_datagram_size;
  const std::shared_ptr<time_provider::TimeProvider> _time_provider;
  const std::shared_ptr<logger::Logger> _logger;
  std::atomic<bool> _is_bound{ false };
  // When the link is done with everything sent so far. Only used by open() and the sending thread.
  int64_t _busy_until{ 0 };
  // Only used by open() and the receiving thread
  FrameDecoder _decoder;
  std::array<uint8_t, 2048> _read_buffer;
  size_t _read_size{ 0 };
  size_t _read_position{ 0 };
  std::atomic<uint64_t> _sent{ 0 };
  std::atomic<uint64_t> _dropped{ 0 };
  std::atomic<uint64_t> _received{ 0 };
  std::atomic<uint64_t> _corrupted{ 0 };

  // Reads for `duration` ns, or until the text ends with `end` or nothing came for `silence` ns
  Expected<std::string, std::string> read_text(int64_t duration, const std::string& end, int64_t silence);
  Expected<Success, std::string> write_text(const std::string& text);
  // The settings the modem lists, empty when it does not answer. It is back in data mode afterwards.
  Expected<std::map<std::string, uint64_t>, std::string> read_modem_settings();
  Expected<Success, std::string> check_modem();

protected:
  /// \param time_provider Not null. The default clock is the right one, tests use their own.
  RadioSocket(
    RadioSocketConfig config, std::shared_ptr<logger::Logger> logger,
    std::shared_ptr<time_provider::TimeProvider> time_provider);

  /// Connects to the modem, like `DatagramSocket::open()`
  virtual Expected<Success, std::string> open_link() = 0;

  /// Like `DatagramSocket::close()`. The destructor of the implementation has to call it, the one of this class cannot.
  virtual bool close_link() noexcept = 0;

  /// Writes bytes without waiting for the radio. Losing them in a passing problem is no error.
  virtual Expected<Success, std::string> write_link(const uint8_t* data, size_t size) = 0;

  /**
   * Waits for bytes up to `timeout` ns and reads what there is.
   * \return How many, 0 when nothing came in time. An error is final.
   */
  virtual Expected<size_t, std::string> read_link(uint8_t* data, size_t size, int64_t timeout) = 0;

  /// Bytes written that have not left this computer, for links that can tell
  virtual size_t unsent_bytes() const noexcept {
    return 0;
  }

public:
  size_t max_datagram_size() const noexcept final {
    return _max_datagram_size;
  }

  bool is_bound() const noexcept final {
    return _is_bound.load(std::memory_order_relaxed);
  }

  Expected<Success, std::string> open() final;
  bool close() noexcept final;
  /// Only remembers that it was called: the link has no addresses, everything on it is for this side
  Expected<Success, std::string> bind(Ipv4 local_ip, Port local_port) final;
  Expected<size_t, std::string> send(const uint8_t* data, size_t size, Ipv4 remote_ip, Port remote_port) final;
  Expected<UdpMessageInfo, std::string> receive(uint8_t* data, size_t size) final;

  Statistics statistics() const noexcept {
    return {
      _sent.load(std::memory_order_relaxed),
      _dropped.load(std::memory_order_relaxed),
      _received.load(std::memory_order_relaxed),
      _corrupted.load(std::memory_order_relaxed),
    };
  }
};
}  // namespace scorpio_utils::network
