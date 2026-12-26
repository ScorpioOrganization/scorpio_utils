#include "scorpio_utils/network/udp.hpp"

extern "C" {
  #include <netinet/in.h>
  #include <sys/socket.h>
  #include <sys/time.h>
  #include <unistd.h>
};

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "scorpio_utils/decorators.hpp"

using std::literals::string_literals::operator""s;
using scorpio_utils::Expected;
using scorpio_utils::Success;
using scorpio_utils::network::UdpMessageInfo;
using scorpio_utils::network::UdpSocket;

UdpSocket::Descriptor::~Descriptor() {
  std::ignore = ::close(fd);
}

UdpSocket::UdpSocket(bool open)
: UdpSocket() {
  if (open) {
    std::ignore = this->open();
  }
}

UdpSocket::UdpSocket(Ipv4 local_ip, Port local_port)
: UdpSocket() {
  if (open().is_ok()) {
    std::ignore = bind(local_ip, local_port);
  }
}

Expected<Success, std::string> UdpSocket::open() {
  std::ignore = close();
  const int fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (SCU_UNLIKELY(fd < 0)) {
    return Unexpected("Failed to create UDP socket: "s + std::strerror(errno));
  }
  _descriptor.store(std::make_shared<Descriptor>(fd));
  return Success::instance();
}

bool UdpSocket::close() noexcept {
  const auto descriptor = _descriptor.exchange(nullptr);
  if (!descriptor) {
    return false;
  }
  // Wakes a receive() that waits on another thread, and lets one that is about to wait return at once
  std::ignore = ::shutdown(descriptor->fd, SHUT_RDWR);
  return true;
}

Expected<Success, std::string> UdpSocket::bind(
  Ipv4 local_ip,
  Port local_port) {
  const auto descriptor = _descriptor.load();
  if (SCU_UNLIKELY(!descriptor)) {
    return Unexpected("Socket is not valid"s);
  }
  if (descriptor->is_bound.load(std::memory_order_relaxed)) {
    return Unexpected("Socket is already bound"s);
  }
  struct sockaddr_in addr;
  std::memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = local_ip.ip_network();
  addr.sin_port = htons(local_port);
  if (::bind(descriptor->fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr))) {
    return Unexpected("Failed to bind UDP socket: "s + std::strerror(errno));
  }
  descriptor->is_bound.store(true, std::memory_order_relaxed);
  return Success::instance();
}

UdpSocket::UdpSocket(UdpSocket&& other)
: _descriptor(other._descriptor.exchange(nullptr)) {
}

UdpSocket& UdpSocket::operator=(UdpSocket&& other) {
  if (this != &other) {
    std::ignore = close();
    _descriptor.store(other._descriptor.exchange(nullptr));
  }
  return *this;
}

Expected<Success, std::string> UdpSocket::set_receive_timeout(int64_t timeout) {
  const auto descriptor = _descriptor.load();
  if (SCU_UNLIKELY(!descriptor)) {
    return Unexpected("Socket is not valid"s);
  }
  // Rounded up: 0 us means no timeout at all
  const auto microseconds = std::max<int64_t>(1, timeout / 1'000 + (timeout % 1'000 > 0 ? 1 : 0));
  struct timeval value;
  value.tv_sec = SCU_AS(decltype(value.tv_sec), microseconds / 1'000'000);
  value.tv_usec = SCU_AS(decltype(value.tv_usec), microseconds % 1'000'000);
  if (::setsockopt(descriptor->fd, SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value)) != 0) {
    return Unexpected("Failed to set the receive timeout: "s + std::strerror(errno));
  }
  return Success::instance();
}

SCU_HOT Expected<size_t, std::string> UdpSocket::send(
  const uint8_t* data,
  size_t size,
  Ipv4 remote_ip,
  Port remote_port) {
  const auto descriptor = _descriptor.load();
  if (SCU_UNLIKELY(!descriptor)) {
    return Unexpected("Socket is not valid"s);
  }
  struct sockaddr_in addr;
  std::memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = remote_ip.ip_network();
  addr.sin_port = htons(remote_port);
  for (int attempt = 0; ; ++attempt) {
    const auto count = ::sendto(descriptor->fd, data, size, 0, reinterpret_cast<struct sockaddr*>(&addr),
      sizeof(addr));
    if (SCU_LIKELY(count >= 0)) {
      return SCU_AS(size_t, count);
    }
    switch (errno) {
      case EINTR:
        continue;
      case EAGAIN:
      case ENOBUFS:
        // Local buffers momentarily full - give the kernel a moment, then treat
        // the packet as lost if it still does not fit.
        if (attempt < 3) {
          std::this_thread::sleep_for(std::chrono::microseconds(100));
          continue;
        }
        [[fallthrough]];
      case ENETUNREACH:
      case EHOSTUNREACH:
      case ENETDOWN:
      case EPERM:
      case ECONNREFUSED:
        // Transient network conditions (interface flap, firewall hiccup, ICMP
        // bounce). Report the datagram as sent: for UDP a dropped packet is
        // normal loss the reliable layer recovers from, while surfacing an error
        // here would panic and kill the whole stack.
        return size;
      default:
        return Unexpected("Failed to send data: "s + std::strerror(errno));
    }
  }
}

SCU_HOT Expected<UdpMessageInfo, std::string> UdpSocket::receive(
  uint8_t* data,
  size_t size) {
  const auto descriptor = _descriptor.load();
  if (SCU_UNLIKELY(!descriptor)) {
    return Unexpected("Socket is closed"s);
  }
  struct sockaddr_in addr;
  socklen_t addr_len = sizeof(addr);
  auto count = ::recvfrom(descriptor->fd, data, size, 0, reinterpret_cast<struct sockaddr*>(&addr),
      &addr_len);
  if (SCU_UNLIKELY(count < 0)) {
    switch (errno) {
      case EINTR:
      case EAGAIN:
      case ECONNREFUSED: {
          // Transient (signal, timeout, ICMP bounce from an earlier send): report
          // an empty datagram so the receiver loop just carries on, instead of
          // panicking the whole stack over a recoverable condition.
          UdpMessageInfo empty_info;
          empty_info.byte_count = 0;
          empty_info.remote_ip = Ipv4();
          empty_info.remote_port = 0;
          return empty_info;
        }
      default:
        return Unexpected("Failed to receive data: "s + std::strerror(errno));
    }
  }
  UdpMessageInfo msg_info;
  msg_info.remote_ip = Ipv4::from_network(addr.sin_addr.s_addr);
  msg_info.remote_port = ntohs(addr.sin_port);
  msg_info.byte_count = SCU_AS(size_t, count);
  return msg_info;
}
