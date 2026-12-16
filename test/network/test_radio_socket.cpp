#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "fake_modem.hpp"
#include "scorpio_utils/logger/logger.hpp"
#include "scorpio_utils/network/radio_socket.hpp"
#include "scorpio_utils/network/serial_framing.hpp"
#include "scorpio_utils/testing/mock_time_provider.hpp"

// What the radio sockets share, over a link in memory and on a clock that only moves when something waits

using scorpio_utils::Expected;
using scorpio_utils::Success;
using scorpio_utils::Unexpected;
using scorpio_utils::logger::Logger;
using scorpio_utils::network::encode_frame;
using scorpio_utils::network::FrameDecoder;
using scorpio_utils::network::Ipv4;
using scorpio_utils::network::Port;
using scorpio_utils::network::RadioSocket;
using scorpio_utils::network::RadioSocketConfig;
using scorpio_utils::testing::MockTimeProvider;

using Bytes = std::vector<uint8_t>;

static constexpr int64_t MS = 1'000'000;
static constexpr Ipv4 PEER_IP{ 10, 1, 2, 3 };
static constexpr Port PEER_PORT = 4567;

class CollectingLogger final : public Logger {
public:
  std::vector<std::pair<Level, std::string>> messages;

  void log(Level level, std::string&& message) override {
    messages.emplace_back(level, std::move(message));
  }

  bool has(Level level, const std::string& text) const {
    return std::any_of(messages.begin(), messages.end(), [&](const auto& message) {
               return message.first == level && message.second.find(text) != std::string::npos;
    });
  }
};

class MemoryRadioSocket final : public RadioSocket {
  const std::shared_ptr<MockTimeProvider> _time;
  bool _open = false;

public:
  FakeModem modem;
  std::string open_error;
  std::string read_error;
  std::string write_error;
  size_t unsent = 0;
  // Each read gives at most this many bytes
  size_t read_limit = 10'000;

  MemoryRadioSocket(
    RadioSocketConfig config, std::shared_ptr<Logger> logger, const std::shared_ptr<MockTimeProvider>& time)
  : RadioSocket(config, std::move(logger), time), _time(time) { }

  ~MemoryRadioSocket() override {
    std::ignore = close_link();
  }

  bool is_open() const noexcept override { return _open; }

  // What the peer gets out of everything sent so far
  std::vector<Bytes> take_datagrams() {
    std::vector<Bytes> datagrams;
    FrameDecoder decoder(512);
    for (const auto character : modem.take_for_air()) {
      if (auto datagram = decoder.push(static_cast<uint8_t>(character))) {
        datagrams.push_back(std::move(*datagram));
      }
    }
    return datagrams;
  }

protected:
  Expected<Success, std::string> open_link() override {
    if (!open_error.empty()) {
      return Unexpected(std::string(open_error));
    }
    _open = true;
    return Success();
  }

  bool close_link() noexcept override { return std::exchange(_open, false); }

  Expected<Success, std::string> write_link(const uint8_t* data, size_t size) override {
    if (!write_error.empty()) {
      return Unexpected(std::string(write_error));
    }
    modem.write(data, size, _time->get_time());
    return Success();
  }

  Expected<size_t, std::string> read_link(uint8_t* data, size_t size, int64_t timeout) override {
    if (!read_error.empty()) {
      return Unexpected(std::string(read_error));
    }
    const auto deadline = _time->get_time() + timeout;
    while (true) {
      modem.update(_time->get_time());
      const auto bytes = modem.take_for_host(std::min(size, read_limit));
      if (!bytes.empty()) {
        std::copy(bytes.begin(), bytes.end(), data);
        return bytes.size();
      }
      const auto left = deadline - _time->get_time();
      if (left <= 0) {
        return size_t{ 0 };
      }
      _time->advance_time(std::min<int64_t>(left, 10 * MS));
    }
  }

  size_t unsent_bytes() const noexcept override { return unsent; }
};

class RadioSocketTest : public ::testing::Test {
protected:
  const std::shared_ptr<CollectingLogger> logger = std::make_shared<CollectingLogger>();
  const std::shared_ptr<MockTimeProvider> time = std::make_shared<MockTimeProvider>(0);

  static RadioSocketConfig config() {
    RadioSocketConfig config;
    config.byte_rate = 1000;
    config.peer_ip = PEER_IP;
    config.peer_port = PEER_PORT;
    return config;
  }

  std::unique_ptr<MemoryRadioSocket> make(const RadioSocketConfig& config) {
    return std::make_unique<MemoryRadioSocket>(config, logger, time);
  }

