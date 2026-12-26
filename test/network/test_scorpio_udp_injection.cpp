#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "memory_socket.hpp"
#include "scorpio_udp_threads.hpp"
#include "scorpio_utils/logger/logger.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/scorpio_udp.hpp"
#include "scorpio_utils/threading/channel.hpp"
#include "scorpio_utils/threading/eager_select.hpp"

// ScorpioUdp over a socket it is given. This is the production library with the production clock: only the socket
// differs, the way another kind of link (e.g. a radio) would plug in.

using scorpio_utils::network::Code;
using scorpio_utils::network::CodeType;
using scorpio_utils::network::ConnectionId;
using scorpio_utils::network::DatagramSocket;
using scorpio_utils::network::localhost;
using scorpio_utils::network::Port;
using scorpio_utils::network::ScorpioUdp;
using scorpio_utils::network::ScorpioUdpConnection;
using scorpio_utils::network::ScorpioUdpSettings;
using scorpio_utils::network::ScorpioUdpStream;
using scorpio_utils::network::SeqNumber;
using scorpio_utils::network::StreamEpoch;
using scorpio_utils::network::StreamNumber;
using scorpio_utils::network::StreamSendError;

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
  void start() {
    server->set_auto_accept(true);
    server->set_auto_accept_streams(true);
    ASSERT_TRUE(server->start());
    ASSERT_TRUE(client->start());
    ASSERT_TRUE(server->listen(localhost, SERVER_PORT).is_ok());
    client_connection = client->connect(localhost, SERVER_PORT);
    ASSERT_TRUE(client_connection);
  }

  void establish() {
    ASSERT_NO_FATAL_FAILURE(start());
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

  // The application lets go of everything it has of the server
  void drop_server() {
    server_stream.reset();
    server_connection.reset();
    server.reset();
  }
};

// Nothing of the ScorpioUdp that used the socket is left
static bool released(const std::weak_ptr<DatagramSocket>& socket) {
  return wait_until([&] { return socket.expired(); });
}

static auto connection_threads() {
  const auto names = scorpio_udp_thread_names();
  return std::count(names.begin(), names.end(), "sudp_conn");
}

// Creates streams on a thread of its own until the connection gives no more
class StreamCreator {
  std::vector<std::shared_ptr<ScorpioUdpStream>> _streams;
  std::atomic<size_t> _created{ 0 };
  std::atomic<bool> _stop{ false };
  std::thread _thread;

public:
  explicit StreamCreator(std::shared_ptr<ScorpioUdpConnection> connection)
  : _thread([this, connection = std::move(connection)] {
        while (!_stop.load()) {
          auto stream = connection->create_stream(static_cast<uint16_t>(_streams.size() + 100),
          { 0, ScorpioUdpStream::StreamQoS::Reliability::UNRELIABLE });
          if (!stream) {
            break;
          }
          _streams.push_back(std::move(stream));
          _created.fetch_add(1);
        }
      }) { }

  ~StreamCreator() {
    _stop.store(true);
    if (_thread.joinable()) {
      _thread.join();
    }
  }

  size_t created() const { return _created.load(); }

  // Call it once the connection is ending. True when none of the streams it gave still looks usable.
  bool all_failed() {
    _thread.join();
    return wait_until([this] {
               return std::none_of(_streams.begin(), _streams.end(),
               [](const auto& stream) { return stream->is_alive(); });
    }, std::chrono::seconds(1));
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
  ASSERT_TRUE(wait_until([&] { return stream->is_active(); }));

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

// What waits to be taken must not keep alive what it belongs to. The client stays connected in these tests: its
// leaving would end the connection and hide a server that nobody can reach any more.
TEST_F(ScorpioUdpInjection, ReleasesAConnectionNobodyTook) {
  auto [client_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> server_socket_weak = server_socket;
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  server_socket.reset();
  ASSERT_NO_FATAL_FAILURE(link.start());
  ASSERT_TRUE(wait_until([&] { return link.server->available_new_connections() == 1; }));

  link.drop_server();
  EXPECT_TRUE(released(server_socket_weak));
}

TEST_F(ScorpioUdpInjection, ReleasesAStreamNobodyTook) {
  auto [client_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> server_socket_weak = server_socket;
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  server_socket.reset();
  ASSERT_NO_FATAL_FAILURE(link.establish());
  const auto stream =
    link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED });
  ASSERT_TRUE(wait_until([&] { return link.server_connection->available_accepted_streams() == 1; }));

  link.drop_server();
  EXPECT_TRUE(released(server_socket_weak));
}

TEST_F(ScorpioUdpInjection, ReleasesAStreamOfAConnectionNobodyTook) {
  auto [client_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> server_socket_weak = server_socket;
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  server_socket.reset();
  ASSERT_NO_FATAL_FAILURE(link.start());
  const auto stream =
    link.client_connection->create_stream(1, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED });
  ASSERT_TRUE(wait_until([&] { return stream->is_active(); }));

  link.drop_server();
  EXPECT_TRUE(released(server_socket_weak));
}

// A closed queue cannot be read any more, so nobody can take the stream out of it later
TEST_F(ScorpioUdpInjection, ReleasesAStreamNobodyTookAfterClose) {
  auto [client_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> server_socket_weak = server_socket;
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  server_socket.reset();
  ASSERT_NO_FATAL_FAILURE(link.establish());
  const auto stream =
    link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED });
  ASSERT_TRUE(wait_until([&] { return link.server_connection->available_accepted_streams() == 1; }));

  EXPECT_TRUE(link.server_connection->close());
  link.drop_server();
  EXPECT_TRUE(released(server_socket_weak));
}

TEST_F(ScorpioUdpInjection, TakenConnectionKeepsItsScorpioUdp) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.start());
  // eager_select() is the other way to take a connection
  ASSERT_TRUE(wait_until([&] { return link.server->available_new_connections() == 1; }));
  link.server_connection = scorpio_utils::threading::eager_select(*link.server);
  ASSERT_TRUE(link.server_connection);
  EXPECT_EQ(link.server_connection->get_socket(), link.server);

  link.server.reset();
  link.client_stream =
    link.client_connection->create_stream(1, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED });
  ASSERT_TRUE(wait_until([&] {
      if (auto accepted = link.server_connection->get_accepted_stream()) {
        link.server_stream = std::move(*accepted);
      }
      return link.server_stream && link.client_stream->is_active();
  }));
  ASSERT_TRUE(link.client_stream->send({ 1 }).is_ok());
  EXPECT_EQ(receive(link.server_stream), std::vector<uint8_t>{ 1 });
}

