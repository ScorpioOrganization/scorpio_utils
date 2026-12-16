/*
 * scorpio_utils - Scorpio Utility Library for C++
 * Copyright (C) 2026 Igor Zaworski
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "scorpio_utils/network/serial_framing.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "scorpio_utils/decorators.hpp"

using scorpio_utils::network::FrameDecoder;

static constexpr size_t CRC_SIZE = sizeof(uint32_t);
// The length byte of a COBS block that is full. The only one that does not stand for a zero at its end.
static constexpr uint8_t FULL_BLOCK = 0xff;

static constexpr std::array<uint32_t, 256> make_crc_table() {
  std::array<uint32_t, 256> table{ };
  for (uint32_t i = 0; i < table.size(); ++i) {
    uint32_t value = i;
    for (int bit = 0; bit < 8; ++bit) {
      value = (value & 1) != 0 ? (value >> 1) ^ 0xedb88320u : value >> 1;
    }
    table[i] = value;
  }
  return table;
}

// CRC-32 of Ethernet, zip and PNG
static uint32_t crc32(const uint8_t* data, size_t size) {
  static constexpr auto table = make_crc_table();
  uint32_t crc = 0xffffffffu;
  for (size_t i = 0; i < size; ++i) {
    crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
  }
  return ~crc;
}

static std::array<uint8_t, CRC_SIZE> crc_bytes(const uint8_t* data, size_t size) {
  const auto crc = crc32(data, size);
  return { SCU_AS(uint8_t, crc >> 24), SCU_AS(uint8_t, crc >> 16), SCU_AS(uint8_t, crc >> 8), SCU_AS(uint8_t, crc) };
}

std::vector<uint8_t> scorpio_utils::network::encode_frame(const uint8_t* data, size_t size) {
  const auto crc = crc_bytes(data, size);
  std::vector<uint8_t> frame;
  frame.reserve(max_frame_size(size));
  // Every block starts with its length (this byte included) and stands for its bytes and a zero, unless it is full
  size_t block_start = 0;
  frame.push_back(1);
  const auto append = [&](uint8_t byte) {
      // Closed only when more follows, so a full block at the very end costs nothing
      if (frame[block_start] == FULL_BLOCK) {
        block_start = frame.size();
        frame.push_back(1);
      }
      if (byte == 0) {
        block_start = frame.size();
        frame.push_back(1);
      } else {
        frame.push_back(byte);
        ++frame[block_start];
      }
    };
  for (size_t i = 0; i < size; ++i) {
    append(data[i]);
  }
  for (const auto byte : crc) {
    append(byte);
  }
  frame.push_back(0);
  return frame;
}

// The datagram in a frame without its end, nothing when the frame is damaged
static std::optional<std::vector<uint8_t>> decode_frame(const std::vector<uint8_t>& frame) {
  std::vector<uint8_t> content;
  content.reserve(frame.size());
  for (size_t pos = 0; pos < frame.size(); ) {
    const auto length = frame[pos];
    const auto block_end = pos + length;
    if (block_end > frame.size()) {
      return std::nullopt;
    }
    content.insert(content.end(), frame.begin() + SCU_AS(std::ptrdiff_t, pos + 1),
      frame.begin() + SCU_AS(std::ptrdiff_t, block_end));
    pos = block_end;
    if (length != FULL_BLOCK && pos != frame.size()) {
      content.push_back(0);
    }
  }
  if (content.size() <= CRC_SIZE) {
    return std::nullopt;
  }
  const auto size = content.size() - CRC_SIZE;
  const auto crc = crc_bytes(content.data(), size);
  if (!std::equal(crc.begin(), crc.end(), content.begin() + SCU_AS(std::ptrdiff_t, size))) {
    return std::nullopt;
  }
  content.resize(size);
  return content;
}

FrameDecoder::FrameDecoder(size_t max_datagram_size)
: _max_datagram_size(max_datagram_size) {
  _frame.reserve(max_frame_size(_max_datagram_size));
}

std::optional<std::vector<uint8_t>> FrameDecoder::push(uint8_t byte) {
  if (byte != 0) {
    if (_skipping) {
      return std::nullopt;
    }
    if (_frame.size() + 1 >= max_frame_size(_max_datagram_size)) {
      _skipping = true;
      ++_corrupted;
      _frame.clear();
      return std::nullopt;
    }
    _frame.push_back(byte);
    return std::nullopt;
  }
  if (std::exchange(_skipping, false) || _frame.empty()) {
    return std::nullopt;
  }
  auto datagram = decode_frame(_frame);
  _frame.clear();
  if (!datagram || datagram->size() > _max_datagram_size) {
    ++_corrupted;
    return std::nullopt;
  }
  return datagram;
}
