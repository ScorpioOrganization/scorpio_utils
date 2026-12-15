#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <tuple>

#include "scorpio_utils/decorators.hpp"
#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/types.hpp"

namespace scorpio_utils::network {
/// DatagramSocket over an IPv4 UDP socket of the operating system
class UdpSocket final : public DatagramSocket {
  std::atomic<int> _socket_fd;
  std::atomic<bool> _is_bound;

public:
  SCU_ALWAYS_INLINE UdpSocket()
  : _socket_fd(-1), _is_bound(false) { }

  explicit UdpSocket(bool open);

  UdpSocket(Ipv4 local_ip, Port local_port);

  UdpSocket(UdpSocket&&);
  UdpSocket& operator=(UdpSocket&&);
  SCU_ALWAYS_INLINE ~UdpSocket() override {
    std::ignore = close();
  }

  SCU_ALWAYS_INLINE bool is_open() const noexcept override {
    return _socket_fd.load(std::memory_order_relaxed) >= 0;
  }

  Expected<Success, std::string> open() override;

  bool close() noexcept override;

  Expected<Success, std::string> bind(
    Ipv4 local_ip,
    Port local_port) override;

  Expected<size_t, std::string> send(
    const uint8_t* data,
    size_t size,
    Ipv4 remote_ip,
    Port remote_port) override;

  Expected<UdpMessageInfo, std::string> receive(uint8_t* data, size_t size) override;

  SCU_ALWAYS_INLINE bool is_bound() const noexcept override {
    return _is_bound.load(std::memory_order_relaxed);
  }
};
}  // namespace scorpio_utils::network