TEST_F(ScorpioUdpInjection, TakenStreamKeepsItsConnection) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());
  EXPECT_EQ(link.server_stream->get_connection(), link.server_connection);

  link.server_connection.reset();
  link.server.reset();
  link.client_connection.reset();
  link.client.reset();
  ASSERT_TRUE(link.client_stream->send({ 1 }).is_ok());
  EXPECT_EQ(receive(link.server_stream), std::vector<uint8_t>{ 1 });
  ASSERT_TRUE(link.server_stream->send({ 2 }).is_ok());
  EXPECT_EQ(receive(link.client_stream), std::vector<uint8_t>{ 2 });
}

// A stream waits for its connection before it is created. Nobody answers here, so that never happens.
TEST_F(ScorpioUdpInjection, ReleasesAStreamThePeerNeverAnswered) {
  auto socket = MemorySocket::create_pair().first;
  const std::weak_ptr<DatagramSocket> socket_weak = socket;
  auto scorpio_udp = ScorpioUdp::create(socket);
  socket.reset();
  ASSERT_TRUE(scorpio_udp->start());
  auto connection = scorpio_udp->connect(localhost, SERVER_PORT);
  ASSERT_TRUE(wait_until([&] { return connection->state() == ScorpioUdpConnection::State::CONNECTING; }));
  auto stream = connection->create_stream(1, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED });
  ASSERT_TRUE(stream);

  stream.reset();
  connection.reset();
  scorpio_udp.reset();
  EXPECT_TRUE(released(socket_weak));
}

// The connection has no thread any more that could create the stream
TEST_F(ScorpioUdpInjection, NoStreamOnARejectedConnection) {
  auto [client_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> client_socket_weak = client_socket;
  auto client = ScorpioUdp::create(client_socket);
  const auto server = ScorpioUdp::create(server_socket);
  client_socket.reset();
  ASSERT_TRUE(server->start());
  ASSERT_TRUE(client->start());
  ASSERT_TRUE(server->listen(localhost, SERVER_PORT).is_ok());
  auto connection = client->connect(localhost, SERVER_PORT);
  ASSERT_TRUE(wait_until([&] { return connection->state() == ScorpioUdpConnection::State::REJECTED; }));
  ASSERT_TRUE(wait_until([] { return connection_threads() == 0; }));

  EXPECT_FALSE(connection->create_stream(1, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED }));
  EXPECT_FALSE(connection->is_stream_slot_occupied(1));

  connection.reset();
  client.reset();
  EXPECT_TRUE(released(client_socket_weak));
}

TEST_F(ScorpioUdpInjection, StreamCreatedBeforeTheRejectionFails) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  const auto client = ScorpioUdp::create(client_socket);
  const auto server = ScorpioUdp::create(server_socket);
  ASSERT_TRUE(client->start());
  const auto connection = client->connect(localhost, SERVER_PORT);
  const auto stream = connection->create_stream(1, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED });
  ASSERT_TRUE(stream);
  // Only now: the rejection must not arrive before the stream exists. The client repeats its request.
  ASSERT_TRUE(server->start());
  ASSERT_TRUE(server->listen(localhost, SERVER_PORT).is_ok());
  EXPECT_TRUE(wait_until([&] { return stream->is_panic(); }));
  EXPECT_EQ(connection->state(), ScorpioUdpConnection::State::REJECTED);
}

