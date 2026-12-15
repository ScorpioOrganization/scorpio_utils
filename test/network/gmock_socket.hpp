#pragma once

#include <cstdint>
#include <string>

#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/ip.hpp"
#include "scorpio_utils/testing/gmock.hpp"
#include "scorpio_utils/types.hpp"

// A socket for gmock expectations
class GmockSocket : public scorpio_utils::network::DatagramSocket {
  using Ipv4 = scorpio_utils::network::Ipv4;
  using Port = scorpio_utils::network::Port;
  using UdpMessageInfo = scorpio_utils::network::UdpMessageInfo;
  template<typename T>
  using Result = scorpio_utils::Expected<T, std::string>;

public:
  MOCK_METHOD(bool, is_open, (), (const, noexcept, override));
  MOCK_METHOD(bool, is_bound, (), (const, noexcept, override));
  MOCK_METHOD(Result<scorpio_utils::Success>, open, (), (override));
  MOCK_METHOD(bool, close, (), (noexcept, override));
  MOCK_METHOD(Result<scorpio_utils::Success>, bind, (Ipv4 local_ip, Port local_port), (override));
  MOCK_METHOD(Result<size_t>, send, (const uint8_t * data, size_t size, Ipv4 remote_ip, Port remote_port), (override));
  MOCK_METHOD(Result<UdpMessageInfo>, receive, (uint8_t * data, size_t size), (override));
};
