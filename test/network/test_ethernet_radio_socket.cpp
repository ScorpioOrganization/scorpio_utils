#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <future>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "modem_thread.hpp"
#include "scorpio_utils/network/ethernet_radio_socket.hpp"
#include "scorpio_utils/network/serial_framing.hpp"
#include "scorpio_utils/network/udp.hpp"

// The radio socket with a fake converter on the loopback interface, and a fake modem behind it. open() takes 3 s
// because the modem needs pauses, so the tests open as few sockets as they can.

using scorpio_utils::network::encode_frame;
using scorpio_utils::network::EthernetRadioSocket;
using scorpio_utils::network::EthernetRadioSocketConfig;
using scorpio_utils::network::FrameDecoder;
using scorpio_utils::network::Ipv4;
using scorpio_utils::network::localhost;
using scorpio_utils::network::UdpSocket;

using Bytes = std::vector<uint8_t>;

static constexpr uint16_t LOCAL_PORT = 14370;

static EthernetRadioSocketConfig config(const FakeConverter& converter) {
  EthernetRadioSocketConfig config;
  config.byte_rate = 5000;
  config.converter_ip = localhost;
  config.converter_port = converter.port();
  config.local_port = LOCAL_PORT;
  return config;
}

static std::string frame(const Bytes& datagram) {
  const auto bytes = encode_frame(datagram.data(), datagram.size());
  return { bytes.begin(), bytes.end() };
}

TEST(EthernetRadioSocket, SendsAndReceives) {
  FakeConverter converter(LOCAL_PORT);
  converter.packing_length = 7;
  ModemThread modem(&converter);
  const auto settings = config(converter);
  EthernetRadioSocket socket(settings);
  EXPECT_FALSE(socket.is_open());
  const auto opened = socket.open();
  ASSERT_TRUE(opened.is_ok()) << opened.err_value();
  EXPECT_TRUE(socket.is_open());

  Bytes datagram(114);
  std::iota(datagram.begin(), datagram.end(), uint8_t{ 200 });
  std::ignore = modem.with_modem([](auto& fake) { return fake.take_for_air(); });
  const auto result = socket.send(datagram.data(), datagram.size(), settings.peer_ip, settings.peer_port);
  ASSERT_TRUE(result.is_ok()) << result.err_value();
  std::string sent;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (sent.size() < 120 && std::chrono::steady_clock::now() < deadline) {
    sent += modem.with_modem([](auto& fake) { return fake.take_for_air(); });
    // open() ends what the peer got of its commands with a zero, which can still be on its way here
    sent.erase(0, std::min(sent.find_first_not_of('\0'), sent.size()));
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(sent, frame(datagram));

  // Someone else in the network must not be able to send anything into the stream
  UdpSocket stranger(true);
  const Bytes strange = encode_frame(Bytes{ 6, 6, 6 }.data(), 3);
  ASSERT_TRUE(stranger.send(strange.data(), strange.size(), localhost, LOCAL_PORT).is_ok());
  modem.with_modem([&](auto& fake) { fake.receive(frame(datagram)); });
  Bytes buffer(512);
  const auto info = socket.receive(buffer.data(), buffer.size());
  ASSERT_TRUE(info.is_ok()) << info.err_value();
  buffer.resize(info.ok_value().byte_count);
  EXPECT_EQ(buffer, datagram);
  EXPECT_EQ(info.ok_value().remote_ip, settings.peer_ip);
  EXPECT_EQ(info.ok_value().remote_port, settings.peer_port);
  EXPECT_EQ(socket.statistics().corrupted, 0u);

  EthernetRadioSocket other(settings);
  const auto other_opened = other.open();
  ASSERT_TRUE(other_opened.is_err()) << "The port is in use";
  EXPECT_NE(other_opened.err_value().find(std::to_string(LOCAL_PORT)), std::string::npos) << other_opened.err_value();
  EXPECT_FALSE(other.is_open());

  auto received = std::async(std::launch::async, [&] {
        Bytes data(512);
        while (socket.receive(data.data(), data.size()).is_ok()) { }
      });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(socket.close());
  received.wait();
  EXPECT_LT(std::chrono::steady_clock::now() - start,
    std::chrono::milliseconds(500)) << "close() has to wake receive()";
  EXPECT_FALSE(socket.is_open());
  EXPECT_FALSE(socket.close());
}

TEST(EthernetRadioSocket, EveryAddressHasToBeSet) {
  const FakeConverter converter(LOCAL_PORT);
  for (const std::string name : { "converter_ip", "converter_port", "local_port" }) {
    auto settings = config(converter);
    if (name == "converter_ip") {
      settings.converter_ip = Ipv4();
    } else {
      (name == "converter_port" ? settings.converter_port : settings.local_port) = 0;
    }
    EthernetRadioSocket socket(settings);
    const auto result = socket.open();
    ASSERT_TRUE(result.is_err()) << name;
    EXPECT_NE(result.err_value().find(name), std::string::npos) << result.err_value();
  }
}

// The converter is there, the modem behind it is not
TEST(EthernetRadioSocket, AModemThatDoesNotAnswer) {
  FakeConverter converter(LOCAL_PORT);
  ModemThread modem(&converter);
  modem.with_modem([](auto& fake) { fake.connected = false; });
  EthernetRadioSocket socket(config(converter));
  const auto start = std::chrono::steady_clock::now();
  const auto result = socket.open();
  ASSERT_TRUE(result.is_err());
  EXPECT_NE(result.err_value().find("does not answer"), std::string::npos) << result.err_value();
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(16));
  EXPECT_FALSE(socket.is_open());
}
