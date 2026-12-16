#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "modem_thread.hpp"
#include "scorpio_udp_threads.hpp"
#include "scorpio_utils/network/ethernet_radio_socket.hpp"
#include "scorpio_utils/network/scorpio_udp.hpp"
#include "scorpio_utils/network/uart_radio_socket.hpp"

// ScorpioUdp from end to end over the radio sockets: the base over a converter, the rover over its UART, and between
// them two modems as slow as the ones in the EU band. Everything but the modems and the converter is production code.

using scorpio_utils::network::EthernetRadioSocket;
using scorpio_utils::network::EthernetRadioSocketConfig;
using scorpio_utils::network::Ipv4;
using scorpio_utils::network::localhost;
using scorpio_utils::network::Port;
using scorpio_utils::network::ScorpioUdp;
using scorpio_utils::network::ScorpioUdpConnection;
using scorpio_utils::network::ScorpioUdpSettings;
using scorpio_utils::network::ScorpioUdpStream;
using scorpio_utils::network::UartRadioSocket;
using scorpio_utils::network::UartRadioSocketConfig;

using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
using Reliability = ScorpioUdpStream::StreamQoS::Reliability;

[[maybe_unused]] static auto* const scorpio_udp_threads_environment =
  ::testing::AddGlobalTestEnvironment(new WaitForScorpioUdpThreads());

static constexpr int64_t MS = 1'000'000;
static constexpr uint16_t BASE_UDP_PORT = 14371;
// What the modems carry per direction at 200 kbps with a duty cycle of 10 %, and what the sockets are told
static constexpr size_t AIR_BYTE_RATE = 1450;
static constexpr size_t SOCKET_BYTE_RATE = 1300;
static constexpr Ipv4 BASE_IP{ 10, 0, 1, 1 };
static constexpr Port BASE_PORT = 1;
static constexpr Ipv4 ROVER_IP{ 10, 0, 1, 2 };
static constexpr Port ROVER_PORT = 2;

