#include <gtest/gtest.h>

extern "C" {
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
}

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "modem_thread.hpp"
#include "scorpio_utils/network/serial_framing.hpp"
#include "scorpio_utils/network/uart_radio_socket.hpp"

// The radio socket on a pseudo terminal, with a fake modem at its other end. open() takes 3 s because the modem needs
// pauses, so the tests open as few sockets as they can.

using scorpio_utils::network::encode_frame;
using scorpio_utils::network::FrameDecoder;
using scorpio_utils::network::Ipv4;
using scorpio_utils::network::UartRadioSocket;
using scorpio_utils::network::UartRadioSocketConfig;

using Bytes = std::vector<uint8_t>;

static UartRadioSocketConfig config(const Pty& pty) {
  UartRadioSocketConfig config;
  config.device = pty.device();
  config.byte_rate = 5000;
  return config;
}

static bool send(UartRadioSocket* socket, const UartRadioSocketConfig& config, const Bytes& datagram) {
  const auto result = socket->send(datagram.data(), datagram.size(), config.peer_ip, config.peer_port);
  return result.is_ok() && result.ok_value() == datagram.size();
}

static std::string frame(const Bytes& datagram) {
  const auto bytes = encode_frame(datagram.data(), datagram.size());
  return { bytes.begin(), bytes.end() };
}