// Only the connection is dead here, its ScorpioUdp still runs
TEST_F(ScorpioUdpInjection, NoStreamOnAPanickedConnection) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());

  // The server restarts and its DISCONNECT is lost: the new one does not know the connection and says so
  server_socket->drop_every(1);
  link.drop_server();
  // Not just until its destructor starts: that one still sends the DISCONNECT and closes the socket
  ASSERT_TRUE(wait_until([&] { return server_socket.use_count() == 1; }));
  server_socket->drop_every(0);
  link.server = ScorpioUdp::create(server_socket);
  ASSERT_TRUE(link.server->start());
  ASSERT_TRUE(link.server->listen(localhost, SERVER_PORT).is_ok());
  ASSERT_TRUE(wait_until([&] { return link.client_connection->is_panic(); }));
  ASSERT_TRUE(wait_until([] { return connection_threads() == 0; }));
  ASSERT_TRUE(link.client->is_running());

  EXPECT_FALSE(
    link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED }));
  EXPECT_FALSE(link.client_connection->is_stream_slot_occupied(2));
}

// Whatever create_stream() returned while the connection was closing must fail, a lost stream would stay NEW
TEST_F(ScorpioUdpInjection, CloseFailsStreamsCreatedMeanwhile) {
  const auto socket = MemorySocket::create_pair().first;
  const auto scorpio_udp = ScorpioUdp::create(socket);
  ASSERT_TRUE(scorpio_udp->start());
  for (size_t round = 0; round < 20; ++round) {
    // Nobody answers, so the streams wait in the queue that close() empties
    const auto connection = scorpio_udp->connect(localhost, SERVER_PORT);
    ASSERT_TRUE(connection);
    StreamCreator creator(connection);
    ASSERT_TRUE(wait_until([&] { return creator.created() != 0; }));
    EXPECT_TRUE(connection->close());
    EXPECT_TRUE(creator.all_failed()) << "round " << round;
  }
}

// The same while the socket fails: the connection can notice it when it announces a new stream to the peer
TEST_F(ScorpioUdpInjection, PanicFailsStreamsCreatedMeanwhile) {
  for (size_t round = 0; round < 20; ++round) {
    const auto [client_socket, server_socket] = MemorySocket::create_pair();
    Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
    ASSERT_NO_FATAL_FAILURE(link.establish());
    StreamCreator creator(link.client_connection);
    ASSERT_TRUE(wait_until([&] { return creator.created() != 0; }));
    client_socket->fail_receive("radio unplugged");
    EXPECT_TRUE(creator.all_failed()) << "round " << round;
  }
}

TEST_F(ScorpioUdpInjection, CreateStreamDoesNotBlockWithoutAPeer) {
  const auto socket = MemorySocket::create_pair().first;
  const auto scorpio_udp = ScorpioUdp::create(socket);
  ASSERT_TRUE(scorpio_udp->start());
  const auto connection = scorpio_udp->connect(localhost, SERVER_PORT);
  std::atomic<bool> finished{ false };
  std::thread creator([&] {
      for (uint16_t i = 0; i < 1100; ++i) {
        std::ignore = connection->create_stream(i, { 0, ScorpioUdpStream::StreamQoS::Reliability::UNRELIABLE });
      }
      finished.store(true);
    });
  // A blocked thread never finishes, but a slow machine can need long for so many streams
  EXPECT_TRUE(wait_until([&] { return finished.load(); }, std::chrono::seconds(60)));
  // Unblocks the thread when the test failed
  EXPECT_TRUE(connection->close());
  creator.join();
}

TEST_F(ScorpioUdpInjection, EagerSelectOnAConnectionGivesAcceptedStreams) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());
  const auto stream =
    link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED });
  ASSERT_TRUE(wait_until([&] { return link.server_connection->available_accepted_streams() == 1; }));

  scorpio_utils::threading::EagerSelectTimeout timeout(1'000'000'000, ScorpioUdp::get_time_provider());
  const auto selected = scorpio_utils::threading::eager_select(*link.server_connection, timeout.start());
  ASSERT_EQ(selected.index(), 0u) << "The accepted stream was not selected";
  const std::shared_ptr<ScorpioUdpStream> server_stream = std::get<0>(selected);
  EXPECT_EQ(server_stream->stream_id(), 2);
  EXPECT_EQ(server_stream->get_connection(), link.server_connection);
}

// The same as get_accepted_stream() does then
TEST_F(ScorpioUdpInjection, EagerSelectOnAClosedConnectionThrows) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());
  EXPECT_TRUE(link.client_connection->close());
  ASSERT_TRUE(wait_until([&] { return !link.server_connection->is_alive(); }));

  scorpio_utils::threading::EagerSelectTimeout timeout(1'000'000'000, ScorpioUdp::get_time_provider());
  EXPECT_THROW(std::ignore = scorpio_utils::threading::eager_select(*link.server_connection, timeout.start()),
    scorpio_utils::threading::ClosedChannelException);
}

// The DISCONNECT is still queued when the last pointer goes away. Without it the peer waits for its timeout of 5 s.
TEST_F(ScorpioUdpInjection, PeerLearnsThatEverythingWasDropped) {
  constexpr int ROUNDS = 20;  // The thread that sends sleeps up to 1 ms, so a single round can work by luck
  for (int i = 0; i < ROUNDS; ++i) {
    const auto [client_socket, server_socket] = MemorySocket::create_pair();
    Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
    ASSERT_NO_FATAL_FAILURE(link.establish());
    // Closing the stream wakes the thread that sends, let it fall asleep again
    link.server_stream.reset();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    link.drop_server();
    ASSERT_TRUE(wait_until([&] { return !link.client_connection->is_alive(); }, std::chrono::seconds(2)))
      << "Round " << i;
  }
}

