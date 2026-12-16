#pragma once

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

// The serial side of an RFD868x or RFD900x modem: what comes in goes on the air, "+++" between two pauses of a second
// switches to commands, "ATI5" lists the settings and "ATO" switches back. Not thread safe.
class FakeModem {
  static constexpr int64_t GUARD_TIME = 1'000'000'000;

  // Far enough in the past that the first byte follows a pause, whatever the clock starts with
  int64_t _last_byte_time = std::numeric_limits<int64_t>::min() / 2;
  int _escape_characters = 0;
  std::string _command;
  std::string _to_host;
  std::string _to_air;

  void run_command(const std::string& command) {
    if (command == "ATI5") {
      _to_host += before_settings;
      for (size_t i = 0; i < settings.size(); ++i) {
        _to_host += prefix + "S" + std::to_string(i) + ":" + settings[i].first + "=" +
          std::to_string(settings[i].second) + "\r\n";
      }
    } else if (command == "ATO") {
      command_mode = false;
    } else if (!command.empty()) {
      _to_host += "ERROR\r\n";
    }
  }

public:
  // Some of what the firmware lists, good for a radio socket
  std::vector<std::pair<std::string, uint64_t>> settings{
    { "FORMAT", 47 }, { "SERIAL_SPEED", 57 }, { "AIR_SPEED", 200 }, { "NETID", 25 }, { "TXPOWER", 20 },
    { "ECC", 0 }, { "MAVLINK", 0 }, { "OPPRESEND", 0 }, { "RTSCTS", 0 }, { "ENCRYPTION_LEVEL", 1 },
    { "AIR_FRAMELEN", 120 } };
  std::string prefix;           // In front of every setting, multipoint firmware puts the node there
  std::string before_settings;  // Data from the peer that was still on its way
  bool command_mode = false;
  bool connected = true;        // Not there at all otherwise
  int missed_escapes = 0;       // Ignores this many "+++"

  void set(const std::string& name, uint64_t value) {
    for (auto& setting : settings) {
      if (setting.first == name) {
        setting.second = value;
      }
    }
  }

  void remove(const std::string& name) {
    for (auto it = settings.begin(); it != settings.end(); ) {
      it = it->first == name ? settings.erase(it) : it + 1;
    }
  }

  // Time passes
  void update(int64_t now) {
    if (_escape_characters == 3 && now - _last_byte_time >= GUARD_TIME) {
      _escape_characters = 0;
      if (missed_escapes > 0) {
        --missed_escapes;
      } else if (connected) {
        command_mode = true;
        _to_host += "OK\r\n";
      }
    }
  }

  // Bytes from the computer
  void write(const uint8_t* data, size_t size, int64_t now) {
    if (!connected) {
      return;
    }
    update(now);
    for (size_t i = 0; i < size; ++i) {
      const auto character = static_cast<char>(data[i]);
      if (command_mode) {
        _to_host += character;  // Echo
        if (character == '\r') {
          run_command(std::exchange(_command, { }));
        } else if (character != '\n') {
          _command += character;
        }
      } else {
        _to_air += character;
        const bool escape = character == '+' && (_escape_characters != 0 || now - _last_byte_time >= GUARD_TIME);
        _escape_characters = escape && _escape_characters < 3 ? _escape_characters + 1 : 0;
      }
      _last_byte_time = now;
    }
  }

  // Bytes from the radio
  void receive(const std::string& bytes) {
    if (connected && !command_mode) {
      _to_host += bytes;
    }
  }

  std::string take_for_host(size_t limit = std::string::npos) {
    auto bytes = _to_host.substr(0, limit);
    _to_host.erase(0, bytes.size());
    return bytes;
  }

  std::string take_for_air() {
    return std::exchange(_to_air, { });
  }
};
