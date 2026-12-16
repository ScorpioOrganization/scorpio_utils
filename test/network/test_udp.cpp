#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <memory>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <variant>
#include "scorpio_utils/defer.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/udp.hpp"
#include "scorpio_utils/threading/jthread.hpp"
#include "simulated_socket.hpp"

// The simulated socket stands in for UdpSocket in other tests, so both have to pass the same tests
template<typename Socket>
class DatagramSocketTest : public ::testing::Test { };
using SocketTypes = ::testing::Types<scorpio_utils::network::UdpSocket, SimulatedSocket>;
TYPED_TEST_SUITE(DatagramSocketTest, SocketTypes, );

TYPED_TEST(DatagramSocketTest, CreateAndBind) {
  TypeParam socket;
  ASSERT_TRUE(socket.open().is_ok()) << "Failed to create UDP socket";
  ASSERT_TRUE(socket.is_open()) << "Failed to create UDP socket";

  auto bind_result = socket.bind(scorpio_utils::network::Ipv4(0x7F000001), 14345);
  ASSERT_TRUE(bind_result.ok()) << "Failed to bind UDP socket: " << bind_result.err()->get();

  EXPECT_TRUE(socket.is_bound()) << "Socket should be bound";
}

TYPED_TEST(DatagramSocketTest, SendAndReceive) {
  std::atomic<bool> server_started(false);
  std::thread server_thread([&server_started]() {
      TypeParam socket(scorpio_utils::network::Ipv4(0x7F000001), 14346);
      ASSERT_TRUE(socket.is_open()) << "Failed to create server socket";
      ASSERT_TRUE(socket.is_bound()) << "Server socket should be bound";

      uint8_t buffer[512];
      server_started.store(true, std::memory_order_relaxed);
      auto receive_result = socket.receive(buffer, sizeof(buffer));
      ASSERT_TRUE(receive_result.ok()) << "Failed to receive data: " << receive_result.err()->get();

      EXPECT_EQ(receive_result.ok_value().remote_ip, scorpio_utils::network::Ipv4(0x7F000001u));
      EXPECT_EQ(receive_result.ok_value().remote_port, 14347);
      EXPECT_EQ(receive_result.ok_value().byte_count, 11);
      EXPECT_EQ(std::string(reinterpret_cast<char*>(buffer), receive_result.ok_value().byte_count), "Hello World");
    });
  while (!server_started.load(std::memory_order_relaxed)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  TypeParam socket(scorpio_utils::network::Ipv4(0x7F000001), 14347);
  ASSERT_TRUE(socket.is_open()) << "Failed to create client socket";
  ASSERT_TRUE(socket.is_bound()) << "Client socket should be bound";
  const char* message = "Hello World";
  auto send_result = socket.send(reinterpret_cast<uint8_t*>(const_cast<char*>(message)), 11,
    scorpio_utils::network::Ipv4(0x7F000001), 14346);
  ASSERT_TRUE(send_result.is_ok()) << "Failed to send data: " << send_result.err()->get();
  EXPECT_EQ(send_result.ok()->get(), 11) << "Sent data size should match";
  server_thread.join();
}

// ScorpioUdp only knows DatagramSocket, so the whole life of a socket has to work through it. Final: code that uses
// UdpSocket directly keeps its direct calls.
TYPED_TEST(DatagramSocketTest, WorksThroughTheInterface) {
  static_assert(std::is_final_v<TypeParam>);
  const std::unique_ptr<scorpio_utils::network::DatagramSocket> sender =
    std::make_unique<TypeParam>();
  const std::unique_ptr<scorpio_utils::network::DatagramSocket> receiver =
    std::make_unique<TypeParam>();
  for (const auto& socket : { sender.get(), receiver.get() }) {
    EXPECT_FALSE(socket->is_open());
    EXPECT_FALSE(socket->is_bound());
    ASSERT_TRUE(socket->open().is_ok());
    EXPECT_TRUE(socket->is_open());
  }
  ASSERT_TRUE(sender->bind(scorpio_utils::network::localhost, 14354).is_ok());
  ASSERT_TRUE(receiver->bind(scorpio_utils::network::localhost, 14355).is_ok());
  EXPECT_TRUE(receiver->is_bound());

  const std::array<uint8_t, 3> message{ 1, 2, 3 };
  auto send_result = sender->send(message.data(), message.size(), scorpio_utils::network::localhost, 14355);
  ASSERT_TRUE(send_result.is_ok()) << send_result.err_value();
  EXPECT_EQ(send_result.ok_value(), message.size());

  std::array<uint8_t, 512> buffer{ };
  auto receive_result = receiver->receive(buffer.data(), buffer.size());
  ASSERT_TRUE(receive_result.is_ok()) << receive_result.err_value();
  EXPECT_EQ(receive_result.ok_value().byte_count, message.size());
  EXPECT_EQ(receive_result.ok_value().remote_ip, scorpio_utils::network::localhost);
  EXPECT_EQ(receive_result.ok_value().remote_port, 14354);
  EXPECT_TRUE(std::equal(message.begin(), message.end(), buffer.begin()));

  EXPECT_TRUE(receiver->close());
  EXPECT_FALSE(receiver->is_open());
  EXPECT_FALSE(receiver->close()) << "Closing twice should report that nothing was open";
}

TYPED_TEST(DatagramSocketTest, DoubleBind) {
  TypeParam socket;
  ASSERT_TRUE(socket.open().is_ok()) << "Failed to create UDP socket";
  ASSERT_TRUE(socket.is_open()) << "Failed to create UDP socket";

  auto bind_result = socket.bind(scorpio_utils::network::Ipv4(0x7F000001), 14348);
  ASSERT_TRUE(bind_result.is_ok()) << "Failed to bind UDP socket: " << bind_result.err()->get();

  EXPECT_TRUE(socket.is_bound()) << "Socket should be bound";

  auto second_bind_result = socket.bind(scorpio_utils::network::Ipv4(0x7F000001), 14348);
  EXPECT_FALSE(second_bind_result.is_ok()) << "Socket should not allow double binding";
}

TYPED_TEST(DatagramSocketTest, MoveAssignment) {
  TypeParam socket1(false);
  ASSERT_FALSE(socket1.is_open()) << "Failed to create first UDP socket";
  {
    TypeParam socket2(true);
    ASSERT_TRUE(socket2.is_open()) << "Failed to create second UDP socket";
    socket1 = std::move(socket2);
  }
  ASSERT_TRUE(socket1.is_open()) << "Socket should be valid after move assignment";
  EXPECT_FALSE(socket1.is_bound()) << "Socket should not be bound after move assignment";
  auto bind_result = socket1.bind(scorpio_utils::network::Ipv4(0x7F000001), 14349);
  EXPECT_TRUE(bind_result.ok()) << "Failed to bind UDP socket: " << bind_result.err()->get();
  EXPECT_TRUE(socket1.is_bound()) << "Socket should be bound after move assignment";
}

TYPED_TEST(DatagramSocketTest, SendAndReceiveOnClosedSocket) {
  TypeParam socket;
  ASSERT_FALSE(socket.is_open()) << "Socket should not be open";

  uint8_t buffer[512];
  auto receive_result = socket.receive(buffer, sizeof(buffer));
  EXPECT_TRUE(receive_result.is_err()) << "Receive should fail on closed socket";

  const char* message = "Hello World";
  auto send_result = socket.send(reinterpret_cast<uint8_t*>(const_cast<char*>(message)), 11,
                                 scorpio_utils::network::localhost, 14350);
  EXPECT_TRUE(send_result.is_err()) << "Send should fail on closed socket";
}

TYPED_TEST(DatagramSocketTest, CloseWhileReceiving) {
  TypeParam socket(scorpio_utils::network::localhost, 14350);
  ASSERT_TRUE(socket.open()) << "Failed to create UDP socket";

  std::atomic<bool> receive_started(false);
  std::atomic<bool> receive_finished(false);
  std::thread receive_thread([&]() {
      uint8_t buffer[512];
      receive_started.store(true, std::memory_order_relaxed);
      auto receive_result = socket.receive(buffer, sizeof(buffer));
      while (receive_result.is_ok()) {
        EXPECT_EQ(receive_result.ok_value().byte_count, 0);
        receive_result = socket.receive(buffer, sizeof(buffer));
      }
      EXPECT_TRUE(receive_result.is_err()) << "Receive should fail after socket is closed";
      receive_finished.store(true, std::memory_order_relaxed);
    });
  while (!receive_started.load(std::memory_order_relaxed)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_TRUE(socket.close()) << "Failed to close socket";
  receive_thread.join();
  EXPECT_TRUE(receive_finished.load(std::memory_order_relaxed)) <<
    "Receive thread should finish after socket is closed";
}

TYPED_TEST(DatagramSocketTest, MoveConstructor) {
  TypeParam socket1(true);
  ASSERT_TRUE(socket1.is_open()) << "Failed to create first UDP socket";
  TypeParam socket2(std::move(socket1));
  ASSERT_TRUE(socket2.is_open()) << "Socket should be valid after move construction";
  EXPECT_FALSE(socket2.is_bound()) << "Socket should not be bound after move construction";
  auto bind_result = socket2.bind(scorpio_utils::network::Ipv4(0x7F000001), 14351);
  EXPECT_TRUE(bind_result.ok()) << "Failed to bind UDP socket: " << bind_result.err()->get();
  EXPECT_TRUE(socket2.is_bound()) << "Socket should be bound after move construction";
  EXPECT_FALSE(socket1.is_open()) << "Original socket should be invalid after move construction";
}

TYPED_TEST(DatagramSocketTest, HighLoad) {
  TypeParam socket1(scorpio_utils::network::localhost, 14352);
  TypeParam socket2(scorpio_utils::network::localhost, 14353);
  ASSERT_TRUE(socket1.is_open()) << "Failed to create first UDP socket";
  ASSERT_TRUE(socket2.is_open()) << "Failed to create second UDP socket";

  constexpr size_t NUM_PACKETS = 10000;
  // The kernel drops what does not fit in the receive buffer, so a sender that never waits loses packets whenever the
  // receiver thread is slow. The default buffer fits about 220 of these packets. The queue of SimulatedSocket has no
  // limit, and waiting for its delayed packets would only make the test slow.
  constexpr size_t MAX_IN_FLIGHT =
    std::is_same_v<TypeParam, scorpio_utils::network::UdpSocket> ? 64 : NUM_PACKETS;
  // Only reached when a packet is lost
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);

  std::atomic<size_t> received(0);
  scorpio_utils::threading::JThread receiver_thread([&]() {
      std::unordered_set<uint32_t> received_values;
      uint8_t buffer[512];
      while (received_values.size() < NUM_PACKETS) {
        auto receive_result = socket1.receive(buffer, sizeof(buffer));
        if (receive_result.err()) {
          break;
        }
        if (receive_result.ok_value().byte_count == 0) {
          // A transient socket condition (EINTR/EAGAIN/ECONNREFUSED from an ICMP
          // bounce under load) now surfaces as an empty datagram instead of an
          // error - it is not a real packet, so retry without counting it.
          continue;
        }
        EXPECT_EQ(receive_result.ok_value().byte_count, 4);
        EXPECT_TRUE(received_values.insert(*reinterpret_cast<uint32_t*>(buffer)).second) <<
          "Duplicate packet received: " << *reinterpret_cast<uint32_t*>(buffer);
        received.store(received_values.size(), std::memory_order_relaxed);
      }
    });
  // Ends a receive() that waits for a lost packet, also when an assertion below leaves the test early
  SCU_DEFER([&socket1]() { socket1.close(); });

  const auto wait_until_received = [&](size_t count) {
      while (received.load(std::memory_order_relaxed) < count && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
      }
      return received.load(std::memory_order_relaxed) >= count;
    };

  for (size_t i = 0; i < NUM_PACKETS; ++i) {
    if (i >= MAX_IN_FLIGHT) {
      ASSERT_TRUE(wait_until_received(i - MAX_IN_FLIGHT + 1)) <<
        "Packets were lost: sent " << i << ", received " << received.load(std::memory_order_relaxed);
    }
    uint32_t value = static_cast<uint32_t>(i);
    auto send_result = socket2.send(reinterpret_cast<uint8_t*>(&value), sizeof(value),
                                    scorpio_utils::network::localhost, 14352);
    ASSERT_TRUE(send_result.is_ok()) << "Failed to send data: " << send_result.err()->get();
    EXPECT_EQ(send_result.ok()->get(), sizeof(value));
  }
  EXPECT_TRUE(wait_until_received(NUM_PACKETS)) <<
    "Packets were lost: sent " << NUM_PACKETS << ", received " << received.load(std::memory_order_relaxed);
}

using scorpio_utils::network::UdpSocket;

static size_t open_descriptor_count() {
  const std::filesystem::directory_iterator descriptors("/proc/self/fd");
  return static_cast<size_t>(std::distance(begin(descriptors), end(descriptors)));
}

// ScorpioUdp closes its socket while its threads use it. The number of the descriptor must stay taken until they are
// done: the system gives a free number to the next file or socket, and a late call would hit that one. Only
// ThreadSanitizer sees the number being freed too early.
TEST(UdpSocket, CloseWhileAnotherThreadReceives) {
  const auto descriptors = open_descriptor_count();
  for (size_t i = 0; i < 200; ++i) {
    UdpSocket socket(scorpio_utils::network::localhost, 14356);
    // Also: the port is free again once the thread that received on the last socket has returned
    ASSERT_TRUE(socket.is_bound()) << "Round " << i;
    std::atomic<bool> received(false);
    std::thread receiver([&]() {
        std::array<uint8_t, 16> buffer{ };
        while (socket.receive(buffer.data(), buffer.size()).is_ok()) {
          received.store(true, std::memory_order_relaxed);
        }
      });
    const std::array<uint8_t, 16> message{ };
    ASSERT_TRUE(socket.send(message.data(), message.size(), scorpio_utils::network::localhost, 14356).is_ok());
    while (!received.load(std::memory_order_relaxed)) {
      std::this_thread::yield();
    }
    EXPECT_TRUE(socket.close());
    EXPECT_FALSE(socket.is_open());
    EXPECT_FALSE(socket.is_bound());
    receiver.join();
  }
  EXPECT_EQ(open_descriptor_count(), descriptors);
}

TEST(UdpSocket, CloseWhileAnotherThreadSends) {
  const auto descriptors = open_descriptor_count();
  for (size_t i = 0; i < 200; ++i) {
    UdpSocket socket(true);
    ASSERT_TRUE(socket.is_open()) << "Round " << i;
    std::atomic<size_t> sent(0);
    std::thread sender([&]() {
        const std::array<uint8_t, 16> message{ };
        while (socket.send(message.data(), message.size(), scorpio_utils::network::localhost, 14357).is_ok()) {
          sent.fetch_add(1, std::memory_order_relaxed);
        }
      });
    while (sent.load(std::memory_order_relaxed) < 3) {
      std::this_thread::yield();
    }
    EXPECT_TRUE(socket.close());
    sender.join();
  }
  EXPECT_EQ(open_descriptor_count(), descriptors);
}

TEST(UdpSocket, ReceiveTimeout) {
  using scorpio_utils::network::localhost;
  scorpio_utils::network::UdpSocket socket;
  EXPECT_TRUE(socket.set_receive_timeout(1'000'000).is_err()) << "Not open";
  ASSERT_TRUE(socket.open().is_ok());
  ASSERT_TRUE(socket.bind(localhost, 14360).is_ok());
  uint8_t buffer[512];
  const auto waited = [&] {
      const auto start = std::chrono::steady_clock::now();
      const auto result = socket.receive(buffer, sizeof(buffer));
      EXPECT_TRUE(result.is_ok());
      EXPECT_EQ(result.ok_value().byte_count, 0u);
      return std::chrono::steady_clock::now() - start;
    };
  ASSERT_TRUE(socket.set_receive_timeout(1'200'000'000).is_ok());
  EXPECT_GE(waited(), std::chrono::milliseconds(1100));
  ASSERT_TRUE(socket.set_receive_timeout(20'000'000).is_ok());
  EXPECT_LT(waited(), std::chrono::milliseconds(1000));
  // To the operating system 0 us means forever
  ASSERT_TRUE(socket.set_receive_timeout(1).is_ok());
  EXPECT_LT(waited(), std::chrono::milliseconds(1000));

  ASSERT_TRUE(socket.send(buffer, 5, localhost, 14360).is_ok());
  const auto result = socket.receive(buffer, sizeof(buffer));
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(result.ok_value().byte_count, 5u);
}