TEST_F(ScorpioUdpInjection, PeerOfAConnectionNobodyTookLearnsThatItIsGone) {
  constexpr int ROUNDS = 20;
  for (int i = 0; i < ROUNDS; ++i) {
    const auto [client_socket, server_socket] = MemorySocket::create_pair();
    Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
    ASSERT_NO_FATAL_FAILURE(link.start());
    ASSERT_TRUE(wait_until([&] { return link.client_connection->state() == ScorpioUdpConnection::State::CONNECTED; }));
    link.server.reset();
    ASSERT_TRUE(wait_until([&] { return !link.client_connection->is_alive(); }, std::chrono::seconds(2)))
      << "Round " << i;
  }
}

TEST_F(ScorpioUdpInjection, AStreamDroppedBeforeItsCreationSendsNothing) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());
  // The connection sends its heartbeats and may be quick enough to create the stream, but not every time
  bool silent = false;
  for (int i = 0; i < 20 && !silent; ++i) {
    const auto sent = link.client_connection->send_bytes();
    ASSERT_TRUE(
      link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::UNRELIABLE }));
    silent = link.client_connection->send_bytes() == sent;
  }
  EXPECT_TRUE(silent);
}

// One thread takes what it can get while the other one lets go of the server, at a different moment every round
TEST_F(ScorpioUdpInjection, ReleaseWhileTaking) {
  constexpr int ROUNDS = 30;
  // Up to this many more, each twice as long as the last, for machines too slow to take a stream in the normal ones
  constexpr int EXTRA_ROUNDS = 6;
  int connections = 0;
  int streams = 0;
  for (int i = 0; i < ROUNDS || (streams == 0 && i < ROUNDS + EXTRA_ROUNDS); ++i) {
    const auto duration = std::chrono::milliseconds(i < ROUNDS ? 5 * i : (5 * ROUNDS) << (i - ROUNDS + 1));
    auto [client_socket, server_socket] = MemorySocket::create_pair();
    const std::weak_ptr<DatagramSocket> server_socket_weak = server_socket;
    Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
    server_socket.reset();
    ASSERT_NO_FATAL_FAILURE(link.start());
    const auto stream =
      link.client_connection->create_stream(1, { 0, ScorpioUdpStream::StreamQoS::Reliability::UNRELIABLE });
    std::thread taker([&connections, &streams, server = link.server, duration]() mutable {
        // A new connection needs about 50 ms until it accepts a stream
        const auto deadline = std::chrono::steady_clock::now() + duration;
        std::optional<std::shared_ptr<ScorpioUdpConnection>> connection;
        while (!connection && std::chrono::steady_clock::now() < deadline) {
          connection = server->get_accepted_connection();
        }
        server.reset();
        connections += connection ? 1 : 0;
        while (connection && std::chrono::steady_clock::now() < deadline) {
          streams += (*connection)->get_accepted_stream() ? 1 : 0;
        }
      });
    link.server.reset();
    taker.join();
    ASSERT_TRUE(released(server_socket_weak)) << "Leak in round " << i;
  }
  EXPECT_GT(connections, 0) << "The test did not test anything";
  EXPECT_GT(streams, 0) << "The test did not test anything";
}

// The threads of ScorpioUdp hold references while they work, so they must not wait for a link that does not move
TEST_F(ScorpioUdpInjection, ReleaseWithAFullQueueOnAStuckLink) {
  auto [client_socket, server_socket] = MemorySocket::create_pair();
  const std::weak_ptr<DatagramSocket> client_socket_weak = client_socket;
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());
  auto bulk = link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::UNRELIABLE });
  std::vector<std::shared_ptr<ScorpioUdpStream>> streams;
  for (uint16_t i = 0; i < 8; ++i) {
    const auto id = static_cast<uint16_t>(10 + i);
    streams.push_back(
      link.client_connection->create_stream(id, { 100, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED }));
  }
  ASSERT_TRUE(wait_until([&] {
      return bulk->is_active() &&
      std::all_of(streams.begin(), streams.end(), [](const auto& stream) { return stream->is_active(); });
  }));

  // Every stream has a packet that has to be sent again, and there is no room for any of them
  client_socket->block_send();
  ASSERT_TRUE(wait_until([&] { return client_socket->is_sending(); }));
  for (const auto& stream : streams) {
    ASSERT_TRUE(stream->send({ 1 }).is_ok());
  }
  while (link.client->available_outgoing_packets() < 16 * 1024) {
    ASSERT_TRUE(bulk->send({ 2 }).is_ok());
  }
  std::this_thread::sleep_for(std::chrono::nanoseconds(2 * SCU_UDP_RESEND_INTERVAL));

  client_socket.reset();
  bulk.reset();
  streams.clear();
  link.client_stream.reset();
  link.client_connection.reset();
  link.client.reset();
  EXPECT_TRUE(released(client_socket_weak));
}

