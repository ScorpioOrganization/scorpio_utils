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

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace scorpio_utils::network {
/**
 * Datagrams on a link that carries a stream of bytes, like a radio modem on a serial port. Such a link has no packet
 * boundaries, and it can lose or damage any of the bytes.
 *
 * A frame is `COBS(datagram + CRC-32) + 0x00`. COBS (Consistent Overhead Byte Stuffing) replaces every zero, so the one
 * at the end is the only one and a receiver finds the next frame after any damage. The CRC is the one of Ethernet and
 * zip, most significant byte first. Both sides of the link have to use the same format.
 */

/// The most bytes a frame with a datagram of `size` bytes takes: 6 more than the datagram up to 250 bytes, and one more
/// for every 254 bytes after that
constexpr size_t max_frame_size(size_t size) noexcept {
  constexpr size_t crc_size = 4;
  constexpr size_t block_size = 254;
  const size_t content = size + crc_size;
  return content + (content + block_size - 1) / block_size + 1;
}

std::vector<uint8_t> encode_frame(const uint8_t* data, size_t size);

/// Finds the datagrams in a stream of bytes. What is damaged is dropped, it never gives a datagram nobody sent (apart
/// from the 1 in 4 billion a CRC-32 misses).
class FrameDecoder {
  const size_t _max_datagram_size;
  // Of the current frame, without its end. Never longer than the largest frame.
  std::vector<uint8_t> _frame;
  // The current frame is too long, skip the rest of it
  bool _skipping{ false };
  uint64_t _corrupted{ 0 };

public:
  /// Larger datagrams count as damaged
  explicit FrameDecoder(size_t max_datagram_size);

  /// Takes the next byte of the stream. Returns the datagram that ends with it, if there is one.
  std::optional<std::vector<uint8_t>> push(uint8_t byte);

  /// Forgets the unfinished frame, for a link that starts anew
  void reset() noexcept {
    _frame.clear();
    _skipping = false;
  }

  /// Frames dropped so far, also what is not a frame at all
  uint64_t corrupted() const noexcept {
    return _corrupted;
  }
};
}  // namespace scorpio_utils::network
