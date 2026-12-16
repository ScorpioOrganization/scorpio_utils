#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "memory_socket.hpp"
#include "scorpio_udp_threads.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/scorpio_udp.hpp"

// What happens when the application does not take what the peer opens and the queue runs full. Runs on the library
// built for tests, which has a small SCU_UDP_ACCEPT_QUEUE_SIZE.

using scorpio_utils::network::Code;
using scorpio_utils::network::DatagramSocket;
using scorpio_utils::network::localhost;
using scorpio_utils::network::Port;
using scorpio_utils::network::ScorpioUdp;
using scorpio_utils::network::ScorpioUdpConnection;
using scorpio_utils::network::ScorpioUdpStream;

[[maybe_unused]] static auto* const scorpio_udp_threads_environment =
  ::testing::AddGlobalTestEnvironment(new WaitForScorpioUdpThreads());

static constexpr Port SERVER_PORT = 12345;
static constexpr uint8_t CAPACITY = SCU_UDP_ACCEPT_QUEUE_SIZE;

template<typename Predicate>
static bool wait_until(Predicate&& predicate, std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

// Lets the mock clock follow the real one, about 1 ms per ms
class ScorpioUdpAcceptQueue : public ::testing::Test {
  std::atomic<bool> _stop{ false };
  std::thread _clock;

protected:
  void SetUp() override {
    _clock = std::thread([this, time = ScorpioUdp::get_time_provider()] {
          while (!_stop.load()) {
            time->advance_time(1'000'000);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        });
  }

  // The threads of ScorpioUdp need the clock to end
  void TearDown() override {
    EXPECT_TRUE(wait_until([] { return scorpio_udp_thread_names().empty(); }, std::chrono::seconds(15)));
    _stop.store(true);
    _clock.join();
  }
};

// Many peers behind one socket: every port is another one. The test writes their packets itself.
class Peers {
  const std::shared_ptr<MemorySocket> _socket;
  std::mutex _mutex;
  std::vector<std::vector<uint8_t>> _received;
  std::thread _receiver;

  // The message at the end of a packet that holds a whole one
  bool has_received(Code code, const std::vector<uint8_t>& message) {
    std::lock_guard lock(_mutex);
    return std::any_of(_received.begin(), _received.end(), [&](const auto& packet) {
               return Code(packet[0]).get_command() == code && packet.size() >= message.size() &&
               std::equal(message.rbegin(), message.rend(), packet.rbegin());
    });
  }

  void send(Port port, Code code, const std::vector<uint8_t>& message) {
    std::atomic<size_t> sequence_number{ 0 };
    const auto packets = generate_packets(std::nullopt, sequence_number, code, message);
    ASSERT_TRUE(packets.has_value());
    ASSERT_EQ(packets->second.size(), 1u);
    ASSERT_TRUE(_socket->bind(localhost, port).is_ok());
    ASSERT_TRUE(_socket->send(packets->second[0].data(), packets->second[0].size(), localhost, SERVER_PORT).is_ok());
  }

  static std::vector<uint8_t> connect_message(Code::ConnectSubCommands subcommand, uint8_t peer) {
    return { static_cast<uint8_t>(subcommand), 0, 0, 0, 0, 0, 0, 0, peer };
  }

public:
  explicit Peers(std::shared_ptr<MemorySocket> socket)
  : _socket(std::move(socket)) {
    EXPECT_TRUE(_socket->open().is_ok());
    _receiver = std::thread([this] {
          std::vector<uint8_t> packet(SCU_UDP_MAX_PACKET_SIZE);
          while (true) {
            const auto result = _socket->receive(packet.data(), packet.size());
            if (result.is_err()) {
              return;
            }
            std::lock_guard lock(_mutex);
            _received.emplace_back(packet.begin(),
              packet.begin() + static_cast<std::ptrdiff_t>(result.ok_value().byte_count));
          }
        });
  }

  ~Peers() {
    _socket->close();
    _receiver.join();
  }

  void connect(uint8_t peer) {
    send(static_cast<Port>(1000 + peer), Code::CONNECT, connect_message(Code::ConnectSubCommands::CONNECT, peer));
  }

  bool is_accepted(uint8_t peer) {
    return has_received(Code::CONNECT, connect_message(Code::ConnectSubCommands::ACCEPTED, peer));
  }

  // ScorpioUdp answers a PONG with a PONG, a PING is not implemented
  void probe() {
    send(999, Code::PING, { static_cast<uint8_t>(Code::PingSubCommands::PONG) });
  }

  bool is_answered() {
    return has_received(Code::PING, { static_cast<uint8_t>(Code::PingSubCommands::PONG) });
  }
};

TEST_F(ScorpioUdpAcceptQueue, FullConnectionQueueDoesNotBlock) {
  auto [peer_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> server_socket_weak = server_socket;
  Peers peers(peer_socket);
  auto server = ScorpioUdp::create(server_socket);
  server_socket.reset();
  server->set_auto_accept(true);
  ASSERT_TRUE(server->start());
  ASSERT_TRUE(server->listen(localhost, SERVER_PORT).is_ok());

  for (uint8_t peer = 0; peer <= CAPACITY; ++peer) {
    peers.connect(peer);
  }
  peers.probe();
  EXPECT_TRUE(wait_until([&] { return peers.is_answered(); })) << "The full queue blocks the other peers";
  EXPECT_EQ(server->available_new_connections(), CAPACITY);
  EXPECT_TRUE(peers.is_accepted(CAPACITY - 1));
  EXPECT_FALSE(peers.is_accepted(CAPACITY));

  // The peer repeats its request, and there is room now
  EXPECT_TRUE(server->get_accepted_connection().has_value());
  peers.connect(CAPACITY);
  EXPECT_TRUE(wait_until([&] { return peers.is_accepted(CAPACITY); }));

  server.reset();
  EXPECT_TRUE(wait_until([&] { return server_socket_weak.expired(); }));
}

TEST_F(ScorpioUdpAcceptQueue, FullStreamQueueDoesNotBlock) {
  auto [client_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> server_socket_weak = server_socket;
  const auto client = ScorpioUdp::create(client_socket);
  auto server = ScorpioUdp::create(server_socket);
  server_socket.reset();
  server->set_auto_accept(true);
  server->set_auto_accept_streams(true);
  ASSERT_TRUE(server->start());
  ASSERT_TRUE(client->start());
  ASSERT_TRUE(server->listen(localhost, SERVER_PORT).is_ok());
  const auto client_connection = client->connect(localhost, SERVER_PORT);
  std::shared_ptr<ScorpioUdpConnection> server_connection;
  ASSERT_TRUE(wait_until([&] {
      if (auto accepted = server->get_accepted_connection()) {
        server_connection = std::move(*accepted);
      }
      return server_connection && client_connection->state() == ScorpioUdpConnection::State::CONNECTED;
  }));

  std::vector<std::shared_ptr<ScorpioUdpStream>> streams;
  const auto create_stream = [&] {
      streams.push_back(client_connection->create_stream(static_cast<uint16_t>(streams.size()),
        { 0, ScorpioUdpStream::StreamQoS::Reliability::UNRELIABLE }));
    };
  const auto active_streams = [&] {
      return std::count_if(streams.begin(), streams.end(), [](const auto& stream) { return stream->is_active(); });
    };
  for (int i = 0; i < CAPACITY + 1; ++i) {
    create_stream();
  }
  ASSERT_TRUE(wait_until([&] { return active_streams() == CAPACITY; }));
  EXPECT_EQ(server_connection->available_accepted_streams(), CAPACITY);

  // The client repeats its request, and there is room now
  auto taken = server_connection->get_accepted_stream();
  EXPECT_TRUE(taken.has_value());
  EXPECT_TRUE(wait_until([&] { return active_streams() == CAPACITY + 1; }));

  // Full again, with one more stream than fits
  create_stream();
  ASSERT_TRUE(wait_until([&] { return streams.back()->state() == ScorpioUdpStream::State::CREATING; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  taken.reset();
  server_connection.reset();
  server.reset();
  EXPECT_TRUE(wait_until([&] { return server_socket_weak.expired(); }));
}

// Every probe wants an answer and the link takes none. The thread that answers holds a reference, it must not wait.
TEST_F(ScorpioUdpAcceptQueue, FullSendQueueDoesNotKeepScorpioUdpAlive) {
  auto [peer_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> server_socket_weak = server_socket;
  Peers peers(peer_socket);
  auto server = ScorpioUdp::create(server_socket);
  ASSERT_TRUE(server->start());
  server_socket->block_send();
  for (int i = 0; i < 17 * 1024; ++i) {
    peers.probe();
  }
  ASSERT_TRUE(wait_until([&] { return server_socket->is_sending(); }));
  // All probes are handled, or the thread is stuck with the rest of them
  ptrdiff_t last = -1;
  ASSERT_TRUE(wait_until([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      const auto waiting = static_cast<ptrdiff_t>(server->available_incoming_packets());
      return std::exchange(last, waiting) == waiting;
  }, std::chrono::seconds(20)));

  server_socket.reset();
  server.reset();
  EXPECT_TRUE(wait_until([&] { return server_socket_weak.expired(); }));
}