class CountingLogger : public scorpio_utils::logger::Logger {
  // Shared: a thread can still use a logger that was replaced already
  std::shared_ptr<std::atomic<size_t>> _messages;

public:
  explicit CountingLogger(std::shared_ptr<std::atomic<size_t>> messages)
  : _messages(std::move(messages)) { }
  void log(Level, std::string&&) override {
    _messages->fetch_add(1, std::memory_order_relaxed);
  }
};

// The threads log all the time, so a logger can be replaced (or removed) while one of them is using it
TEST_F(ScorpioUdpInjection, LoggersAreReplacedWhileInUse) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());

  const auto messages = std::make_shared<std::atomic<size_t>>(0);
  const auto set_loggers = [&](const auto& make) {
      link.server->set_logger(make());
      link.server_connection->set_logger(make());
      link.server_stream->set_logger(make());
      link.client->set_logger(make());
      link.client_connection->set_logger(make());
      link.client_stream->set_logger(make());
    };
  const std::vector<uint8_t> data(100, 7);
  for (size_t i = 0; i < 300; ++i) {
    ASSERT_TRUE(link.client_stream->send(data).is_ok()) << "Message " << i;
    set_loggers([&]() { return std::make_shared<CountingLogger>(messages); });
    ASSERT_EQ(receive(link.server_stream), data) << "Message " << i;
    if (i % 2 == 0) {
      set_loggers([]() { return nullptr; });
      EXPECT_EQ(link.server_connection->get_logger(), nullptr);
    }
  }
  EXPECT_GT(messages->load(std::memory_order_relaxed), 0u);
}

// Settings of the application. Times are far from the defaults, so a place that still uses a macro shows.

static constexpr int64_t MS = 1'000'000;

static ScorpioUdpSettings settings_with(const std::function<void(ScorpioUdpSettings&)>& change) {
  ScorpioUdpSettings settings;
  change(settings);
  return settings;
}

TEST_F(ScorpioUdpInjection, DefaultSettingsAreTheMacros) {
  const ScorpioUdpSettings settings;
  EXPECT_EQ(settings.heartbeat_period, SCU_UDP_HEARTBEAT_PERIOD);
  EXPECT_EQ(settings.resend_interval, SCU_UDP_RESEND_INTERVAL);
  EXPECT_EQ(settings.timeout, SCU_UDP_TIMEOUT);
  EXPECT_EQ(settings.create_retry_period, SCU_UDP_CREATE_RETRY_PERIOD);
  EXPECT_EQ(settings.max_packet_size, static_cast<size_t>(SCU_UDP_MAX_PACKET_SIZE));
  EXPECT_TRUE(ScorpioUdp::create(MemorySocket::create_pair().first)->set_settings(settings).is_ok());
}

TEST_F(ScorpioUdpInjection, RejectsSettingsThatCannotWork) {
  const auto scorpio_udp = ScorpioUdp::create(MemorySocket::create_pair().first);
  const auto rejected = [&](const std::string& name, const std::function<void(ScorpioUdpSettings&)>& change) {
      const auto result = scorpio_udp->set_settings(settings_with(change));
      ASSERT_TRUE(result.is_err()) << name;
      EXPECT_NE(result.err_value().find(name), std::string::npos) << result.err_value();
    };
  for (const int64_t value : { int64_t{ 0 }, int64_t{ -1 } }) {
    rejected("heartbeat_period", [&](auto& settings) { settings.heartbeat_period = value; });
    rejected("resend_interval", [&](auto& settings) { settings.resend_interval = value; });
    rejected("timeout", [&](auto& settings) { settings.timeout = value; });
    rejected("create_retry_period", [&](auto& settings) { settings.create_retry_period = value; });
  }
  // A few lost heartbeats must not end a connection
  rejected("heartbeat_period", [](auto& settings) { settings.heartbeat_period = settings.timeout / 4 + 1; });
  EXPECT_TRUE(scorpio_udp->set_settings(settings_with([](auto& settings) {
      settings.heartbeat_period = settings.timeout / 4;
  })).is_ok());
}

TEST_F(ScorpioUdpInjection, SettingsCannotChangeAfterStart) {
  const auto scorpio_udp = ScorpioUdp::create(MemorySocket::create_pair().first);
  ASSERT_TRUE(scorpio_udp->start());
  EXPECT_TRUE(scorpio_udp->set_settings({ }).is_err());
}

TEST_F(ScorpioUdpInjection, HeartbeatPeriodIsConfigurable) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_TRUE(link.client->set_settings(settings_with([](auto& settings) {
      settings.heartbeat_period = 250 * MS;
  })).is_ok());
  ASSERT_NO_FATAL_FAILURE(link.establish());
  const auto client_before = link.client_connection->send_heartbeat_count();
  const auto server_before = link.server_connection->send_heartbeat_count();
  std::this_thread::sleep_for(std::chrono::seconds(2));
  const auto client_count = link.client_connection->send_heartbeat_count() - client_before;
  // 8 in 2 s. Fewer on a busy machine, never more than one extra.
  EXPECT_GE(client_count, 4u);
  EXPECT_LE(client_count, 9u);
  EXPECT_GT(link.server_connection->send_heartbeat_count() - server_before, 2 * client_count)
    << "The other side keeps its own period";
}