  // An open one that has sent nothing yet
  std::unique_ptr<MemoryRadioSocket> opened(const RadioSocketConfig& config) {
    auto socket = make(config);
    const auto result = socket->open();
    EXPECT_TRUE(result.is_ok()) << result.err_value();
    std::ignore = socket->modem.take_for_air();
    return socket;
  }

  // Why open() fails with a modem changed like this
  std::string open_error(const std::function<void(FakeModem&)>& change) {
    const auto socket = make(config());
    change(socket->modem);
    const auto result = socket->open();
    EXPECT_FALSE(socket->is_open());
    EXPECT_FALSE(socket->modem.command_mode) << "The modem has to carry data again";
    if (result.is_ok()) {
      ADD_FAILURE() << "open() should have failed";
      return "";
    }
    return result.err_value();
  }

  static Expected<size_t, std::string> send(MemoryRadioSocket* socket, const Bytes& datagram) {
    return socket->send(datagram.data(), datagram.size(), PEER_IP, PEER_PORT);
  }

  static std::vector<Bytes> receive_all(MemoryRadioSocket* socket) {
    std::vector<Bytes> datagrams;
    while (true) {
      Bytes buffer(512);
      const auto info = socket->receive(buffer.data(), buffer.size());
      if (info.is_err()) {
        ADD_FAILURE() << info.err_value();
        return datagrams;
      }
      if (info.ok_value().byte_count == 0) {
        return datagrams;
      }
      EXPECT_EQ(info.ok_value().remote_ip, PEER_IP);
      EXPECT_EQ(info.ok_value().remote_port, PEER_PORT);
      buffer.resize(info.ok_value().byte_count);
      datagrams.push_back(std::move(buffer));
    }
  }
};

static std::string text(const Bytes& bytes) {
  return { bytes.begin(), bytes.end() };
}

static std::string frame(const Bytes& datagram) {
  return text(encode_frame(datagram.data(), datagram.size()));
}

TEST_F(RadioSocketTest, TheAirFrameLimitsTheDatagrams) {
  const auto limit = [&](size_t air_frame_size) {
      auto changed = config();
      changed.air_frame_size = air_frame_size;
      return make(changed)->max_datagram_size();
    };
  EXPECT_EQ(limit(120), 114u);
  EXPECT_EQ(limit(256), 250u);
  EXPECT_EQ(limit(257), 250u);
  EXPECT_EQ(limit(258), 251u);
  EXPECT_EQ(limit(4000), 512u) << "Never more than ScorpioUdp has";
  EXPECT_EQ(limit(7), 1u);
  EXPECT_EQ(limit(6), 0u);
  EXPECT_EQ(limit(0), 0u);
}

TEST_F(RadioSocketTest, RejectsAConfigThatCannotWork) {
  for (const auto& [name, change] : std::vector<std::pair<std::string, std::function<void(RadioSocketConfig&)>>>{
    { "byte_rate", [](auto& config) { config.byte_rate = 0; } },
    { "max_queue_time", [](auto& config) { config.max_queue_time = 0; } },
    { "air_frame_size", [](auto& config) { config.air_frame_size = 6; } } }) {
    auto changed = config();
    change(changed);
    const auto socket = make(changed);
    const auto result = socket->open();
    ASSERT_TRUE(result.is_err()) << name;
    EXPECT_NE(result.err_value().find(name), std::string::npos) << result.err_value();
    EXPECT_FALSE(socket->is_open());
  }
}

TEST_F(RadioSocketTest, OpenChecksTheModem) {
  const auto socket = make(config());
  const auto result = socket->open();
  ASSERT_TRUE(result.is_ok()) << result.err_value();
  EXPECT_TRUE(socket->is_open());
  EXPECT_FALSE(socket->modem.command_mode);
  EXPECT_LE(time->get_time(), 4000 * MS) << "It delays the start of the application";
  // For whoever looks at a range test later
  EXPECT_TRUE(logger->has(Logger::INFO, "AIR_SPEED=200"));
  EXPECT_TRUE(logger->has(Logger::INFO, "NETID=25"));
  EXPECT_FALSE(logger->has(Logger::WARNING, ""));
}

TEST_F(RadioSocketTest, OpenPassesOnTheErrorOfTheLink) {
  const auto socket = make(config());
  socket->open_error = "no /dev/ttyTHS1";
  const auto result = socket->open();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.err_value(), "no /dev/ttyTHS1");
}

