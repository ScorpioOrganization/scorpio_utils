#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <tuple>

#include "scorpio_utils/decorators.hpp"
#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/threading/atomic_shared_ptr.hpp"
#include "scorpio_utils/types.hpp"

namespace scorpio_utils::network {
/// DatagramSocket over an IPv4 UDP socket of the operating system
class UdpSocket final : public DatagramSocket {
  // Everyone who uses the descriptor holds a reference, the last one closes it. Closed earlier, its number could belong
  // to another file or socket by the time a thread passes it to the system.
  struct Descriptor {
    const int fd;
    std::atomic<bool> is_bound;

    SCU_ALWAYS_INLINE explicit Descriptor(int descriptor)
    : fd(descriptor), is_bound(false) { }
    ~Descriptor();

    SCU_UNCOPYBLE(Descriptor);
    SCU_UNMOVABLE(Descriptor);
  };

  // Null while the socket is closed
  threading::AtomicSharedPtr<Descriptor> _descriptor;

public:
  UdpSocket() = default;

  explicit UdpSocket(bool open);

  UdpSocket(Ipv4 local_ip, Port local_port);

  UdpSocket(UdpSocket&&);
  UdpSocket& operator=(UdpSocket&&);
  SCU_ALWAYS_INLINE ~UdpSocket() override {
    std::ignore = close();
  }

  SCU_ALWAYS_INLINE bool is_open() const noexcept override {
    return _descriptor.load() != nullptr;
  }

  Expected<Success, std::string> open() override;

  /**
   * Does not wait for `send()` and `receive()` on other threads, but wakes them. The descriptor, and with it the port,
   * is released once they have returned.
   */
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

  /// Lets `receive()` return with a `byte_count` of 0 when nothing arrives within `timeout` ns (rounded up to
  /// microseconds). A socket waits forever until this is called, and again once it is opened anew.
  Expected<Success, std::string> set_receive_timeout(int64_t timeout);

  SCU_ALWAYS_INLINE bool is_bound() const noexcept override {
    const auto descriptor = _descriptor.load();
    return descriptor && descriptor->is_bound.load(std::memory_order_relaxed);
  }
};
}  // namespace scorpio_utils::network
