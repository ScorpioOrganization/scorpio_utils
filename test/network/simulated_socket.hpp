#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <tuple>

#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/types.hpp"

// A socket on a network simulated inside the test process: sockets reach each other by address like UdpSocket does,
// and packets arrive after a random delay, so out of order. Interface and behaviour otherwise match UdpSocket.
class SimulatedSocket final : public scorpio_utils::network::DatagramSocket {
  using Ipv4 = scorpio_utils::network::Ipv4;
  using Port = scorpio_utils::network::Port;

  std::atomic<int> _socket_fd;
  std::atomic<bool> _is_bound;

public:
  // The simulated link
  static constexpr uint64_t DELAY_MIN_NS = 10'000'000;
  static constexpr uint64_t DELAY_MAX_NS = 100'000'000;

  SimulatedSocket()
  : _socket_fd(-1), _is_bound(false) { }
  explicit SimulatedSocket(bool open);
  SimulatedSocket(Ipv4 local_ip, Port local_port);
  SimulatedSocket(SimulatedSocket&&);
  SimulatedSocket& operator=(SimulatedSocket&&);
  ~SimulatedSocket() override {
    std::ignore = close();
  }

  bool is_open() const noexcept override {
    return _socket_fd.load(std::memory_order_relaxed) >= 0;
  }
  bool is_bound() const noexcept override {
    return _is_bound.load(std::memory_order_relaxed);
  }
  scorpio_utils::Expected<scorpio_utils::Success, std::string> open() override;
  bool close() noexcept override;
  scorpio_utils::Expected<scorpio_utils::Success, std::string> bind(Ipv4 local_ip, Port local_port) override;
  scorpio_utils::Expected<size_t, std::string> send(
    const uint8_t* data,
    size_t size,
    Ipv4 remote_ip,
    Port remote_port) override;
  scorpio_utils::Expected<scorpio_utils::network::UdpMessageInfo, std::string> receive(
    uint8_t* data,
    size_t size) override;
};