TEST_F(ScorpioUdpInjection, ResendIntervalIsConfigurable) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_TRUE(link.client->set_settings(settings_with([](auto& settings) {
      settings.resend_interval = 600 * MS;
  })).is_ok());
  ASSERT_NO_FATAL_FAILURE(link.establish());
  client_socket->drop_every(1);
  ASSERT_TRUE(link.client_stream->send({ 1, 2, 3 }).is_ok());
  std::this_thread::sleep_for(std::chrono::seconds(2));

  std::vector<std::chrono::steady_clock::time_point> times;
  for (const auto& packet : client_socket->history()) {
    if (Code(packet.data.at(0)).get_command() == Code::STREAM_DATA) {
      times.push_back(packet.time);
    }
  }
  ASSERT_GE(times.size(), 3u) << "The packet was not sent again";
  for (size_t i = 1; i < times.size(); ++i) {
    // The clock of ScorpioUdp moves in steps of 25 ms
    EXPECT_GE(times[i] - times[i - 1], std::chrono::milliseconds(500));
  }
}

TEST_F(ScorpioUdpInjection, TimeoutIsConfigurable) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_TRUE(link.client->set_settings(settings_with([](auto& settings) {
      settings.timeout = 1500 * MS;
  })).is_ok());
  ASSERT_NO_FATAL_FAILURE(link.establish());
  server_socket->drop_every(1);
  const auto start = std::chrono::steady_clock::now();
  ASSERT_TRUE(wait_until([&] { return link.client_connection->is_panic(); }, std::chrono::milliseconds(4000)));
  EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(1200));
  EXPECT_NE(link.client_connection->panic_message()->find("1.5 seconds"), std::string::npos)
    << *link.client_connection->panic_message();
}

TEST_F(ScorpioUdpInjection, CreateRetryPeriodIsConfigurable) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_TRUE(link.client->set_settings(settings_with([](auto& settings) {
      settings.create_retry_period = 500 * MS;
  })).is_ok());
  ASSERT_NO_FATAL_FAILURE(link.establish());
  server_socket->drop_every(1);
  const auto stream =
    link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED });
  ASSERT_TRUE(stream);
  EXPECT_TRUE(wait_until([&] { return stream->is_panic(); }, std::chrono::milliseconds(3000)));
  EXPECT_TRUE(link.client_connection->is_alive());
}

// Sizes that fill every packet to the last byte: 505 bytes fit the last packet and 503 each one before it
TEST_F(ScorpioUdpInjection, UnreliableMessagesThatFillTheirPacketsArrive) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_NO_FATAL_FAILURE(link.establish());
  const auto stream =
    link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::UNRELIABLE });
  std::shared_ptr<ScorpioUdpStream> server_stream;
  ASSERT_TRUE(wait_until([&] {
      if (auto accepted = link.server_connection->get_accepted_stream()) {
        server_stream = std::move(*accepted);
      }
      return server_stream && stream->is_active();
  }));
  for (const size_t size : { size_t{ 505 }, size_t{ 505 + 503 }, size_t{ 505 + 2 * 503 } }) {
    for (const size_t other : { size - 1, size, size + 1 }) {
      const std::vector<uint8_t> message(other, 42);
      ASSERT_TRUE(stream->send(message).is_ok());
      EXPECT_EQ(receive(server_stream).value_or(std::vector<uint8_t>{ }).size(), other);
    }
  }
}

// Packet size. The application chooses it, ScorpioUdp splits and the socket only says what it can carry.

static size_t largest_packet(const MemorySocket& socket) {
  size_t largest = 0;
  for (const auto& packet : socket.history()) {
    largest = std::max(largest, packet.data.size());
  }
  return largest;
}

// Walks the stream blocks of a heartbeat and returns the ranges in each of them, nothing when they do not end exactly
// where the packet ends
static std::optional<std::vector<size_t>> heartbeat_ranges(const std::vector<uint8_t>& packet) {
  std::vector<size_t> ranges;
  size_t pos = sizeof(CodeType) + sizeof(ConnectionId);
  while (pos < packet.size()) {
    constexpr size_t count_offset = sizeof(StreamNumber) + sizeof(StreamEpoch);
    if (pos + count_offset >= packet.size()) {
      return std::nullopt;
    }
    ranges.push_back(packet[pos + count_offset]);
    pos += count_offset + 1 + sizeof(SeqNumber) * (1 + 2 * ranges.back());
  }
  return pos == packet.size() ? std::optional(ranges) : std::nullopt;
}

static void use_packet_size(Link* link, size_t size) {
  for (const auto& scorpio_udp : { link->client, link->server }) {
    ASSERT_TRUE(scorpio_udp->set_settings(settings_with([&](auto& settings) { settings.max_packet_size = size; }))
      .is_ok());
  }
}

