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

#include "scorpio_utils/network/radio_socket.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "scorpio_utils/assert.hpp"
#include "scorpio_utils/decorators.hpp"

using std::literals::string_literals::operator""s;
using scorpio_utils::Expected;
using scorpio_utils::Success;
using scorpio_utils::network::RadioSocket;
using scorpio_utils::network::RadioSocketConfig;
using scorpio_utils::network::UdpMessageInfo;

static constexpr int64_t MS = 1'000'000;
static constexpr int64_t SECOND = 1'000 * MS;

// The largest datagram whose frame fits into one air frame
static size_t datagram_limit(size_t air_frame_size) {
  size_t size = SCU_UDP_MAX_PACKET_SIZE;
  while (size > 0 && scorpio_utils::network::max_frame_size(size) > air_frame_size) {
    --size;
  }
  return size;
}

// The settings in the answer to ATI5, lines like "S6:MAVLINK=0". By name, because the numbers differ between firmware
// versions. Whatever else is in the text (the echo of the command, data of the peer) is skipped.
static std::map<std::string, uint64_t> parse_settings(const std::string& text) {
  constexpr size_t max_digits = 18;
  const auto is_name = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '/'; };
  const auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
  std::map<std::string, uint64_t> settings;
  for (size_t equals = text.find('='); equals != std::string::npos; equals = text.find('=', equals + 1)) {
    size_t name = equals;
    while (name > 0 && is_name(text[name - 1])) {
      --name;
    }
    size_t number = name == 0 ? 0 : name - 1;
    while (number > 0 && is_digit(text[number - 1])) {
      --number;
    }
    if (name == equals || name == 0 || text[name - 1] != ':' || number == name - 1 || number == 0 ||
      text[number - 1] != 'S') {
      continue;
    }
    size_t end = equals + 1;
    while (end < text.size() && is_digit(text[end])) {
      ++end;
    }
    // Without the end of the line the rest of the number may be missing
    if (end == equals + 1 || end - equals > max_digits || end == text.size() || text[end] != '\r') {
      continue;
    }
    settings[text.substr(name, equals - name)] = std::stoull(text.substr(equals + 1, end - equals - 1));
  }
  return settings;
}

RadioSocket::RadioSocket(
  RadioSocketConfig config, std::shared_ptr<logger::Logger> logger,
  std::shared_ptr<time_provider::TimeProvider> time_provider)
: _config(config),
  _max_datagram_size(datagram_limit(config.air_frame_size)),
  _time_provider(std::move(time_provider)),
  _logger(std::move(logger)),
  _decoder(SCU_UDP_MAX_PACKET_SIZE) {
  SCU_ASSERT(_time_provider, "RadioSocket needs a clock, got a null pointer");
}

Expected<std::string, std::string> RadioSocket::read_text(int64_t duration, const std::string& end, int64_t silence) {
  std::string text;
  const auto deadline = _time_provider->get_time() + duration;
  auto give_up = deadline;
  while (true) {
    const auto left = give_up - _time_provider->get_time();
    if (left <= 0) {
      return text;
    }
    auto count = read_link(_read_buffer.data(), _read_buffer.size(), left);
    if (count.is_err()) {
      return Unexpected(std::move(count).err_value());
    }
    if (count.ok_value() == 0) {
      continue;
    }
    text.append(_read_buffer.begin(), _read_buffer.begin() + SCU_AS(std::ptrdiff_t, count.ok_value()));
    if (!end.empty() && text.find(end) != std::string::npos) {
      return text;
    }
    give_up = std::min(deadline, _time_provider->get_time() + silence);
  }
}

