#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "memory_socket.hpp"
#include "scorpio_udp_threads.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/scorpio_udp.hpp"

// ScorpioUdp over a socket it is given. This is the production library with the production clock: only the socket
// differs, the way another kind of link (e.g. a radio) would plug in.

using scorpio_utils::network::DatagramSocket;
using scorpio_utils::network::localhost;
using scorpio_utils::network::Port;
using scorpio_utils::network::ScorpioUdp;
using scorpio_utils::network::ScorpioUdpConnection;
using scorpio_utils::network::ScorpioUdpStream;

[[maybe_unused]] static auto* const scorpio_udp_threads_environment =
  ::testing::AddGlobalTestEnvironment(new WaitForScorpioUdpThreads());

static constexpr Port SERVER_PORT = 12345;

template<typename Predicate>
static bool wait_until(Predicate&& predicate, std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

static std::optional<std::vector<uint8_t>> receive(const std::shared_ptr<ScorpioUdpStream>& stream) {
  std::optional<std::vector<uint8_t>> message;
  wait_until([&] { return (message = stream->receive()).has_value(); });
  return message;
}

// A connected client and server with one open reliable stream
struct Link {
  std::shared_ptr<ScorpioUdp> client;
  std::shared_ptr<ScorpioUdp> server;
  std::shared_ptr<ScorpioUdpConnection> client_connection;
  std::shared_ptr<ScorpioUdpConnection> server_connection;
  std::shared_ptr<ScorpioUdpStream> client_stream;
  std::shared_ptr<ScorpioUdpStream> server_stream;

  // Fatal assertions need a void function, check with HasFatalFailure()
  void establish() {
    server->set_auto_accept(true);
    server->set_auto_accept_streams(true);
    ASSERT_TRUE(server->start());
    ASSERT_TRUE(client->start());
    ASSERT_TRUE(server->listen(localhost, SERVER_PORT).is_ok());
    client_connection = client->connect(localhost, SERVER_PORT);
    ASSERT_TRUE(client_connection);
    ASSERT_TRUE(wait_until([this] {
        if (auto accepted = server->get_accepted_connection()) {
          server_connection = std::move(*accepted);
        }
        return server_connection && client_connection->state() == ScorpioUdpConnection::State::CONNECTED;
    }));
    client_stream =
      client_connection->create_stream(1, { 1000, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED });
    ASSERT_TRUE(client_stream);
    ASSERT_TRUE(wait_until([this] {
        if (auto accepted = server_connection->get_accepted_stream()) {
          server_stream = std::move(*accepted);
        }
        return server_stream && client_stream->is_active();
    }));
  }
};

class ScorpioUdpInjection : public ::testing::Test {
protected:
  // Threads of one test must not be counted in the next one
  void TearDown() override {
    EXPECT_TRUE(wait_until([] { return scorpio_udp_thread_names().empty(); }, std::chrono::seconds(15)));
  }
};

TEST_F(ScorpioUdpInjection, DeliversBothWaysWithoutARealSocket) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());

  const std::vector<uint8_t> small{ 1, 2, 3 };
  const std::vector<uint8_t> fragmented(5000, 42);
  for (const auto& message : { small, fragmented }) {
    ASSERT_TRUE(link.client_stream->send(message).is_ok());
    EXPECT_EQ(receive(link.server_stream), message);
    ASSERT_TRUE(link.server_stream->send(message).is_ok());
    EXPECT_EQ(receive(link.client_stream), message);
  }
}

TEST_F(ScorpioUdpInjection, ReliableStreamSurvivesLostPackets) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());
  client_socket->drop_every(5);

  constexpr uint8_t MESSAGES = 200;
  for (uint8_t i = 0; i < MESSAGES; ++i) {
    ASSERT_TRUE(link.client_stream->send({ i }).is_ok());
  }
  for (uint8_t i = 0; i < MESSAGES; ++i) {
    ASSERT_EQ(receive(link.server_stream), std::vector<uint8_t>{ i });
  }
  EXPECT_GE(client_socket->dropped(), MESSAGES / 5u);
}

TEST_F(ScorpioUdpInjection, DestructionUnblocksReceive) {
  const auto socket = MemorySocket::create_pair().first;
  auto scorpio_udp = ScorpioUdp::create(socket);
  ASSERT_TRUE(scorpio_udp->start());
  ASSERT_TRUE(wait_until([&] { return socket->is_receiving(); }));

  scorpio_udp.reset();
  EXPECT_TRUE(wait_until([] { return scorpio_udp_thread_names().empty(); }, std::chrono::seconds(2)));
  EXPECT_FALSE(socket->is_open());
}