TEST_F(ScorpioUdpInjection, MessagesAreSplitToThePacketSize) {
  for (const size_t packet_size : { size_t{ 64 }, size_t{ 114 }, size_t{ 250 } }) {
    const auto [client_socket, server_socket] = MemorySocket::create_pair();
    client_socket->set_max_datagram_size(packet_size);
    server_socket->set_max_datagram_size(packet_size);
    Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
    ASSERT_NO_FATAL_FAILURE(use_packet_size(&link, packet_size));
    ASSERT_NO_FATAL_FAILURE(link.establish());
    const auto unreliable =
      link.client_connection->create_stream(2, { 0, ScorpioUdpStream::StreamQoS::Reliability::UNRELIABLE });
    std::shared_ptr<ScorpioUdpStream> unreliable_server;
    ASSERT_TRUE(wait_until([&] {
        if (auto accepted = link.server_connection->get_accepted_stream()) {
          unreliable_server = std::move(*accepted);
        }
        return unreliable_server && unreliable->is_active();
    }));
    // Sizes around the limits of one and two packets, and one that needs many
    std::vector<size_t> sizes{ 0, 1, 5000 };
    for (size_t size = packet_size - 12; size <= packet_size + 2; ++size) {
      sizes.push_back(size);
      sizes.push_back(size + packet_size - 10);
    }
    for (const auto size : sizes) {
      std::vector<uint8_t> message(size);
      std::iota(message.begin(), message.end(), uint8_t{ 1 });
      ASSERT_TRUE(link.client_stream->send(message).is_ok());
      ASSERT_EQ(receive(link.server_stream), message);
      ASSERT_TRUE(link.server_stream->send(message).is_ok());
      ASSERT_EQ(receive(link.client_stream), message);
      ASSERT_TRUE(unreliable->send(message).is_ok());
      ASSERT_EQ(receive(unreliable_server), message);
    }
    // The packets are full, not just small enough
    EXPECT_EQ(largest_packet(*client_socket), packet_size);
    EXPECT_EQ(largest_packet(*server_socket), packet_size);
  }
}

// One heartbeat has room for 13 of them
TEST_F(ScorpioUdpInjection, HeartbeatsOfManyStreamsFitSmallPackets) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  for (const auto& scorpio_udp : { link.client, link.server }) {
    ASSERT_TRUE(scorpio_udp->set_settings(settings_with([](auto& settings) {
        settings.max_packet_size = 114;
        settings.timeout = 1500 * MS;
    })).is_ok());
  }
  ASSERT_NO_FATAL_FAILURE(link.establish());
  std::vector<std::shared_ptr<ScorpioUdpStream>> streams;
  for (uint16_t i = 0; i < 40; ++i) {
    streams.push_back(link.client_connection->create_stream(static_cast<uint16_t>(10 + i),
      { 10, ScorpioUdpStream::StreamQoS::Reliability::RELIABLE_ORDERED }));
  }
  // Kept, a stream that is dropped gets closed
  std::vector<std::shared_ptr<ScorpioUdpStream>> accepted;
  const auto all_active = [&] {
      while (auto stream = link.server_connection->get_accepted_stream()) {
        accepted.push_back(std::move(*stream));
      }
      return accepted.size() == streams.size() &&
             std::all_of(streams.begin(), streams.end(), [](const auto& stream) { return stream->is_active(); });
    };
  ASSERT_TRUE(wait_until(all_active));

  // Twice the timeout: a stream that no heartbeat mentions would fail
  std::this_thread::sleep_for(std::chrono::seconds(3));
  EXPECT_TRUE(all_active());
  EXPECT_TRUE(
    std::all_of(accepted.begin(), accepted.end(), [](const auto& stream) { return stream->is_active(); }));
  for (const auto& socket : { client_socket, server_socket }) {
    size_t most_blocks = 0;
    for (const auto& packet : socket->history()) {
      ASSERT_LE(packet.data.size(), 114u);
      if (Code(packet.data.at(0)).get_command() == Code::HEARTBEAT) {
        const auto ranges = heartbeat_ranges(packet.data);
        ASSERT_TRUE(ranges);
        most_blocks = std::max(most_blocks, ranges->size());
      }
    }
    EXPECT_EQ(most_blocks, 13u);
  }
}

TEST_F(ScorpioUdpInjection, HeartbeatsWithManyGapsFitSmallPackets) {
  for (const size_t packet_size : { size_t{ 64 }, size_t{ 114 }, size_t{ 512 } }) {
    const auto [client_socket, server_socket] = MemorySocket::create_pair();
    Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
    ASSERT_NO_FATAL_FAILURE(use_packet_size(&link, packet_size));
    ASSERT_NO_FATAL_FAILURE(link.establish());
    client_socket->drop_percent(50);
    constexpr uint16_t MESSAGES = 400;
    const auto message = [](uint16_t i) {
        return std::vector<uint8_t>{ static_cast<uint8_t>(i >> 8), static_cast<uint8_t>(i & 0xff) };
      };
    for (uint16_t i = 0; i < MESSAGES; ++i) {
      ASSERT_TRUE(link.client_stream->send(message(i)).is_ok());
    }
    for (uint16_t i = 0; i < MESSAGES; ++i) {
      ASSERT_EQ(receive(link.server_stream), message(i));
    }
    size_t most_ranges = 0;
    for (const auto& packet : server_socket->history()) {
      ASSERT_LE(packet.data.size(), packet_size);
      if (Code(packet.data.at(0)).get_command() == Code::HEARTBEAT) {
        const auto ranges = heartbeat_ranges(packet.data);
        ASSERT_TRUE(ranges) << "Something follows the last block of a heartbeat of " << packet.data.size() << " bytes";
        for (const auto count : *ranges) {
          most_ranges = std::max(most_ranges, count);
        }
      }
    }
    EXPECT_EQ(most_ranges, (packet_size - 17) / 8) << "As many as fit";
  }
}

