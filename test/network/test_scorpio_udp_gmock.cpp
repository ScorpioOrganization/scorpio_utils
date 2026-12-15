#include <gtest/gtest.h>
#include <cstring>
#include <memory>
#include <string>
#include <tuple>
#include "scorpio_utils/threading/signal.hpp"

#if !defined(SCORPIO_UTILS_MOCK_TIME) || SCORPIO_UTILS_MOCK_TIME != 1
# error "SCORPIO_UTILS_MOCK_TIME must be defined to 1 to compile this test"
#endif
#include "scorpio_utils/network/scorpio_udp.hpp"
#include "gmock_socket.hpp"
#include "scorpio_udp_threads.hpp"

using std::literals::string_literals::operator""s;
using scorpio_utils::network::ScorpioUdp;
using scorpio_utils::network::Ipv4;
using scorpio_utils::network::Port;
using scorpio_utils::Expected;
using scorpio_utils::Unexpected;
using scorpio_utils::Success;
using scorpio_utils::network::UdpMessageInfo;
using scorpio_utils::threading::Signal;
using scorpio_utils::network::Code;

using testing::Return;
using testing::Eq;
using testing::Gt;
using testing::Ge;
using testing::Ne;
using testing::Le;
using testing::AtMost;
using testing::AtLeast;
using testing::_;

// ScorpioUdp shares the socket and lets go of it on its own thread, a moment after close(). gmock reports a mock that
// is still alive at exit as leaked, so wait for that.
[[maybe_unused]] static auto* const scorpio_udp_threads_environment =
  ::testing::AddGlobalTestEnvironment(new WaitForScorpioUdpThreads());

#define SOCKET_COMMON_SETUP \
  const auto socket_ptr = std::make_shared<GmockSocket>(); \
  auto& socket = *socket_ptr; \
  Ipv4 ip(4, 3, 2, 1); \
  Port port = 1234; \
  Signal stop; \
  auto time_provider = ScorpioUdp::get_time_provider(); \
  EXPECT_CALL(socket, open()) \
  .Times(1) \
  .WillOnce(Return(Success::instance())); \
  EXPECT_CALL(socket, is_bound()) \
  .Times(1) \
  .WillOnce(Return(false)); \
  EXPECT_CALL(socket, bind(Eq(ip), Eq(port))) \
  .Times(1) \
  .WillOnce(Return(Success::instance())); \
  EXPECT_CALL(socket, close()) \
  .Times(1) \
  .WillOnce([&stop] { \
      stop.notify_one(); \
      return true; \
  }); \
  EXPECT_CALL(socket, is_open()) \
  .WillRepeatedly(Return(true));

#define CREATE_SCORPIO_UDP \
  auto scorpio_udp = ScorpioUdp::create(socket_ptr); \
  ASSERT_TRUE(scorpio_udp->start()); \
  ASSERT_TRUE(scorpio_udp->listen(ip, port))

// Dropping the last owning reference does not synchronously destroy the ScorpioUdp:
// the processing thread holds a self-reference for the whole body of each loop
// iteration and blocks inside eager_select, which only returns when a channel is
// ready or its EagerSelectTimeout elapses. Under the mock (frozen) time provider the
// timeout never fires on its own, so the thread would park forever holding that
// reference and ~ScorpioUdp (which calls socket.close()) would never run. Keep
// ticking mock time so the thread keeps returning from eager_select, drops the
// reference and runs teardown, until the ScorpioUdp has let go of the socket. Its destructor
// joins the threads that use the socket first, so nothing calls the mock (or uses `stop`,
// which lives on the stack of the test) after that. close() alone is too early to return:
// the receiver thread may not even have called receive() yet.
#define CLOSE_SCORPIO_UDP \
  scorpio_udp.reset(); \
  for (int _close_wait = 0; _close_wait < 5000 && socket_ptr.use_count() != 1; ++_close_wait) { \
    time_provider->advance_time(SCU_UDP_HEARTBEAT_PERIOD); \
    std::this_thread::sleep_for(std::chrono::milliseconds(1)); \
  } \
  EXPECT_EQ(socket_ptr.use_count(), 1) << "ScorpioUdp was not destroyed"

TEST(ScorpioUdpGmock, Listen) {
  SOCKET_COMMON_SETUP;

  EXPECT_CALL(socket, receive(Ne(nullptr), Gt(0)))
  .Times(AtMost(1))  // This test is not about receive, so allow zero calls
  .WillOnce([&stop](uint8_t*, size_t) -> Expected<UdpMessageInfo, std::string>
    {
      stop.wait();
      return "Failed to receive data"s;
    });

  auto scorpio_udp = ScorpioUdp::create(socket_ptr); \
  EXPECT_TRUE(scorpio_udp->start()); \
  auto result = scorpio_udp->listen(ip, port);
  EXPECT_TRUE(result.is_ok()) << "Failed to listen: " << result.err_value();
  EXPECT_EQ(time_provider->get_time_offset(), SCU_UDP_HEARTBEAT_PERIOD / 2);

  time_provider->advance_time(SCU_UDP_TIMEOUT);

  CLOSE_SCORPIO_UDP;
}

