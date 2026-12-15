#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/types.hpp"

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
 * - A datagram may be lost, duplicated or reordered, but never arrives truncated, merged or corrupted. Datagrams of up
 *   to SCU_UDP_MAX_PACKET_SIZE bytes must fit: a link with smaller frames splits and joins them itself.
 * - `receive()` runs on one thread and `send()` on another, while any thread may call `is_open()` and `close()`.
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

  /// Makes the socket ready to send and receive
  virtual Expected<Success, std::string> open() = 0;

  /**
   * Closes the socket. A `receive()` blocked on another thread must return an error soon after: ScorpioUdp joins that
   * thread when it stops.
   * \return false when the socket was not open.
   */
  virtual bool close() noexcept = 0;

  /// Sets the address peers reach this socket at
  virtual Expected<Success, std::string> bind(Ipv4 local_ip, Port local_port) = 0;

  /**
   * Sends one datagram.
   * \return `size`, also when a passing problem (full buffers, link down for a moment) lost the datagram: ScorpioUdp
   * retransmits what matters. An error is final, ScorpioUdp panics and stops.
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