TEST_F(ScorpioUdpInjection, PeersMayUseDifferentPacketSizes) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  client_socket->set_max_datagram_size(114);
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_TRUE(link.client->set_settings(settings_with([](auto& settings) { settings.max_packet_size = 114; })).is_ok());
  ASSERT_NO_FATAL_FAILURE(link.establish());
  const std::vector<uint8_t> message(5000, 42);
  ASSERT_TRUE(link.client_stream->send(message).is_ok());
  EXPECT_EQ(receive(link.server_stream), message);
  ASSERT_TRUE(link.server_stream->send(message).is_ok());
  EXPECT_EQ(receive(link.client_stream), message);
  EXPECT_EQ(largest_packet(*client_socket), 114u);
  EXPECT_EQ(largest_packet(*server_socket), 512u);
}

// The history holds 1000 + 4096 packets. How many bytes that are depends on the packet size.
TEST_F(ScorpioUdpInjection, HistoryCountsTheSmallPackets) {
  const auto [client_socket, server_socket] = MemorySocket::create_pair();
  Link link{ ScorpioUdp::create(client_socket), ScorpioUdp::create(server_socket), { }, { }, { }, { } };
  ASSERT_TRUE(link.client->set_settings(settings_with([](auto& settings) { settings.max_packet_size = 64; })).is_ok());
  ASSERT_NO_FATAL_FAILURE(link.establish());
  const std::vector<uint8_t> too_large(300'000);
  const auto result = link.client_stream->send(too_large);
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.err_value(), StreamSendError::MESSAGE_TOO_LARGE);
  EXPECT_TRUE(link.server_stream->send(too_large).is_ok()) << "Large packets have room for it";

  client_socket->drop_every(1);
  const std::vector<uint8_t> large(200'000);
  EXPECT_FALSE(link.client_stream->is_send_buffer_full(large.size()));
  ASSERT_TRUE(link.client_stream->send(large).is_ok());
  EXPECT_TRUE(link.client_stream->is_send_buffer_full(large.size()));
  const auto second = link.client_stream->send(large);
  ASSERT_TRUE(second.is_err());
  EXPECT_EQ(second.err_value(), StreamSendError::BUFFER_FULL);
}

TEST_F(ScorpioUdpInjection, RejectsAPacketSizeTheSocketCannotCarry) {
  const auto socket = MemorySocket::create_pair().first;
  socket->set_max_datagram_size(114);
  const auto scorpio_udp = ScorpioUdp::create(socket);
  const auto set_size = [&](size_t size) {
      return scorpio_udp->set_settings(settings_with([&](auto& settings) { settings.max_packet_size = size; }));
    };
  const auto result = set_size(115);
  ASSERT_TRUE(result.is_err());
  EXPECT_NE(result.err_value().find("115"), std::string::npos) << result.err_value();
  EXPECT_NE(result.err_value().find("114"), std::string::npos) << result.err_value();
  EXPECT_TRUE(set_size(63).is_err());
  EXPECT_TRUE(set_size(0).is_err());
  EXPECT_TRUE(set_size(64).is_ok());
  EXPECT_TRUE(set_size(114).is_ok());
  EXPECT_TRUE(scorpio_udp->start());
}

TEST_F(ScorpioUdpInjection, RejectsAPacketSizeNobodyCanReceive) {
  const auto socket = MemorySocket::create_pair().first;
  socket->set_max_datagram_size(2000);
  const auto scorpio_udp = ScorpioUdp::create(socket);
  EXPECT_TRUE(scorpio_udp->set_settings(settings_with([](auto& settings) {
      settings.max_packet_size = 513;
    })).is_err());
}

// The application did not choose a size, so it has the default, which this socket cannot carry
TEST_F(ScorpioUdpInjection, StartFailsWhenTheDefaultPacketSizeDoesNotFit) {
  const auto socket = MemorySocket::create_pair().first;
  socket->set_max_datagram_size(114);
  const auto scorpio_udp = ScorpioUdp::create(socket);
  EXPECT_FALSE(scorpio_udp->start());
  EXPECT_FALSE(socket->was_opened());
  ASSERT_TRUE(scorpio_udp->is_panic());
  const std::string message(*scorpio_udp->panic_message());
  EXPECT_NE(message.find("512"), std::string::npos) << message;
  EXPECT_NE(message.find("114"), std::string::npos) << message;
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