TEST_F(RadioSocketTest, OpenFailsWhenReadingOrWritingFails) {
  for (const auto& break_it : std::vector<std::function<void(MemoryRadioSocket&)>>{
    [](auto& socket) { socket.read_error = "unplugged"; }, [](auto& socket) { socket.write_error = "unplugged"; } }) {
    const auto socket = make(config());
    break_it(*socket);
    const auto result = socket->open();
    ASSERT_TRUE(result.is_err());
    EXPECT_NE(result.err_value().find("unplugged"), std::string::npos);
    EXPECT_FALSE(socket->is_open());
  }
}

TEST_F(RadioSocketTest, OpenFailsWhenTheModemDoesNotAnswer) {
  const auto error = open_error([](auto& modem) { modem.connected = false; });
  EXPECT_NE(error.find("does not answer"), std::string::npos) << error;
  EXPECT_LE(time->get_time(), 15'000 * MS);
}

TEST_F(RadioSocketTest, OpenFailsWhenTheSettingsDoNotFit) {
  auto error = open_error([](auto& modem) { modem.set("AIR_FRAMELEN", 119); });
  EXPECT_NE(error.find("AIR_FRAMELEN"), std::string::npos) << error;
  EXPECT_NE(error.find("119"), std::string::npos) << error;
  EXPECT_NE(error.find("120"), std::string::npos) << error;

  error = open_error([](auto& modem) { modem.set("MAVLINK", 1); });
  EXPECT_NE(error.find("MAVLINK"), std::string::npos) << error;

  // All of it at once, so nobody has to fix one after the other
  error = open_error([](auto& modem) {
        modem.set("MAVLINK", 2);
        modem.set("AIR_FRAMELEN", 64);
    });
  EXPECT_NE(error.find("MAVLINK"), std::string::npos) << error;
  EXPECT_NE(error.find("AIR_FRAMELEN"), std::string::npos) << error;

  for (const std::string name : { "MAVLINK", "AIR_FRAMELEN" }) {
    error = open_error([&](auto& modem) { modem.remove(name); });
    EXPECT_NE(error.find(name), std::string::npos) << error;
  }
}

TEST_F(RadioSocketTest, LargerAirFramesAreFine) {
  const auto socket = make(config());
  socket->modem.set("AIR_FRAMELEN", 256);
  EXPECT_TRUE(socket->open().is_ok());
}

// Anyone with such a modem could send commands to the rover then
TEST_F(RadioSocketTest, WarnsWhenTheLinkIsNotEncrypted) {
  const auto socket = make(config());
  socket->modem.set("ENCRYPTION_LEVEL", 0);
  EXPECT_TRUE(socket->open().is_ok());
  EXPECT_TRUE(logger->has(Logger::WARNING, "ENCRYPTION_LEVEL"));
}

TEST_F(RadioSocketTest, MissedEscapesAreRepeated) {
  const auto socket = make(config());
  socket->modem.missed_escapes = 2;
  const auto result = socket->open();
  EXPECT_TRUE(result.is_ok()) << result.err_value();
  EXPECT_FALSE(socket->modem.command_mode);
}

// The process was killed while it asked for the settings
TEST_F(RadioSocketTest, ModemLeftInCommandMode) {
  const auto socket = make(config());
  const std::string unfinished = "+++ATI5";
  socket->modem.command_mode = true;
  socket->modem.write(reinterpret_cast<const uint8_t*>(unfinished.data()), unfinished.size(), time->get_time());
  const auto result = socket->open();
  EXPECT_TRUE(result.is_ok()) << result.err_value();
  EXPECT_FALSE(socket->modem.command_mode);
}

TEST_F(RadioSocketTest, OtherFirmwareListsTheSettingsDifferently) {
  const auto socket = make(config());
  std::reverse(socket->modem.settings.begin(), socket->modem.settings.end());
  socket->modem.settings.emplace_back("NEW_SETTING", 4);
  socket->modem.prefix = "[1] ";
  const auto result = socket->open();
  EXPECT_TRUE(result.is_ok()) << result.err_value();
}

TEST_F(RadioSocketTest, DataOfThePeerDoesNotConfuseTheCheck) {
  const auto socket = make(config());
  const auto received = frame(Bytes(100, 7)) + "OK\r\n" + "S0:MAVLINK" + "\r\n" + "=3\r\n" + frame({ 1 });
  socket->modem.receive(received);
  socket->modem.before_settings = received + "\r\n";
  const auto result = socket->open();
  EXPECT_TRUE(result.is_ok()) << result.err_value();
  EXPECT_TRUE(receive_all(socket.get()).empty()) << "Nothing of it arrives later";
}

// What the peer gets of the check is no frame, and it does not damage the first one
TEST_F(RadioSocketTest, ThePeerReceivesOnlyDatagrams) {
  const auto socket = make(config());
  socket->modem.missed_escapes = 1;
  ASSERT_TRUE(socket->open().is_ok());
  ASSERT_TRUE(send(socket.get(), { 1, 2, 3 }).is_ok());
  EXPECT_EQ(socket->take_datagrams(), (std::vector<Bytes>{ { 1, 2, 3 } }));
}

TEST_F(RadioSocketTest, SendsOneFramePerDatagram) {
  const auto socket = opened(config());
  const Bytes datagram(114, 5);
  const auto result = send(socket.get(), datagram);
  ASSERT_TRUE(result.is_ok()) << result.err_value();
  EXPECT_EQ(result.ok_value(), datagram.size());
  const auto sent = socket->modem.take_for_air();
  EXPECT_EQ(sent, frame(datagram));
  EXPECT_EQ(sent.size(), 120u);
  EXPECT_EQ(socket->statistics().sent, 1u);
}

// 1000 B/s and 200 ms: frames of 50 bytes, 50 ms each
TEST_F(RadioSocketTest, DropsWhatWouldWaitTooLong) {
  const auto socket = opened(config());
  const Bytes datagram(44, 1);
  for (int i = 0; i < 10; ++i) {
    const auto result = send(socket.get(), datagram);
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(result.ok_value(), datagram.size()) << "A dropped datagram is a lost one, not an error";
  }
  EXPECT_EQ(socket->take_datagrams().size(), 4u);
  EXPECT_EQ(socket->statistics().sent, 4u);
  EXPECT_EQ(socket->statistics().dropped, 6u);

  time->advance_time(49 * MS);
  ASSERT_TRUE(send(socket.get(), datagram).is_ok());
  EXPECT_EQ(socket->take_datagrams().size(), 0u);
  time->advance_time(1 * MS);
  ASSERT_TRUE(send(socket.get(), datagram).is_ok());
  EXPECT_EQ(socket->take_datagrams().size(), 1u);
}

TEST_F(RadioSocketTest, KeepsTheByteRate) {
  const auto socket = opened(config());
  size_t bytes = 0;
  for (int i = 0; i < 10'000; ++i) {
    ASSERT_TRUE(send(socket.get(), Bytes(static_cast<size_t>(1 + i % 114), 1)).is_ok());
    bytes += socket->modem.take_for_air().size();
    time->advance_time(1 * MS);
  }
  // 10 s, and what may wait at the end
  EXPECT_LE(bytes, 10'200u);
  EXPECT_GE(bytes, 9'800u) << "The link should not stay idle either";
}

// An idle time is not saved up for later
TEST_F(RadioSocketTest, NoBurstAfterAPause) {
  const auto socket = opened(config());
  time->advance_time(60'000 * MS);
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(send(socket.get(), Bytes(44, 1)).is_ok());
  }
  EXPECT_EQ(socket->take_datagrams().size(), 4u);
}

// On a slow radio a full frame alone takes longer than the limit
TEST_F(RadioSocketTest, ALargeDatagramNeedsAnIdleLink) {
  auto slow = config();
  slow.byte_rate = 400;
  const auto socket = opened(slow);
  const Bytes large(114, 1);
  ASSERT_TRUE(send(socket.get(), large).is_ok());
  EXPECT_EQ(socket->take_datagrams().size(), 1u);
  time->advance_time(299 * MS);
  ASSERT_TRUE(send(socket.get(), large).is_ok());
  EXPECT_EQ(socket->take_datagrams().size(), 0u);
  time->advance_time(1 * MS);
  ASSERT_TRUE(send(socket.get(), large).is_ok());
  EXPECT_EQ(socket->take_datagrams().size(), 1u);
}

// The modem stopped the serial port, so the bytes pile up in this computer
TEST_F(RadioSocketTest, UnsentBytesCountAsQueue) {
  const auto socket = opened(config());
  socket->unsent = 160;
  ASSERT_TRUE(send(socket.get(), Bytes(44, 1)).is_ok());
  EXPECT_EQ(socket->statistics().dropped, 1u);
  socket->unsent = 150;
  ASSERT_TRUE(send(socket.get(), Bytes(44, 1)).is_ok());
  EXPECT_EQ(socket->statistics().dropped, 1u);
  EXPECT_EQ(socket->statistics().sent, 1u);
}

TEST_F(RadioSocketTest, SendErrors) {
  const auto socket = opened(config());
  const Bytes datagram{ 1, 2, 3 };
  EXPECT_TRUE(send(socket.get(), Bytes(115, 1)).is_err()) << "Too large";
  EXPECT_TRUE(send(socket.get(), { }).is_err()) << "Nothing to send";

  const auto wrong_ip = socket->send(datagram.data(), datagram.size(), Ipv4(10, 1, 2, 4), PEER_PORT);
  ASSERT_TRUE(wrong_ip.is_err());
  EXPECT_NE(wrong_ip.err_value().find("10.1.2.4:4567"), std::string::npos) << wrong_ip.err_value();
  EXPECT_NE(wrong_ip.err_value().find("10.1.2.3:4567"), std::string::npos) << wrong_ip.err_value();
  EXPECT_TRUE(socket->send(datagram.data(), datagram.size(), PEER_IP, PEER_PORT + 1).is_err());

  socket->write_error = "unplugged";
  const auto unplugged = send(socket.get(), datagram);
  ASSERT_TRUE(unplugged.is_err());
  EXPECT_EQ(unplugged.err_value(), "unplugged");

  EXPECT_TRUE(socket->close());
  EXPECT_FALSE(socket->close());
  EXPECT_TRUE(send(socket.get(), datagram).is_err());
  EXPECT_EQ(socket->statistics().sent, 0u);
}

TEST_F(RadioSocketTest, ReceivesDatagramsHoweverTheBytesArrive) {
  const std::vector<Bytes> datagrams{ { 1 }, Bytes(114, 0), { 0, 2, 0 }, Bytes(114, 9) };
  for (const size_t read_limit : { size_t{ 1 }, size_t{ 7 }, size_t{ 10'000 } }) {
    const auto socket = opened(config());
    socket->read_limit = read_limit;
    for (const auto& datagram : datagrams) {
      socket->modem.receive(frame(datagram));
    }
    EXPECT_EQ(receive_all(socket.get()), datagrams);
    EXPECT_EQ(socket->statistics().received, datagrams.size());
    EXPECT_EQ(socket->statistics().corrupted, 0u);
  }
}

TEST_F(RadioSocketTest, DamagedDatagramsAreCountedAndDropped) {
  const auto socket = opened(config());
  auto damaged = frame({ 1, 2, 3 });
  damaged[2] = static_cast<char>(damaged[2] ^ 1);
  socket->modem.receive(damaged + frame({ 4, 5, 6 }));
  EXPECT_EQ(receive_all(socket.get()), (std::vector<Bytes>{ { 4, 5, 6 } }));
  EXPECT_EQ(socket->statistics().received, 1u);
  EXPECT_EQ(socket->statistics().corrupted, 1u);
}

// A peer with larger air frames may send more than this side can
TEST_F(RadioSocketTest, ReceivesMoreThanItCanSend) {
  const auto socket = opened(config());
  const Bytes datagram(512, 3);
  socket->modem.receive(frame(datagram));
  EXPECT_EQ(receive_all(socket.get()), std::vector<Bytes>{ datagram });
}

TEST_F(RadioSocketTest, ReceiveErrors) {
  const auto socket = opened(config());
  Bytes buffer(512);
  socket->modem.receive(frame({ 1, 2, 3 }));
  EXPECT_TRUE(socket->receive(buffer.data(), 2).is_err()) << "The buffer is too small";
  socket->read_error = "unplugged";
  const auto result = socket->receive(buffer.data(), buffer.size());
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.err_value(), "unplugged");
}

TEST_F(RadioSocketTest, Bind) {
  const auto socket = make(config());
  EXPECT_TRUE(socket->bind(PEER_IP, 1).is_err()) << "Not open yet";
  ASSERT_TRUE(socket->open().is_ok());
  EXPECT_FALSE(socket->is_bound());
  EXPECT_TRUE(socket->bind(PEER_IP, 1).is_ok());
  EXPECT_TRUE(socket->is_bound());
  EXPECT_TRUE(socket->bind(PEER_IP, 1).is_err()) << "Like a UDP socket";
  EXPECT_TRUE(socket->close());
  EXPECT_FALSE(socket->is_bound());
}

TEST_F(RadioSocketTest, CanBeOpenedAgain) {
  const auto socket = opened(config());
  // The rest of the second one never comes
  socket->modem.receive(frame({ 1 }) + frame({ 1, 2, 3 }).substr(0, 4));
  Bytes buffer(512);
  ASSERT_EQ(socket->receive(buffer.data(), buffer.size()).ok_value().byte_count, 1u);
  ASSERT_EQ(socket->receive(buffer.data(), buffer.size()).ok_value().byte_count, 0u);
  EXPECT_TRUE(socket->close());
  ASSERT_TRUE(socket->open().is_ok());
  socket->modem.receive(frame({ 2 }));
  EXPECT_EQ(receive_all(socket.get()), std::vector<Bytes>{ { 2 } });
}