Expected<Success, std::string> RadioSocket::write_text(const std::string& text) {
  return write_link(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

Expected<std::map<std::string, uint64_t>, std::string> RadioSocket::read_modem_settings() {
  // The modem takes "+++" for a command only when nothing is sent to it for a second before and after
  constexpr int64_t pause = 1'100 * MS;
  constexpr int64_t between_characters = 50 * MS;
  constexpr int64_t short_wait = 100 * MS;
  // The list takes 0.1 s at 57600 baud
  constexpr int64_t answer_time = 1'500 * MS;
  constexpr int64_t silence = 300 * MS;

  struct Step {
    std::string text;       // What to send first
    int64_t wait;           // How long to read after that
    std::string end;        // What ends it earlier
    int64_t silence;
  };
  const auto run = [this](const Step& step) -> Expected<std::string, std::string> {
      if (!step.text.empty()) {
        auto written = write_text(step.text);
        if (written.is_err()) {
          return Unexpected(std::move(written).err_value());
        }
      }
      return read_text(step.wait, step.end, step.silence);
    };

  std::string answer;
  for (const auto& step : {
    Step{ "", pause, "", pause },
    Step{ "+", between_characters, "", between_characters },
    Step{ "+", between_characters, "", between_characters },
    Step{ "+", pause + short_wait, "OK\r\n", pause + short_wait },
    // It can still be in command mode, when this process was killed there. "+++" is a wrong command then, and this
    // ends it. So the rest works without an "OK" as well.
    Step{ "\r\n", short_wait, "", short_wait },
    Step{ "ATI5\r\n", answer_time, "", silence },
  }) {
    auto result = run(step);
    if (result.is_err()) {
      return Unexpected(std::move(result).err_value());
    }
    answer = std::move(result).ok_value();
  }
  auto finished = run({ "ATO\r\n", short_wait, "", short_wait });
  if (finished.is_err()) {
    return Unexpected(std::move(finished).err_value());
  }
  return parse_settings(answer);
}

Expected<Success, std::string> RadioSocket::check_modem() {
  // The manual says that "+++" can get missed
  constexpr int tries = 3;
  const std::string air_frame_size = "AIR_FRAMELEN";
  const std::string mavlink = "MAVLINK";
  const std::string encryption = "ENCRYPTION_LEVEL";

  std::map<std::string, uint64_t> settings;
  for (int i = 0; i < tries && (settings.count(air_frame_size) == 0 || settings.count(mavlink) == 0); ++i) {
    auto result = read_modem_settings();
    if (result.is_err()) {
      return Unexpected(std::move(result).err_value());
    }
    if (!result.ok_value().empty()) {
      settings = std::move(result).ok_value();
    }
  }
  if (settings.empty()) {
    return Unexpected("The radio modem does not answer. Is it powered and connected, and is the baud rate right?"s);
  }
  std::string list;
  for (const auto& [name, value] : settings) {
    list += fmt::format("{}{}={}", list.empty() ? "" : ", ", name, value);
  }
  SCU_LOG_INFO(_logger, "Settings of the radio modem: {}", list);

  std::string problems;
  const auto add_problem = [&problems](const std::string& problem) {
      problems += (problems.empty() ? "" : "; ") + problem;
    };
  for (const auto& name : { air_frame_size, mavlink }) {
    if (settings.count(name) == 0) {
      add_problem("it does not tell its " + name);
    }
  }
  if (const auto it = settings.find(air_frame_size); it != settings.end() && it->second < _config.air_frame_size) {
    add_problem(fmt::format("{} is {}, but air_frame_size of this socket is {}", air_frame_size, it->second,
      _config.air_frame_size));
  }
  if (const auto it = settings.find(mavlink); it != settings.end() && it->second != 0) {
    add_problem(fmt::format("{} is {}, but it has to be 0 (raw data)", mavlink, it->second));
  }
  if (!problems.empty()) {
    return Unexpected("The settings of the radio modem do not fit: " + problems);
  }
  if (const auto it = settings.find(encryption); it != settings.end() && it->second == 0) {
    SCU_LOG_WARNING(_logger, "{} of the radio modem is 0: anyone with such a modem can listen and send commands",
      encryption);
  }
  return Success::instance();
}

Expected<Success, std::string> RadioSocket::open() {
  std::ignore = close();
  if (_config.byte_rate == 0) {
    return Unexpected("byte_rate of the radio socket is not set"s);
  }
  if (_config.max_queue_time <= 0) {
    return Unexpected("max_queue_time of the radio socket has to be positive"s);
  }
  if (_max_datagram_size == 0) {
    return Unexpected(fmt::format("air_frame_size of the radio socket is {}, not enough for any datagram",
      _config.air_frame_size));
  }
  auto opened = open_link();
  if (opened.is_err()) {
    return opened;
  }
  auto checked = check_modem();
  if (checked.is_ok()) {
    // Ends what the peer got of the commands, or its decoder would take them for the start of the first frame
    constexpr uint8_t end_of_frame = 0;
    checked = write_link(&end_of_frame, 1);
  }
  if (checked.is_err()) {
    std::ignore = close_link();
    return checked;
  }
  _decoder.reset();
  _read_size = 0;
  _read_position = 0;
  _busy_until = _time_provider->get_time();
  return checked;
}

bool RadioSocket::close() noexcept {
  _is_bound.store(false, std::memory_order_relaxed);
  return close_link();
}

Expected<Success, std::string> RadioSocket::bind(Ipv4, Port) {
  if (!is_open()) {
    return Unexpected("Radio socket is not open"s);
  }
  if (_is_bound.exchange(true, std::memory_order_relaxed)) {
    return Unexpected("Radio socket is already bound"s);
  }
  return Success::instance();
}

SCU_HOT Expected<size_t, std::string> RadioSocket::send(
  const uint8_t* data, size_t size, Ipv4 remote_ip, Port remote_port) {
  if (SCU_UNLIKELY(!is_open())) {
    return Unexpected("Radio socket is closed"s);
  }
  if (SCU_UNLIKELY(size == 0 || size > _max_datagram_size)) {
    return Unexpected(fmt::format("Radio socket cannot send a datagram of {} bytes, it carries 1 to {}", size,
      _max_datagram_size));
  }
  if (SCU_UNLIKELY(!(remote_ip == _config.peer_ip) || remote_port != _config.peer_port)) {
    return Unexpected(fmt::format("Radio socket cannot send to {}:{}, its only peer is {}:{}", remote_ip.str(),
      remote_port, _config.peer_ip.str(), _config.peer_port));
  }
  const auto frame = encode_frame(data, size);
  const auto time_to_send = [this](size_t bytes) {
      return SCU_AS(int64_t, bytes * SCU_AS(size_t, SECOND) / _config.byte_rate);
    };
  const auto now = _time_provider->get_time();
  const auto wait = std::max({ int64_t{ 0 }, _busy_until - now, time_to_send(unsent_bytes()) });
  const auto duration = time_to_send(frame.size());
  if (wait > 0 && wait + duration > _config.max_queue_time) {
    _dropped.fetch_add(1, std::memory_order_relaxed);
    return size;
  }
  auto written = write_link(frame.data(), frame.size());
  if (SCU_UNLIKELY(written.is_err())) {
    return Unexpected(std::move(written).err_value());
  }
  _busy_until = now + wait + duration;
  _sent.fetch_add(1, std::memory_order_relaxed);
  return size;
}

SCU_HOT Expected<UdpMessageInfo, std::string> RadioSocket::receive(uint8_t* data, size_t size) {
  // Nobody needs this function to return without a datagram, but it must not hide a closed link for long
  constexpr int64_t timeout = SECOND;
  while (true) {
    while (_read_position < _read_size) {
      const auto datagram = _decoder.push(_read_buffer[_read_position++]);
      if (!datagram) {
        continue;
      }
      if (SCU_UNLIKELY(datagram->size() > size)) {
        return Unexpected(fmt::format("A datagram of {} bytes does not fit into the buffer of {}", datagram->size(),
          size));
      }
      _corrupted.store(_decoder.corrupted(), std::memory_order_relaxed);
      _received.fetch_add(1, std::memory_order_relaxed);
      std::copy(datagram->begin(), datagram->end(), data);
      return UdpMessageInfo{ datagram->size(), _config.peer_ip, _config.peer_port };
    }
    _corrupted.store(_decoder.corrupted(), std::memory_order_relaxed);
    auto count = read_link(_read_buffer.data(), _read_buffer.size(), timeout);
    if (SCU_UNLIKELY(count.is_err())) {
      return Unexpected(std::move(count).err_value());
    }
    if (count.ok_value() == 0) {
      return UdpMessageInfo{ 0, _config.peer_ip, _config.peer_port };
    }
    _read_position = 0;
    _read_size = count.ok_value();
  }
}