// Collects what goes on the air until `last` arrives there
static std::optional<std::vector<Bytes>> sent_until(ModemThread* modem, const Bytes& last) {
  std::vector<Bytes> datagrams;
  FrameDecoder decoder(512);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    for (const auto character : modem->with_modem([](auto& fake) { return fake.take_for_air(); })) {
      if (auto datagram = decoder.push(static_cast<uint8_t>(character))) {
        datagrams.push_back(std::move(*datagram));
        if (datagrams.back() == last) {
          return datagrams;
        }
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return std::nullopt;
}

TEST(UartRadioSocket, SendsAndReceives) {
  Pty pty;
  ModemThread modem(&pty);
  const auto settings = config(pty);
  UartRadioSocket socket(settings);
  EXPECT_FALSE(socket.is_open());
  const auto opened = socket.open();
  ASSERT_TRUE(opened.is_ok()) << opened.err_value();
  EXPECT_TRUE(socket.is_open());

  // Every byte has to get through, a terminal changes or swallows many of them unless it is told not to
  Bytes first(114);
  Bytes second(114);
  Bytes third(28);
  uint8_t value = 0;
  for (auto* bytes : { &first, &second, &third }) {
    for (auto& byte : *bytes) {
      byte = value++;
    }
  }
  for (const auto& datagram : { first, second, third }) {
    ASSERT_TRUE(send(&socket, settings, datagram));
  }
  EXPECT_EQ(sent_until(&modem, third), (std::vector<Bytes>{ first, second, third }));

  for (const auto& datagram : { first, second, third }) {
    modem.with_modem([&](auto& fake) { fake.receive(frame(datagram)); });
    Bytes buffer(512);
    const auto info = socket.receive(buffer.data(), buffer.size());
    ASSERT_TRUE(info.is_ok()) << info.err_value();
    buffer.resize(info.ok_value().byte_count);
    EXPECT_EQ(buffer, datagram);
    EXPECT_EQ(info.ok_value().remote_ip, settings.peer_ip);
    EXPECT_EQ(info.ok_value().remote_port, settings.peer_port);
  }
}

TEST(UartRadioSocket, SetsUpThePort) {
  Pty pty;
  const int port = ::open(pty.device().c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  ASSERT_GE(port, 0);
  ModemThread modem(&pty);
  auto settings = config(pty);
  settings.baud_rate = 921600;
  UartRadioSocket socket(settings);
  const auto opened = socket.open();
  ASSERT_TRUE(opened.is_ok()) << opened.err_value();

  termios attributes;
  ASSERT_EQ(::tcgetattr(port, &attributes), 0);
  EXPECT_EQ(::cfgetispeed(&attributes), static_cast<speed_t>(B921600));
  EXPECT_EQ(::cfgetospeed(&attributes), static_cast<speed_t>(B921600));
  EXPECT_EQ(attributes.c_lflag & static_cast<tcflag_t>(ICANON | ECHO | ISIG), 0u);
  EXPECT_EQ(attributes.c_iflag & static_cast<tcflag_t>(IXON | ICRNL | ISTRIP), 0u);
  EXPECT_EQ(attributes.c_oflag & static_cast<tcflag_t>(OPOST), 0u);
  EXPECT_EQ(attributes.c_cflag & static_cast<tcflag_t>(CSIZE), static_cast<tcflag_t>(CS8));
  EXPECT_EQ(attributes.c_cflag & CRTSCTS, 0u);
  EXPECT_NE(attributes.c_cflag & static_cast<tcflag_t>(CLOCAL), 0u) << "The modem has no carrier detect wire";

  // Two processes on one port would each get a part of the bytes
  UartRadioSocket other(settings);
  const auto other_opened = other.open();
  ASSERT_TRUE(other_opened.is_err());
  EXPECT_NE(other_opened.err_value().find(pty.device()), std::string::npos) << other_opened.err_value();
  EXPECT_NE(other_opened.err_value().find("in use"), std::string::npos) << other_opened.err_value();
  EXPECT_TRUE(socket.is_open());
  ::close(port);
}

TEST(UartRadioSocket, HardwareFlowControl) {
  Pty pty;
  const int port = ::open(pty.device().c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  ASSERT_GE(port, 0);
  ModemThread modem(&pty);
  auto settings = config(pty);
  settings.hardware_flow_control = true;
  UartRadioSocket socket(settings);
  const auto opened = socket.open();
  ASSERT_TRUE(opened.is_ok()) << opened.err_value();
  termios attributes;
  ASSERT_EQ(::tcgetattr(port, &attributes), 0);
  EXPECT_NE(attributes.c_cflag & CRTSCTS, 0u);
  ::close(port);
}

TEST(UartRadioSocket, OpenErrorsNameTheDevice) {
  const auto error = [](const std::string& device, uint32_t baud_rate) {
      UartRadioSocketConfig settings;
      settings.device = device;
      settings.baud_rate = baud_rate;
      settings.byte_rate = 1000;
      UartRadioSocket socket(settings);
      const auto result = socket.open();
      EXPECT_FALSE(socket.is_open());
      return result.is_err() ? result.err_value() : std::string("no error");
    };
  EXPECT_NE(error("/dev/no_such_port", 57600).find("/dev/no_such_port"), std::string::npos);
  EXPECT_NE(error("/dev/null", 57600).find("/dev/null is not a serial port"), std::string::npos);
  EXPECT_NE(error("", 57600).find("device"), std::string::npos);
  const Pty pty;
  EXPECT_NE(error(pty.device(), 56000).find("56000"), std::string::npos);
}

TEST(UartRadioSocket, CloseWakesReceive) {
  Pty pty;
  ModemThread modem(&pty);
  UartRadioSocket socket(config(pty));
  ASSERT_TRUE(socket.open().is_ok());
  std::atomic<bool> receiving{ false };
  auto received = std::async(std::launch::async, [&] {
        Bytes buffer(512);
        receiving.store(true);
        while (socket.receive(buffer.data(), buffer.size()).is_ok()) { }
      });
  while (!receiving.load()) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  // close() waits for receive() to let go of the port, so both have to be quick
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(socket.close());
  received.wait();
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
  EXPECT_FALSE(socket.is_open());
  EXPECT_FALSE(socket.close());
}

// The kernel takes only as much as fits into its buffer. Nothing may block or fail then, and the frames sent once the
// modem reads again have to arrive.
TEST(UartRadioSocket, SurvivesAModemThatStopsReading) {
  Pty pty;
  ModemThread modem(&pty);
  auto settings = config(pty);
  settings.byte_rate = 1'000'000'000;
  UartRadioSocket socket(settings);
  ASSERT_TRUE(socket.open().is_ok());
  modem.set_reading(false);
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 2000; ++i) {
    ASSERT_TRUE(send(&socket, settings, Bytes(114, 1)));
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));

  modem.set_reading(true);
  const Bytes last{ 1, 2, 3 };
  // Let the modem make room first
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  ASSERT_TRUE(send(&socket, settings, last));
  const auto sent = sent_until(&modem, last);
  ASSERT_TRUE(sent) << "The frame after the unfinished one was lost as well";
  EXPECT_LT(sent->size(), 2000u) << "The test did not fill the buffer";
}

// The last packets say goodbye to the peer, so closing must not throw them away
TEST(UartRadioSocket, CloseSendsWhatIsQueued) {
  Pty pty;
  ModemThread modem(&pty);
  const auto settings = config(pty);
  UartRadioSocket socket(settings);
  ASSERT_TRUE(socket.open().is_ok());
  const Bytes last{ 1, 2, 3 };
  ASSERT_TRUE(send(&socket, settings, last));
  EXPECT_TRUE(socket.close());
  EXPECT_TRUE(sent_until(&modem, last));
}

TEST(UartRadioSocket, AnUnpluggedPortIsAnError) {
  Pty pty;
  UartRadioSocket socket(config(pty));
  {
    ModemThread modem(&pty);
    ASSERT_TRUE(socket.open().is_ok());
  }
  pty.hang_up();
  Bytes buffer(512);
  EXPECT_TRUE(socket.receive(buffer.data(), buffer.size()).is_err());
  EXPECT_FALSE(send(&socket, config(pty), { 1, 2, 3 }));
}