// TEST(ScorpioUdpGmock, Connect) {
// std::atomic<size_t> seq_num{ 0 };
// const auto connect_packet_opt =
// generate_packets(
// std::nullopt,
// seq_num, Code::CONNECT,
// { SCU_AS(uint8_t, Code::ConnectSubCommands::CONNECT) }
// );
// ASSERT_TRUE(connect_packet_opt.has_value());
// ASSERT_EQ(connect_packet_opt->second.size(), 1);
// ASSERT_EQ(connect_packet_opt->second[0].size(), 2);
// const auto& connect_packet = connect_packet_opt->second[0];

// const auto connect_accept_opt =
// generate_packets(
// std::nullopt,
// seq_num, Code::CONNECT,
// { SCU_AS(uint8_t, Code::ConnectSubCommands::ACCEPTED) }
// );
// ASSERT_TRUE(connect_accept_opt.has_value());
// ASSERT_EQ(connect_accept_opt->second.size(), 1);
// ASSERT_EQ(connect_accept_opt->second[0].size(), 2);
// const auto& connect_accept_packet = connect_accept_opt->second[0];

// const auto disconnect_opt =
// generate_packets(
// std::nullopt,
// seq_num, Code::DISCONNECT,
// { SCU_AS(uint8_t, Code::DisconnectSubCommands::DISCONNECT) }
// );
// ASSERT_TRUE(disconnect_opt.has_value());
// ASSERT_EQ(disconnect_opt->second.size(), 1);
// ASSERT_EQ(disconnect_opt->second[0].size(), 2);
// const auto& disconnect_packet = disconnect_opt->second[0];

// const auto disconnect_accept_opt =
// generate_packets(
// std::nullopt,
// seq_num, Code::DISCONNECT,
// { SCU_AS(uint8_t, Code::DisconnectSubCommands::ACCEPTED) }
// );
// ASSERT_TRUE(disconnect_accept_opt.has_value());
// ASSERT_EQ(disconnect_accept_opt->second.size(), 1);
// ASSERT_EQ(disconnect_accept_opt->second[0].size(), 2);
// const auto& disconnect_accept_packet = disconnect_accept_opt->second[0];

// SOCKET_COMMON_SETUP;

// Signal connection_attempted;
// Signal disconnect_attempted;

// Ipv4 remote_ip(1, 2, 3, 4);
// Port remote_port = 4321;

// EXPECT_CALL(socket, send(Ne(nullptr), Le(2), Eq(remote_ip), Eq(remote_port)))
// .WillOnce([&connection_attempted, &connect_packet](uint8_t* packet, size_t s, Ipv4, Port) -> Expected<size_t,
// std::string> {
// EXPECT_EQ(s, 2);
// if (s != 2) {
// return 0;
// }
// connection_attempted.notify_one();
// EXPECT_EQ(connect_packet[0], packet[0]);
// EXPECT_EQ(connect_packet[1], packet[1]);
// connection_attempted.notify_one();
// return 2;
// })
// .WillRepeatedly([&disconnect_attempted, &disconnect_packet](uint8_t* packet, size_t s, Ipv4,
// Port) -> Expected<size_t, std::string> {
// if (s == 1) {
// return 1;
// }
// disconnect_attempted.notify_one();
// EXPECT_EQ(disconnect_packet[0], packet[0]);
// EXPECT_EQ(disconnect_packet[1], packet[1]);
// return 2;
// });

// EXPECT_CALL(socket, receive(Ne(nullptr), Ge(2)))
// .WillOnce([&connection_attempted, &connect_accept_packet, remote_ip, remote_port](uint8_t* dest,
// size_t) -> Expected<UdpMessageInfo,
// std::string> {
// connection_attempted.wait();
// std::memcpy(dest, connect_accept_packet.data(), connect_accept_packet.size());
// return UdpMessageInfo{ 2, remote_ip, remote_port };
// })
// .WillRepeatedly([&disconnect_attempted, &disconnect_accept_packet, remote_ip, remote_port](uint8_t* dest,
// size_t) -> Expected<UdpMessageInfo, std::string> {
// disconnect_attempted.wait();
// std::memcpy(dest, disconnect_accept_packet.data(), disconnect_accept_packet.size());
// return UdpMessageInfo{ 2, remote_ip, remote_port };
// });

// CREATE_SCORPIO_UDP;

// auto connection = scorpio_udp->connect(remote_ip, remote_port);
// std::this_thread::sleep_for(std::chrono::milliseconds(1000));
// connection.reset();
// std::this_thread::sleep_for(std::chrono::milliseconds(100));

// CLOSE_SCORPIO_UDP;
// }
