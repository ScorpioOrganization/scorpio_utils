#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "scorpio_utils/network/serial_framing.hpp"

using scorpio_utils::network::encode_frame;
using scorpio_utils::network::FrameDecoder;
using scorpio_utils::network::max_frame_size;

using Bytes = std::vector<uint8_t>;

static constexpr size_t MAX_SIZE = 512;

static Bytes frame(const Bytes& datagram) {
  return encode_frame(datagram.data(), datagram.size());
}

static Bytes operator+(Bytes a, const Bytes& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

static std::vector<Bytes> decode(FrameDecoder* decoder, const Bytes& stream) {
  std::vector<Bytes> datagrams;
  for (const auto byte : stream) {
    if (auto datagram = decoder->push(byte)) {
      datagrams.push_back(std::move(*datagram));
    }
  }
  return datagrams;
}

static Bytes random_bytes(std::mt19937* random, size_t size) {
  Bytes bytes(size);
  std::generate(bytes.begin(), bytes.end(), [&] { return static_cast<uint8_t>((*random)()); });
  return bytes;
}

// Every size with the contents that matter to the encoding: nothing to replace, everything, and a mix
TEST(SerialFraming, EverySizeArrives) {
  std::mt19937 random(1);
  FrameDecoder decoder(MAX_SIZE);
  for (size_t size = 1; size <= MAX_SIZE; ++size) {
    Bytes counting(size);
    std::iota(counting.begin(), counting.end(), uint8_t{ 0 });
    for (const auto& datagram : { Bytes(size, 0), Bytes(size, 1), Bytes(size, 0xff), counting,
        random_bytes(&random, size) }) {
      const auto encoded = frame(datagram);
      EXPECT_LE(encoded.size(), max_frame_size(size));
      ASSERT_EQ(std::count(encoded.begin(), encoded.end(), 0), 1) << "Only the end of a frame is a zero";
      ASSERT_EQ(encoded.back(), 0);
      ASSERT_EQ(decode(&decoder, encoded), std::vector<Bytes>{ datagram }) << "size " << size;
    }
  }
  EXPECT_EQ(decoder.corrupted(), 0u);
}

// What the docs and the configuration of the radio promise
TEST(SerialFraming, OverheadIsSixBytesUpTo250) {
  EXPECT_EQ(max_frame_size(1), 7u);
  EXPECT_EQ(max_frame_size(114), 120u);
  EXPECT_EQ(max_frame_size(250), 256u);
  EXPECT_EQ(max_frame_size(251), 258u);
  EXPECT_EQ(max_frame_size(504), 511u);
  EXPECT_EQ(max_frame_size(505), 513u);
}

// The peers may run different versions of this library, so the bytes on the link must not change unnoticed
TEST(SerialFraming, WireFormat) {
  // CRC-32 of "123456789" is cbf43926, the check value every description of this CRC gives
  EXPECT_EQ(frame({ '1', '2', '3', '4', '5', '6', '7', '8', '9' }),
    (Bytes{ 14, '1', '2', '3', '4', '5', '6', '7', '8', '9', 0xcb, 0xf4, 0x39, 0x26, 0 }));
  // CRC-32 of one zero byte is d202ef8d
  EXPECT_EQ(frame({ 0 }), (Bytes{ 1, 5, 0xd2, 0x02, 0xef, 0x8d, 0 }));
}

TEST(SerialFraming, SplitAndMergedInput) {
  const std::vector<Bytes> datagrams{ { 1, 2, 3 }, { 0 }, Bytes(300, 7), { 0, 0, 5 } };
  Bytes stream;
  for (const auto& datagram : datagrams) {
    stream = stream + frame(datagram);
  }
  FrameDecoder decoder(MAX_SIZE);
  const auto half = static_cast<Bytes::difference_type>(stream.size() / 2);
  auto received = decode(&decoder, Bytes(stream.begin(), stream.begin() + half));
  for (auto& datagram : decode(&decoder, Bytes(stream.begin() + half, stream.end()))) {
    received.push_back(std::move(datagram));
  }
  EXPECT_EQ(received, datagrams);
}

// A damaged frame is dropped and the one after the next end of a frame arrives. Never a datagram nobody sent.
TEST(SerialFraming, SurvivesLostFlippedAndInsertedBytes) {
  std::mt19937 random(2);
  for (const size_t size : { size_t{ 1 }, size_t{ 20 }, size_t{ 114 }, size_t{ 400 } }) {
    const auto damaged = random_bytes(&random, size);
    const Bytes next{ 1, 2, 3 };
    const Bytes last{ 4, 5, 6 };
    const auto good = frame(damaged);
    for (size_t i = 0; i < good.size(); ++i) {
      const auto position = static_cast<Bytes::difference_type>(i);
      Bytes lost = good;
      lost.erase(lost.begin() + position);
      Bytes inserted = good;
      inserted.insert(inserted.begin() + position, static_cast<uint8_t>(1 + random() % 255));
      std::vector<Bytes> streams{ lost, inserted };
      for (int bit = 0; bit < 8; ++bit) {
        Bytes flipped = good;
        flipped[i] = static_cast<uint8_t>(flipped[i] ^ (1 << bit));
        streams.push_back(flipped);
      }
      for (const auto& stream : streams) {
        FrameDecoder decoder(MAX_SIZE);
        const auto received = decode(&decoder, stream + frame(next) + frame(last));
        ASSERT_FALSE(received.empty());
        // The end of the damaged frame may be what got lost, then the next one goes with it
        ASSERT_EQ(received.back(), last);
        ASSERT_LE(received.size(), 2u);
        if (received.size() == 2) {
          ASSERT_EQ(received.front(), next);
        }
        ASSERT_GE(decoder.corrupted(), 1u);
      }
    }
  }
}

TEST(SerialFraming, GarbageGivesNothing) {
  std::mt19937 random(3);
  FrameDecoder decoder(MAX_SIZE);
  EXPECT_TRUE(decode(&decoder, random_bytes(&random, 200'000)).empty());
  EXPECT_GT(decoder.corrupted(), 0u);
  const Bytes datagram{ 1, 2, 3 };
  EXPECT_EQ(decode(&decoder, Bytes{ 0 } + frame(datagram)), std::vector<Bytes>{ datagram });
}

// What a modem prints while it is configured
TEST(SerialFraming, TextBeforeTheFirstFrame) {
  FrameDecoder decoder(MAX_SIZE);
  const std::string text = "OK\r\nS3:NETID=25\r\n";
  const Bytes datagram{ 1, 2, 3 };
  EXPECT_EQ(decode(&decoder, Bytes(text.begin(), text.end()) + Bytes{ 0 } + frame(datagram)),
    std::vector<Bytes>{ datagram });
  EXPECT_EQ(decoder.corrupted(), 1u);
}

TEST(SerialFraming, IdleZerosAreNotCorruption) {
  FrameDecoder decoder(MAX_SIZE);
  EXPECT_TRUE(decode(&decoder, Bytes(100, 0)).empty());
  EXPECT_EQ(decoder.corrupted(), 0u);
}

TEST(SerialFraming, OversizedFramesAreDropped) {
  FrameDecoder decoder(114);
  EXPECT_TRUE(decode(&decoder, frame(Bytes(115, 1))).empty());
  EXPECT_EQ(decoder.corrupted(), 1u);
  // A link that sends without end, counted once
  EXPECT_TRUE(decode(&decoder, Bytes(1'000'000, 1)).empty());
  EXPECT_TRUE(decode(&decoder, { 0 }).empty());
  EXPECT_EQ(decoder.corrupted(), 2u);
  const Bytes datagram(114, 1);
  EXPECT_EQ(decode(&decoder, frame(datagram)), std::vector<Bytes>{ datagram });
}

// ScorpioUdp has no empty packets, and receive() could not report one
TEST(SerialFraming, EmptyDatagramIsDropped) {
  FrameDecoder decoder(MAX_SIZE);
  EXPECT_TRUE(decode(&decoder, frame({ })).empty());
  EXPECT_EQ(decoder.corrupted(), 1u);
}
