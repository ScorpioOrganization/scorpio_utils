#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "scorpio_utils/assert.hpp"
#include "scorpio_utils/decorators.hpp"
#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/threading/channel.hpp"
#include "scorpio_utils/types.hpp"

using std::literals::string_literals::operator""s;

// A socket whose traffic a test scripts: it takes what ScorpioUdp sent from one queue and puts what ScorpioUdp should
// receive into another. The results of open(), bind() and send() can be set in advance.
class ScriptedSocket final : public scorpio_utils::network::DatagramSocket {
  using Ipv4 = scorpio_utils::network::Ipv4;
  using Port = scorpio_utils::network::Port;
  using UdpMessageInfo = scorpio_utils::network::UdpMessageInfo;
  using Success = scorpio_utils::Success;
  template<typename T, typename E>
  using Expected = scorpio_utils::Expected<T, E>;
  template<typename T>
  using Queue = scorpio_utils::threading::Channel<T, 1024 * 1024>;

  Queue<std::tuple<Ipv4, Port, std::vector<uint8_t>>> _send_queue;
  Queue<std::tuple<Expected<UdpMessageInfo, std::string>, std::vector<uint8_t>>> _receive_queue;
  Queue<Expected<Success, std::string>> _next_open_result;
  Queue<Expected<size_t, std::string>> _next_send_result;
  Queue<Expected<Success, std::string>> _next_bind_result;
  std::atomic<uint32_t> _bound_ip;
  std::atomic<uint16_t> _bound_port;
  std::atomic<bool> _is_open;
  std::atomic<bool> _is_bound;

public:
  ScriptedSocket()
  : _is_open(false), _is_bound(false) { }
  ~ScriptedSocket() override {
    close_channels();
  }

  bool is_open() const noexcept override {
    return _is_open.load(std::memory_order_relaxed);
  }
  bool is_bound() const noexcept override {
    return _is_bound.load(std::memory_order_relaxed);
  }
  Expected<Success, std::string> open() override {
    if (auto result = _next_open_result.receive()) {
      if (result->is_ok()) {
        _is_open.store(true, std::memory_order_relaxed);
      }
      return std::move(*result);
    }
    if (is_open()) {
      return "Already opened"s;
    }
    _is_open.store(true, std::memory_order_relaxed);
    return Success();
  }

  bool close() noexcept override {
    return _is_open.exchange(false);
  }

  Expected<Success, std::string> bind(
    Ipv4 local_ip,
    Port local_port) override {
    if (SCU_UNLIKELY(!is_open())) {
      return scorpio_utils::Unexpected("Socket is not valid"s);
    }
    if (is_bound()) {
      return scorpio_utils::Unexpected("Socket is already bound"s);
    }
    if (auto result = _next_bind_result.receive()) {
      if (result->is_ok()) {
        _bound_ip.store(local_ip.ip(), std::memory_order_relaxed);
        _bound_port.store(local_port, std::memory_order_relaxed);
        _is_bound.store(true, std::memory_order_relaxed);
      }
      return std::move(*result);
    }
    _bound_ip.store(local_ip.ip(), std::memory_order_relaxed);
    _bound_port.store(local_port, std::memory_order_relaxed);
    _is_bound.store(true, std::memory_order_relaxed);
    return Success();
  }

  Expected<size_t, std::string> send(
    const uint8_t* data,
    size_t size,
    Ipv4 remote_ip,
    Port remote_port) override {
    if (SCU_UNLIKELY(!is_open())) {
      return scorpio_utils::Unexpected("Socket is not valid"s);
    }
    _send_queue.send<true>({ remote_ip, remote_port, std::vector<uint8_t>(data, data + size) });
    if (auto result = _next_send_result.receive()) {
      return *result;
    }
    return size;
  }

  Expected<UdpMessageInfo, std::string> receive(uint8_t* data, size_t size) override {
    if (SCU_UNLIKELY(!is_open())) {
      return scorpio_utils::Unexpected("Socket is closed"s);
    }
    auto [return_value, data_to_send] = _receive_queue.receive<true>();
    SCU_ASSERT(size >= data_to_send.size(),
        "Artificial packet is larger than receiver buffer: " << size << " < " << data_to_send.size());
    std::memcpy(data, data_to_send.data(), data_to_send.size());
    return return_value;
  }

  template<bool Wait = false>
  auto add_to_receive_queue(Expected<UdpMessageInfo, std::string> return_value, std::vector<uint8_t> data) {
    return _receive_queue.send<Wait>({ std::move(return_value), std::move(data) });
  }

  template<bool Wait = false>
  auto add_next_open_result(Expected<Success, std::string> return_value) {
    return _next_open_result.send<Wait>(std::move(return_value));
  }

  template<bool Wait = false>
  auto add_next(Expected<size_t, std::string> value) {
    return _next_send_result.send<Wait>(std::move(value));
  }

  template<bool Wait = false>
  auto add_next_bind_result(Expected<Success, std::string> return_value) {
    return _next_bind_result.send<Wait>(std::move(return_value));
  }

  template<bool Wait = false>
  auto get_from_send_queue() {
    return _send_queue.receive<Wait>();
  }

  void close_channels() noexcept {
    _send_queue.close();
    _receive_queue.close();
    _next_open_result.close();
    _next_send_result.close();
  }

  auto get_send_queue_available() const noexcept {
    return _send_queue.available();
  }

  auto get_bound_ip() const noexcept {
    return _bound_ip.load(std::memory_order_relaxed);
  }

  auto get_bound_port() const noexcept {
    return _bound_port.load(std::memory_order_relaxed);
  }
};