template<typename Predicate>
static bool wait_until(Predicate&& predicate, std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto deadline = Clock::now() + timeout;
  while (!predicate()) {
    if (Clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

// Carries bytes from one modem to the other in radio packets of up to 120 bytes, which get lost as a whole
class Air {
  static constexpr size_t FRAME_SIZE = 120;
  static constexpr auto DELAY = std::chrono::milliseconds(60);

  struct Direction {
    ModemThread* from;
    ModemThread* to;
    std::string waiting = { };  // In the buffer of the sending modem
    std::deque<std::pair<Clock::time_point, std::string>> flying = { };
    Clock::time_point free_at = { };
  };

  Direction _directions[2];
  std::mt19937 _random{ 1 };
  std::atomic<uint32_t> _loss_percent{ 0 };
  std::atomic<size_t> _most_waiting{ 0 };
  std::atomic<bool> _stop{ false };
  std::thread _thread;

  void carry(Direction* direction) {
    const auto now = Clock::now();
    if (direction->waiting.empty()) {
      direction->free_at = std::max(direction->free_at, now);
    }
    direction->waiting += direction->from->with_modem([](auto& modem) { return modem.take_for_air(); });
    _most_waiting.store(std::max(_most_waiting.load(), direction->waiting.size()));
    // A busy link sends the next frame when the last one ended and not when this thread wakes up, or it would be slower
    // on a slow computer
    while (!direction->waiting.empty() && now >= direction->free_at) {
      auto frame = direction->waiting.substr(0, FRAME_SIZE);
      direction->waiting.erase(0, frame.size());
      direction->free_at += std::chrono::nanoseconds(frame.size() * 1'000'000'000 / AIR_BYTE_RATE);
      if (_random() % 100 >= _loss_percent.load()) {
        direction->flying.emplace_back(direction->free_at + DELAY, std::move(frame));
      }
    }
    while (!direction->flying.empty() && now >= direction->flying.front().first) {
      direction->to->with_modem([&](auto& modem) { modem.receive(direction->flying.front().second); });
      direction->flying.pop_front();
    }
  }

public:
  Air(ModemThread* first, ModemThread* second)
  : _directions{{ first, second }, { second, first }},
    _thread([this] {
        while (!_stop.load()) {
          carry(&_directions[0]);
          carry(&_directions[1]);
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }) { }

  ~Air() {
    _stop.store(true);
    _thread.join();
  }

  void set_loss_percent(uint32_t percent) { _loss_percent.store(percent); }

  size_t most_waiting() const { return _most_waiting.load(); }
};

class RadioLink : public ::testing::Test {
protected:
  Pty rover_line;
  FakeConverter base_line{ BASE_UDP_PORT };
  ModemThread rover_modem{ &rover_line };
  ModemThread base_modem{ &base_line };
  Air air{ &rover_modem, &base_modem };
  std::shared_ptr<UartRadioSocket> rover_socket;
  std::shared_ptr<EthernetRadioSocket> base_socket;
  std::shared_ptr<ScorpioUdp> rover;
  std::shared_ptr<ScorpioUdp> base;
  std::shared_ptr<ScorpioUdpConnection> rover_connection;
  std::shared_ptr<ScorpioUdpConnection> base_connection;

  // What RADIO_LINK.md tells to start with in the EU band, but a shorter timeout to save time here
  void SetUp() override {
    UartRadioSocketConfig rover_config;
    rover_config.device = rover_line.device();
    rover_config.byte_rate = SOCKET_BYTE_RATE;
    rover_config.peer_ip = BASE_IP;
    rover_config.peer_port = BASE_PORT;
    rover_socket = std::make_shared<UartRadioSocket>(rover_config);
    EthernetRadioSocketConfig base_config;
    base_config.converter_ip = localhost;
    base_config.converter_port = base_line.port();
    base_config.local_port = BASE_UDP_PORT;
    base_config.byte_rate = SOCKET_BYTE_RATE;
    base_config.peer_ip = ROVER_IP;
    base_config.peer_port = ROVER_PORT;
    base_socket = std::make_shared<EthernetRadioSocket>(base_config);

    rover = ScorpioUdp::create(rover_socket);
    base = ScorpioUdp::create(base_socket);
    ScorpioUdpSettings settings;
    settings.heartbeat_period = 250 * MS;
    settings.resend_interval = 750 * MS;
    settings.timeout = 3000 * MS;
    settings.max_packet_size = 114;
    for (const auto& scorpio_udp : { rover, base }) {
      const auto result = scorpio_udp->set_settings(settings);
      ASSERT_TRUE(result.is_ok()) << result.err_value();
      scorpio_udp->set_auto_accept(true);
      scorpio_udp->set_auto_accept_streams(true);
    }
    // At once, each of them needs 3 s for its modem
    auto rover_started = std::async(std::launch::async, [this] { return rover->start(); });
    ASSERT_TRUE(base->start()) << *base->panic_message();
    ASSERT_TRUE(rover_started.get()) << *rover->panic_message();
    ASSERT_TRUE(base->listen(BASE_IP, BASE_PORT).is_ok());
  }

  // ScorpioUdp winds down in the background, and until then it keeps the ports the next test needs
  void TearDown() override {
    rover_connection.reset();
    base_connection.reset();
    rover.reset();
    base.reset();
    rover_socket.reset();
    base_socket.reset();
    EXPECT_TRUE(wait_until([] { return scorpio_udp_thread_names().empty(); }));
  }

  void connect() {
    base_connection.reset();
    rover_connection = rover->connect(BASE_IP, BASE_PORT);
    ASSERT_TRUE(rover_connection);
    ASSERT_TRUE(wait_until([&] {
        if (auto accepted = base->get_accepted_connection()) {
          base_connection = std::move(*accepted);
        }
        return base_connection && rover_connection->state() == ScorpioUdpConnection::State::CONNECTED;
    }));
    EXPECT_EQ(base_connection->remote_ip(), ROVER_IP);
    EXPECT_EQ(base_connection->remote_port(), ROVER_PORT);
  }

  struct Stream {
    std::shared_ptr<ScorpioUdpStream> rover;
    std::shared_ptr<ScorpioUdpStream> base;
  };

  void open_stream(Stream* stream, uint16_t number, Reliability reliability) {
    stream->rover = rover_connection->create_stream(number, { 100, reliability });
    ASSERT_TRUE(stream->rover);
    ASSERT_TRUE(wait_until([&] {
        if (auto accepted = base_connection->get_accepted_stream()) {
          stream->base = std::move(*accepted);
        }
        return stream->base && stream->rover->is_active();
    }));
  }

  static std::vector<Bytes> receive(
    const std::shared_ptr<ScorpioUdpStream>& stream, size_t count,
    std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
    std::vector<Bytes> messages;
    std::ignore = wait_until([&] {
          while (auto message = stream->receive()) {
            messages.push_back(std::move(*message));
          }
          return messages.size() >= count;
    }, timeout);
    return messages;
  }
};

TEST_F(RadioLink, ReliableAndUnreliableStreamsWithLoss) {
  air.set_loss_percent(5);
  ASSERT_NO_FATAL_FAILURE(connect());
  Stream commands;
  Stream telemetry;
  ASSERT_NO_FATAL_FAILURE(open_stream(&commands, 1, Reliability::RELIABLE_ORDERED));
  ASSERT_NO_FATAL_FAILURE(open_stream(&telemetry, 2, Reliability::UNRELIABLE));

  constexpr size_t COUNT = 60;
  std::vector<Bytes> from_base;
  std::vector<Bytes> from_rover;
  for (size_t i = 0; i < COUNT; ++i) {
    from_base.emplace_back(8, static_cast<uint8_t>(i));
    from_rover.emplace_back(20, static_cast<uint8_t>(i));
    ASSERT_TRUE(commands.base->send(from_base.back()).is_ok());
    ASSERT_TRUE(commands.rover->send(from_rover.back()).is_ok());
    ASSERT_TRUE(telemetry.rover->send(Bytes(40, static_cast<uint8_t>(i))).is_ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  // Larger than a packet
  from_base.emplace_back(700, uint8_t{ 1 });
  ASSERT_TRUE(commands.base->send(from_base.back()).is_ok());

  EXPECT_EQ(receive(commands.rover, from_base.size()), from_base);
  EXPECT_EQ(receive(commands.base, from_rover.size()), from_rover);
  const auto received = receive(telemetry.base, COUNT, std::chrono::milliseconds(100)).size();
  EXPECT_LE(received, COUNT);
  EXPECT_GE(received, COUNT * 2 / 3);
  EXPECT_TRUE(rover_connection->is_alive());
  EXPECT_TRUE(base_connection->is_alive());
  // The modems and the converter have buffers of about 2 KB
  EXPECT_LE(air.most_waiting(), 600u);
}

// More than the link takes. The flood must not push out the heartbeats, which keep the connection and the reliable
// stream alive.
TEST_F(RadioLink, SurvivesAFlood) {
  ASSERT_NO_FATAL_FAILURE(connect());
  Stream commands;
  Stream flood;
  ASSERT_NO_FATAL_FAILURE(open_stream(&commands, 1, Reliability::RELIABLE_ORDERED));
  ASSERT_NO_FATAL_FAILURE(open_stream(&flood, 2, Reliability::UNRELIABLE));
  for (const size_t size : { size_t{ 100 }, size_t{ 10 } }) {
    std::vector<Bytes> sent;
    // Longer than the timeout
    for (int i = 0; i < 500; ++i) {
      for (int j = 0; j < 5; ++j) {
        ASSERT_TRUE(flood.rover->send(Bytes(size, 1)).is_ok());
      }
      if (i % 50 == 0) {
        sent.push_back({ static_cast<uint8_t>(i / 50) });
        ASSERT_TRUE(commands.rover->send(sent.back()).is_ok());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(receive(commands.base, sent.size()), sent) << "flood of " << size << " bytes";
    ASSERT_TRUE(commands.rover->is_active());
    ASSERT_TRUE(commands.base->is_active());
  }
  EXPECT_GT(rover_socket->statistics().dropped, 1000u) << "It was no flood";
  EXPECT_LE(air.most_waiting(), 600u) << "Old packets wait in the modem";
}

TEST_F(RadioLink, ReconnectsAfterAnOutage) {
  ASSERT_NO_FATAL_FAILURE(connect());
  air.set_loss_percent(100);
  EXPECT_TRUE(wait_until([&] { return rover_connection->is_panic() && base_connection->is_panic(); }));
  EXPECT_TRUE(rover->is_running());
  EXPECT_TRUE(base->is_running());

  air.set_loss_percent(0);
  ASSERT_NO_FATAL_FAILURE(connect());
  Stream commands;
  ASSERT_NO_FATAL_FAILURE(open_stream(&commands, 1, Reliability::RELIABLE_ORDERED));
  ASSERT_TRUE(commands.base->send({ 1, 2, 3 }).is_ok());
  EXPECT_EQ(receive(commands.rover, 1), (std::vector<Bytes>{ { 1, 2, 3 } }));
}

// The DISCONNECT has to leave before the port is closed
TEST_F(RadioLink, ThePeerLearnsThatTheRoverStopped) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto start = Clock::now();
  rover_connection.reset();
  rover.reset();
  EXPECT_TRUE(wait_until([&] { return !base_connection->is_alive(); }));
  EXPECT_LT(Clock::now() - start, std::chrono::milliseconds(2000)) << "That was the timeout";
}