TEST_F(ScorpioUdpInjection, KeepsTheSocketAlive) {
  auto [client_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> client_socket_weak = client_socket;
  {
    Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
    client_socket.reset();
    server_socket.reset();
    ASSERT_NO_FATAL_FAILURE(link.establish());
    EXPECT_FALSE(client_socket_weak.expired());
    ASSERT_TRUE(link.client_stream->send({ 7 }).is_ok());
    EXPECT_EQ(receive(link.server_stream), std::vector<uint8_t>{ 7 });
    std::ignore = link.client_connection->close();
  }
  EXPECT_TRUE(wait_until([&] { return client_socket_weak.expired(); }, std::chrono::seconds(15)))
    << "Nothing uses the socket any more, so it should be released";
}

// A link that is not there, e.g. a radio nobody plugged in
TEST_F(ScorpioUdpInjection, FailedOpenIsReported) {
  const auto socket = MemorySocket::create_pair().first;
  socket->fail_open("no radio on /dev/ttyUSB0");
  const auto scorpio_udp = ScorpioUdp::create(socket);

  bool started = true;
  ASSERT_NO_THROW(started = scorpio_udp->start());
  EXPECT_FALSE(started);
  EXPECT_FALSE(scorpio_udp->is_running());
  EXPECT_TRUE(scorpio_udp->is_panic());
  EXPECT_EQ(scorpio_udp->panic_count(), 1u);
  ASSERT_TRUE(scorpio_udp->panic_message().has_value());
  EXPECT_NE(scorpio_udp->panic_message()->find("no radio on /dev/ttyUSB0"), std::string::npos)
    << *scorpio_udp->panic_message();
}

// The application may ignore what start() returned, nothing may hang or crash then
TEST_F(ScorpioUdpInjection, FailedOpenIsFinal) {
  auto socket = MemorySocket::create_pair().first;
  const std::weak_ptr<DatagramSocket> socket_weak = socket;
  socket->fail_open("no radio on /dev/ttyUSB0");
  auto scorpio_udp = ScorpioUdp::create(socket);
  ASSERT_NO_THROW(std::ignore = scorpio_udp->start());

  socket->fail_open(std::nullopt);
  EXPECT_FALSE(scorpio_udp->start());
  EXPECT_FALSE(socket->is_open());
  EXPECT_FALSE(scorpio_udp->get_accepted_connection().has_value());
  auto connection = scorpio_udp->connect(localhost, SERVER_PORT);
  ASSERT_TRUE(connection);
  EXPECT_TRUE(wait_until([&] { return connection->is_panic(); }));

  connection.reset();
  scorpio_udp.reset();
  socket.reset();
  EXPECT_TRUE(wait_until([&] { return socket_weak.expired(); }));
}

TEST_F(ScorpioUdpInjection, SocketErrorPanicsWithItsMessage) {
  const auto socket = MemorySocket::create_pair().first;
  const auto scorpio_udp = ScorpioUdp::create(socket);
  ASSERT_TRUE(scorpio_udp->start());
  EXPECT_FALSE(scorpio_udp->is_panic());

  socket->fail_receive("radio unplugged");
  ASSERT_TRUE(wait_until([&] { return scorpio_udp->is_panic(); }));
  ASSERT_TRUE(scorpio_udp->panic_message().has_value());
  EXPECT_NE(scorpio_udp->panic_message()->find("radio unplugged"), std::string::npos);
  EXPECT_TRUE(wait_until([] { return scorpio_udp_thread_names().empty(); })) << "A panic should end every thread";
  EXPECT_FALSE(socket->is_open()) << "A panicked ScorpioUdp should close its socket";
}

// The last pointer goes away while the panicking thread still stops the others, so ~ScorpioUdp runs on the processing
// thread or here, at the same time as the panic
TEST_F(ScorpioUdpInjection, ReleaseDuringPanic) {
  constexpr int ROUNDS = 100;
  for (int i = 0; i < ROUNDS; ++i) {
    const auto socket = MemorySocket::create_pair().first;
    auto scorpio_udp = ScorpioUdp::create(socket);
    ASSERT_TRUE(scorpio_udp->start());
    ASSERT_TRUE(wait_until([&] { return socket->is_receiving(); }));

    socket->fail_receive("radio unplugged");
    while (!scorpio_udp->is_panic()) {
      std::this_thread::yield();
    }
    scorpio_udp.reset();
    ASSERT_TRUE(wait_until([] { return scorpio_udp_thread_names().empty(); })) << "Deadlock in round " << i;
  }
}

// The panic closes the socket, which makes the send() on the other thread fail and panic as well
TEST_F(ScorpioUdpInjection, PanicOnTwoThreadsAtOnce) {
  const auto socket = MemorySocket::create_pair().first;
  const auto scorpio_udp = ScorpioUdp::create(socket);
  ASSERT_TRUE(scorpio_udp->start());
  socket->block_send();
  const auto connection = scorpio_udp->connect(localhost, SERVER_PORT);
  ASSERT_TRUE(wait_until([&] { return socket->is_sending(); }));

  socket->fail_receive("radio unplugged");
  EXPECT_TRUE(wait_until([] { return scorpio_udp_thread_names().empty(); }));
  EXPECT_EQ(scorpio_udp->panic_count(), 1u);
  EXPECT_NE(scorpio_udp->panic_message()->find("radio unplugged"), std::string::npos);
  EXPECT_TRUE(wait_until([&] { return !connection->is_alive(); }));
}

// Nothing empties the send queue after a panic, so whoever waits for room in it has to be told
TEST_F(ScorpioUdpInjection, PanicReleasesSenderWaitingOnAFullQueue) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());
  const auto stream =
    link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::UNRELIABLE });
  ASSERT_TRUE(stream);
  // Taken by the server as well: an accepted stream left in the queue keeps its connection and ScorpioUdp alive
  std::shared_ptr<ScorpioUdpStream> server_stream;
  ASSERT_TRUE(wait_until([&] {
      if (auto accepted = link.server_connection->get_accepted_stream()) {
        server_stream = std::move(*accepted);
      }
      return server_stream && stream->is_active();
  }));

  client_socket->block_send();
  std::atomic<size_t> sent{ 0 };
  std::atomic<bool> finished{ false };
  std::thread sender([&] {
      while (stream->send({ 1 }).is_ok()) {
        sent.fetch_add(1);
      }
      finished.store(true);
    });
  // The sender is stuck once the count stands still
  size_t last_sent = 0;
  EXPECT_TRUE(wait_until([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      return sent.load() != 0 && std::exchange(last_sent, sent.load()) == sent.load();
  }));
  EXPECT_FALSE(finished.load());

  client_socket->fail_receive("radio unplugged");
  EXPECT_TRUE(wait_until([&] { return finished.load(); }));
  sender.join();
}

