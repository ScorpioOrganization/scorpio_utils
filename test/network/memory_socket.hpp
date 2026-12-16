#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/types.hpp"

// Two sockets joined in memory: what one sends the other receives, at once and in order. Nothing of the operating
// system is involved. A test can make a socket lose packets or fail.
class MemorySocket final : public scorpio_utils::network::DatagramSocket {
  using Ipv4 = scorpio_utils::network::Ipv4;
  using Port = scorpio_utils::network::Port;
  using UdpMessageInfo = scorpio_utils::network::UdpMessageInfo;
  template<typename T>
  using Result = scorpio_utils::Expected<T, std::string>;

  struct Inbox {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::pair<UdpMessageInfo, std::vector<uint8_t>>> packets;
    std::optional<std::string> error;
    std::optional<std::string> open_error;
    bool open = false;
    bool receiving = false;
    bool block_send = false;
    bool sending = false;
  };

  const std::shared_ptr<Inbox> _inbox;
  const std::shared_ptr<Inbox> _peer_inbox;
  // Who the peer sees as the sender; bind() changes it
  std::atomic<uint32_t> _ip;
  std::atomic<Port> _port;
  std::atomic<bool> _is_bound{ false };
  std::atomic<size_t> _drop_every{ 0 };
  std::atomic<size_t> _dropped{ 0 };
  std::atomic<size_t> _max_datagram_size{ SCU_UDP_MAX_PACKET_SIZE };
  std::atomic<bool> _was_opened{ false };
  std::atomic<uint32_t> _drop_percent{ 0 };
  size_t _sent = 0;  // Only used by the sending thread
  std::mt19937 _random;  // The same

public:
  struct SentPacket {
    std::chrono::steady_clock::time_point time;
    std::vector<uint8_t> data;
  };

private:
  mutable std::mutex _history_mutex;
  std::vector<SentPacket> _history;

public:
  MemorySocket(std::shared_ptr<Inbox> inbox, std::shared_ptr<Inbox> peer_inbox, Port port)
  : _inbox(std::move(inbox)), _peer_inbox(std::move(peer_inbox)), _ip(scorpio_utils::network::localhost.ip()),
    _port(port) { }

  static std::pair<std::shared_ptr<MemorySocket>, std::shared_ptr<MemorySocket>> create_pair() {
    auto first = std::make_shared<Inbox>();
    auto second = std::make_shared<Inbox>();
    return { std::make_shared<MemorySocket>(first, second, Port{ 1 }),
      std::make_shared<MemorySocket>(second, first, Port{ 2 }) };
  }

  // Loses every n-th packet sent from now on, 0 loses none
  void drop_every(size_t n) { _drop_every.store(n); }
  // Loses this share of the packets sent from now on, the same ones in every run. Unlike drop_every() it cannot hit the
  // same packet again and again because the traffic repeats itself.
  void drop_percent(uint32_t percent) { _drop_percent.store(percent); }
  size_t dropped() const { return _dropped.load(); }

  // The largest datagram this socket says it can carry. Call it before anything else.
  void set_max_datagram_size(size_t size) { _max_datagram_size.store(size); }

  // True once open() worked, also after close()
  bool was_opened() const { return _was_opened.load(); }

  // Every packet sent so far, the lost ones too
  std::vector<SentPacket> history() const {
    std::lock_guard lock(_history_mutex);
    return _history;
  }

  // Makes open() fail with this error, std::nullopt makes it work again
  void fail_open(std::optional<std::string> error) {
    std::lock_guard lock(_inbox->mutex);
    _inbox->open_error = std::move(error);
  }

  // Makes receive() fail from now on
  void fail_receive(std::string error) {
    std::lock_guard lock(_inbox->mutex);
    _inbox->error = std::move(error);
    _inbox->changed.notify_all();
  }

  // True while a thread waits in receive()
  bool is_receiving() const {
    std::lock_guard lock(_inbox->mutex);
    return _inbox->receiving;
  }

  // Makes send() wait from now on until the socket is closed, and fail then: a link that is stuck
  void block_send() {
    std::lock_guard lock(_inbox->mutex);
    _inbox->block_send = true;
  }

  // True while a thread waits in a blocked send()
  bool is_sending() const {
    std::lock_guard lock(_inbox->mutex);
    return _inbox->sending;
  }

  bool is_open() const noexcept override {
    std::lock_guard lock(_inbox->mutex);
    return _inbox->open;
  }

  bool is_bound() const noexcept override { return _is_bound.load(); }

  size_t max_datagram_size() const noexcept override { return _max_datagram_size.load(); }

  Result<scorpio_utils::Success> open() override {
    std::lock_guard lock(_inbox->mutex);
    if (_inbox->open_error) {
      return scorpio_utils::Unexpected(std::string(*_inbox->open_error));
    }
    _inbox->open = true;
    _was_opened.store(true);
    return scorpio_utils::Success();
  }

  bool close() noexcept override {
    std::lock_guard lock(_inbox->mutex);
    _inbox->changed.notify_all();
    _is_bound.store(false);
    return std::exchange(_inbox->open, false);
  }

  Result<scorpio_utils::Success> bind(Ipv4 local_ip, Port local_port) override {
    _ip.store(local_ip.ip());
    _port.store(local_port);
    _is_bound.store(true);
    return scorpio_utils::Success();
  }

  Result<size_t> send(const uint8_t* data, size_t size, Ipv4, Port) override {
    if (size > _max_datagram_size.load()) {
      return scorpio_utils::Unexpected(std::string("Datagram is too large for this socket"));
    }
    {
      std::unique_lock lock(_inbox->mutex);
      _inbox->sending = _inbox->block_send;
      _inbox->changed.wait(lock, [this] { return !_inbox->open || !_inbox->block_send; });
      _inbox->sending = false;
      if (!_inbox->open) {
        return scorpio_utils::Unexpected(std::string("Socket is closed"));
      }
    }
    {
      std::lock_guard lock(_history_mutex);
      _history.push_back({ std::chrono::steady_clock::now(), std::vector<uint8_t>(data, data + size) });
    }
    const auto drop_every = _drop_every.load();
    const auto drop_percent = _drop_percent.load();
    if ((drop_every != 0 && ++_sent % drop_every == 0) || (drop_percent != 0 && _random() % 100 < drop_percent)) {
      _dropped.fetch_add(1);
      return size;
    }
    std::lock_guard lock(_peer_inbox->mutex);
    _peer_inbox->packets.emplace_back(
      UdpMessageInfo{ size, Ipv4(_ip.load()), _port.load() }, std::vector<uint8_t>(data, data + size));
    _peer_inbox->changed.notify_all();
    return size;
  }

  Result<UdpMessageInfo> receive(uint8_t* data, size_t size) override {
    std::unique_lock lock(_inbox->mutex);
    _inbox->receiving = true;
    _inbox->changed.wait(lock, [this] {
        return !_inbox->open || _inbox->error || !_inbox->packets.empty();
    });
    _inbox->receiving = false;
    if (_inbox->error) {
      return scorpio_utils::Unexpected(std::string(*_inbox->error));
    }
    if (!_inbox->open) {
      return scorpio_utils::Unexpected(std::string("Socket is closed"));
    }
    auto [info, packet] = std::move(_inbox->packets.front());
    _inbox->packets.pop_front();
    if (packet.size() > size) {
      return scorpio_utils::Unexpected(std::string("Buffer is too small to receive message"));
    }
    std::copy(packet.begin(), packet.end(), data);
    return info;
  }
};
