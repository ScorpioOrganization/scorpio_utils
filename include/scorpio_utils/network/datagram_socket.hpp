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
#include <string>

#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/types.hpp"

// The largest packet of ScorpioUdp: what it can receive, and what it sends unless the application chooses less
#define SCU_UDP_MAX_PACKET_SIZE (512)

namespace scorpio_utils::network {
struct UdpMessageInfo {
  size_t byte_count;
  Ipv4 remote_ip;
  Port remote_port;
};

/**
 * An unreliable datagram transport, what ScorpioUdp sends and receives its packets with.
 * UdpSocket is the implementation for real networks. Tests and other links (e.g. a radio) implement this class and
 * hand the object to `ScorpioUdp::create(socket, logger)`.
 *
 * What ScorpioUdp relies on:
 * - A datagram may be lost, duplicated or reordered, but never arrives truncated, merged or corrupted. An
 *   implementation never splits or joins datagrams to fit its link: ScorpioUdp splits messages into datagrams of at most
 *   `ScorpioUdpSettings::max_packet_size` bytes, which the application chooses and which is never more than
 *   `max_datagram_size()`.
 * - `receive()` runs on one thread and `send()` on another, while any thread may call the other functions, except
 *   `open()`, which comes first. `bind()` in particular is called while `receive()` already waits, so it must not need
 *   a lock that `receive()` holds meanwhile.
 * - Nothing throws: an exception would end the process.
 * - `Ipv4` and `Port` only identify a peer. A link without IP addresses maps its own node ids to them; the address
 *   `receive()` reports must work as the target of `send()`.
 * - One object serves one ScorpioUdp, which opens it in `start()`, binds it in `listen()` and closes it when it stops.
 */
class DatagramSocket {
public:
  DatagramSocket(const DatagramSocket&) = delete;
  DatagramSocket& operator=(const DatagramSocket&) = delete;
  virtual ~DatagramSocket() = default;

  virtual bool is_open() const noexcept = 0;
  virtual bool is_bound() const noexcept = 0;

  /// The largest datagram `send()` can carry. Known before `open()` and the same for the life of the socket: ScorpioUdp
  /// compares it with the packet size the application asks for.
  virtual size_t max_datagram_size() const noexcept {
    return SCU_UDP_MAX_PACKET_SIZE;
  }

  /**
   * Makes the socket ready to send and receive.
   * \return An error that says what is wrong (e.g. which device is missing), `ScorpioUdp::panic_message()` shows it.
   * ScorpioUdp does not try again: `start()` returns false and the application has to create a new ScorpioUdp.
   */
  virtual Expected<Success, std::string> open() = 0;

  /**
   * Closes the socket and forgets its binding. A `receive()` or `send()` blocked on another thread must return soon
   * after, `receive()` with an error: ScorpioUdp joins those threads when it stops.
   * \return false when the socket was not open.
   */
  virtual bool close() noexcept = 0;

  /// Sets the address peers reach this socket at
  virtual Expected<Success, std::string> bind(Ipv4 local_ip, Port local_port) = 0;

  /**
   * Sends one datagram.
   * \return `size`, also when a passing problem (full buffers, link down for a moment) lost the datagram: ScorpioUdp
   * retransmits what matters. An error is final, ScorpioUdp panics and stops. Any other count fails an assertion.
   */
  virtual Expected<size_t, std::string> send(
    const uint8_t* data,
    size_t size,
    Ipv4 remote_ip,
    Port remote_port) = 0;

  /**
   * Waits for one datagram and writes it to `data`, which has room for `size` bytes.
   * \return Its size and sender. `byte_count` 0 means that nothing arrived and the caller should try again; it is
   * called again at once, so wait before returning that. An error is final, ScorpioUdp panics and stops.
   */
  virtual Expected<UdpMessageInfo, std::string> receive(uint8_t* data, size_t size) = 0;

protected:
  DatagramSocket() = default;
};
}  // namespace scorpio_utils::network