// The queue of accepted connections holds the connection, which holds the ScorpioUdp. A panic has to break that up.
TEST_F(ScorpioUdpInjection, PanicReleasesAConnectionNobodyTook) {
  auto [client_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> server_socket_weak = server_socket;
  const auto client = ScorpioUdp::create(client_socket);
  auto server = ScorpioUdp::create(server_socket);
  server->set_auto_accept(true);
  ASSERT_TRUE(server->start());
  ASSERT_TRUE(client->start());
  ASSERT_TRUE(server->listen(localhost, SERVER_PORT).is_ok());
  const auto connection = client->connect(localhost, SERVER_PORT);
  ASSERT_TRUE(wait_until([&] { return server->available_new_connections() != 0; }));

  server.reset();
  server_socket->fail_receive("radio unplugged");
  server_socket.reset();
  EXPECT_TRUE(wait_until([&] { return server_socket_weak.expired(); }));
  std::ignore = connection->close();
}

TEST_F(ScorpioUdpInjection, PanickedCannotBeUsedAgain) {
  const auto socket = MemorySocket::create_pair().first;
  const auto scorpio_udp = ScorpioUdp::create(socket);
  ASSERT_TRUE(scorpio_udp->start());
  socket->fail_receive("radio unplugged");
  ASSERT_TRUE(wait_until([&] { return scorpio_udp->is_panic() && !socket->is_open(); }));

  EXPECT_FALSE(scorpio_udp->start());
  EXPECT_FALSE(socket->is_open());
  EXPECT_FALSE(scorpio_udp->get_accepted_connection().has_value());
  const auto connection = scorpio_udp->connect(localhost, SERVER_PORT);
  ASSERT_TRUE(connection);
  EXPECT_TRUE(wait_until([&] { return connection->is_panic(); }));
}

TEST(ScorpioUdpInjectionDeathTest, NullSocketIsRejected) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  EXPECT_DEATH(std::ignore = ScorpioUdp::create(std::shared_ptr<DatagramSocket>()), "socket");
}
