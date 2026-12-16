#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>
#include "scorpio_utils/expected.hpp"
#include "scorpio_utils/logger/logger.hpp"
#include "scorpio_utils/network/datagram_socket.hpp"
#include "scorpio_utils/network/orderer.hpp"
#include "scorpio_utils/network/udp.hpp"
#include "scorpio_utils/threading/atomic_shared_ptr.hpp"
#include "scorpio_utils/threading/channel.hpp"
#include "scorpio_utils/threading/eager_select.hpp"
#include "scorpio_utils/threading/signal.hpp"
#include "scorpio_utils/time_provider/lazy_time_provider.hpp"
#include "scorpio_utils/types.hpp"

// SCORPIO_UTILS_MOCK_TIME=1 is for tests only: it builds ScorpioUdp on a clock the test moves (MockTimeProvider) and
// exposes generate_packets(). The library and everything including this header need the same setting.
#if defined(SCORPIO_UTILS_MOCK_TIME) && SCORPIO_UTILS_MOCK_TIME == 1
#include "scorpio_utils/testing/mock_time_provider.hpp"
#endif

// The smallest packet size an application can choose. Control packets have to fit, they are never split.
#define SCU_UDP_MIN_PACKET_SIZE (64)
#ifndef SCU_UDP_QOS_DEPTH_SAFETY_BUFFER
#define SCU_UDP_QOS_DEPTH_SAFETY_BUFFER (4096)
#endif
#define SCU_UDP_UNRELIABLE_DATA_EXPIRY_NS (500'000'000)  // 500 milliseconds
#define SCU_UDP_HEARTBEAT_PERIOD (50'000'000)
#define SCU_UDP_TIMEOUT (5'000'000'000)
#define SCU_UDP_CREATE_RETRY_PERIOD (5'000'000'000)
// The ScorpioUdp threads poll every 10 us while there is traffic and back off up to this sleep while idle, so a
// packet arriving after an idle period waits up to this long per thread
#ifndef SCU_UDP_IDLE_MAX_SLEEP
#define SCU_UDP_IDLE_MAX_SLEEP (1'000'000)  // 1 millisecond
#endif
// Minimum time between retransmissions of the same packet. Without it a packet in
// flight longer than one heartbeat period would be resent on every heartbeat,
// amplifying congestion into a retransmission storm.
#ifndef SCU_UDP_RESEND_INTERVAL
#define SCU_UDP_RESEND_INTERVAL (3 * SCU_UDP_HEARTBEAT_PERIOD)
#endif
// Per-heartbeat cap on tail retransmissions (packets past the peer's highest
// reported sequence number). Recovery is front-first, so a small budget still
// converges while bounding the work done per heartbeat.
#ifndef SCU_UDP_TAIL_RESEND_BUDGET
#define SCU_UDP_TAIL_RESEND_BUDGET (64)
#endif
// Hard cap on the number of distinct stuck-resend seqs tracked at once (safety valve;
// in practice already bounded by the QoS depth window since send() panics before the
// outstanding un-acked window can grow past it).
#ifndef SCU_UDP_STUCK_RESEND_TRACK_LIMIT
#define SCU_UDP_STUCK_RESEND_TRACK_LIMIT (4096)
#endif
// How many accepted connections (per ScorpioUdp) and accepted streams (per connection) can wait for the application to
// take them. While the queue is full the peer gets no answer, its request is repeated every heartbeat and succeeds once
// there is room.
#ifndef SCU_UDP_ACCEPT_QUEUE_SIZE
#define SCU_UDP_ACCEPT_QUEUE_SIZE (1024)
#endif

namespace scorpio_utils::network {
struct UdpData {
  scorpio_utils::network::Ipv4 ip;
  Port port;
  std::vector<uint8_t> data;
};

using CodeType = uint8_t;
using SeqNumber = uint32_t;
using SeqNumberComplement = uint32_t;
using StreamNumber = uint16_t;
using FramesLeft = uint16_t;
using ConnectionId = uint64_t;
using StreamEpoch = uint8_t;

#if defined(SCORPIO_UTILS_MOCK_TIME) && SCORPIO_UTILS_MOCK_TIME == 1
using TimeProvider = scorpio_utils::testing::MockTimeProvider;
#else
using TimeProvider = time_provider::LazyTimeProvider;
#endif

struct MessageHeader {
  size_t data_offset;
  std::optional<StreamNumber> stream_number;
  std::optional<SeqNumber> seq_number;
  std::optional<FramesLeft> frames_left;
  uint8_t command;
  bool is_first;
};

struct Code {
  enum Values : CodeType {
    // COMMANDS
    PING,
    CONNECT,
    DISCONNECT,
    STATUS,
    ERROR,
    HEARTBEAT,
    CREATE_STREAM,
    CLOSE_STREAM,
    STREAM_DATA,

    // FLAGS
    FIRST = 0x40,
    NOT_LAST = 0x80,
  };

  enum class PingSubCommands : uint8_t {
    PING,
    PONG,
  };

  enum class ConnectSubCommands : uint8_t {
    CONNECT,
    ACCEPTED,
    REJECTED,
    ALREADY_CONNECTED,
  };

  enum class DisconnectSubCommands : uint8_t {
    DISCONNECT,
    ACCEPTED,
    REJECTED,
    ALREADY_DISCONNECTED,
  };

  enum class CreateStreamSubCommands : uint8_t {
    CREATE,
    ACCEPT,
    REJECT,
    REJECT_SIMILAR_EXISTED,
    ALREADY_EXISTS,
  };

  enum class CloseStreamSubCommands : uint8_t {
    CLOSE,
    CLOSED,
    ALREADY_CLOSED,
  };

  Values value;
  constexpr Code(Values v)  // NOLINT
  : value(v) { }
  constexpr Code(CodeType v)  // NOLINT
  : value(static_cast<Values>(v)) { }
  constexpr operator Values() const noexcept {
    return value;
  }
  #define BITWISE_OPERATION(op) \
  constexpr Code operator op(const Code& other) const noexcept { \
    return value op other.value; \
  } \
  constexpr Code operator op(const CodeType& other) const noexcept { \
    return value op other; \
  }
  BITWISE_OPERATION(&)
  BITWISE_OPERATION(|)
  BITWISE_OPERATION(^)
  #undef BITWISE_OPERATION
  constexpr Code operator~() const noexcept {
    return static_cast<Values>(~value);
  }
  constexpr bool is_not_last() const noexcept {
    return (value & NOT_LAST) != 0;
  }
  constexpr Code get_command() const noexcept {
    return static_cast<Values>(value & static_cast<CodeType>(0x0f));
  }
  constexpr bool is_command() const noexcept {
    return (value & static_cast<CodeType>(0x0f)) != 0;
  }
  constexpr bool is_flag() const noexcept {
    return (value & static_cast<CodeType>(0x0f)) == 0;
  }
  constexpr bool is_command_for_stream() const noexcept {
    auto v = get_command();
    return v == STREAM_DATA ||
           v == CLOSE_STREAM;
  }
  constexpr bool is_connectionless() const noexcept {
    auto v = get_command();
    return v == PING ||
           v == CONNECT ||
           v == DISCONNECT;
  }
  constexpr bool is_first() const noexcept {
    return (value & FIRST) != 0;
  }
};

class ScorpioUdp;
class ScorpioUdpConnection;
class ScorpioUdpStream;

/**
 * What an application can adapt to its link, see `ScorpioUdp::set_settings()`. The defaults suit a local network. A slow
 * link (e.g. a radio) needs longer times, heartbeats alone can fill it otherwise. The times are in nanoseconds and as
 * coarse as the clock of ScorpioUdp, which moves in steps of SCU_UDP_HEARTBEAT_PERIOD / 2. Nothing of this goes on the
 * wire, so the two sides may differ.
 */
struct ScorpioUdpSettings {
  /// Time between two heartbeats of a connection. They keep it alive and acknowledge what its reliable streams got,
  /// so this is also how long a lost packet goes unnoticed. CONNECT and CREATE_STREAM are repeated this often too.
  int64_t heartbeat_period = SCU_UDP_HEARTBEAT_PERIOD;
  /// Shortest time between two transmissions of the same packet. Has to be longer than a packet and its acknowledgement
  /// take (the heartbeat period of the peer included), or packets are sent again that were never lost.
  int64_t resend_interval = SCU_UDP_RESEND_INTERVAL;
  /// A connection that receives nothing for this long fails, and so does a reliable stream without acknowledgements, or
  /// one whose closing the peer does not answer. Should exceed several heartbeat periods of the peer.
  int64_t timeout = SCU_UDP_TIMEOUT;
  /// A stream the peer has not accepted within this time fails
  int64_t create_retry_period = SCU_UDP_CREATE_RETRY_PERIOD;
  /// The largest packet this side sends, in bytes, from SCU_UDP_MIN_PACKET_SIZE to SCU_UDP_MAX_PACKET_SIZE and at most
  /// what the socket can carry (`DatagramSocket::max_datagram_size()`). Larger messages are split into several packets.
  /// An unreliable message is lost when one of its packets is, so keep those within one packet on a link that loses
  /// many. Receiving always works up to SCU_UDP_MAX_PACKET_SIZE.
  size_t max_packet_size = SCU_UDP_MAX_PACKET_SIZE;
};

/// Why ScorpioUdpStream::send() did not send a message
enum class StreamSendError : uint8_t {
  /// The stream is not CREATED (nothing sent, no panic)
  INACTIVE,
  /// A reliable stream's send history has no room for the whole message until the peer acknowledges more packets.
  /// Nothing was sent, no sequence number was used and the stream is not panicked: retry later.
  BUFFER_FULL,
  /// The message needs more packets than the stream's send history holds (or than one message can be framed in):
  /// it can never be sent. Nothing was sent and the stream is not panicked.
  MESSAGE_TOO_LARGE,
  /// The packets could not be handed to the socket (connection or socket closed): the stream panicked
  SEND_FAILED,
};

/// What became of a packet a library thread handed to the queue of the sender thread (internal)
enum class SendQueueResult : uint8_t {
  QUEUED,
  QUEUE_FULL,
  CLOSED,
};

class ScorpioUdpStream : public std::enable_shared_from_this<ScorpioUdpStream> {
public:
  enum class State : uint8_t {
    NEW,
    CREATING,
    CREATED,
    CLOSING,
    CLOSED,
    REJECTED,
    ERROR,
  };

  struct StreamQoS {
    uint16_t depth;
    enum class Reliability : uint8_t {
      UNRELIABLE,
      UNRELIABLE_LATEST_ONLY,
      RELIABLE_UNORDERED,
      RELIABLE_ORDERED,
    } reliability;

    SCU_ALWAYS_INLINE constexpr bool operator==(const StreamQoS& other) const noexcept {
      return depth == other.depth && reliability == other.reliability;
    }
    SCU_ALWAYS_INLINE constexpr bool operator!=(const StreamQoS& other) const noexcept {
      return !(*this == other);
    }

    SCU_ALWAYS_INLINE constexpr size_t depth_value() const noexcept {
      return SCU_AS(size_t, depth == 0 && reliability > Reliability::UNRELIABLE_LATEST_ONLY ? 65536 : depth);
    }
    SCU_ALWAYS_INLINE constexpr bool is_reliable() const noexcept {
      return reliability > Reliability::UNRELIABLE_LATEST_ONLY;
    }
    SCU_ALWAYS_INLINE constexpr bool is_supported() const noexcept {
      return reliability != Reliability::UNRELIABLE_LATEST_ONLY && reliability != Reliability::RELIABLE_UNORDERED;
    }
    SCU_ALWAYS_INLINE constexpr bool is_ordered() const noexcept {
      return reliability == Reliability::RELIABLE_ORDERED;
    }
  };

private:
  friend class ScorpioUdpConnection;
  // Unbounded: memory follows the backlog and delivering never blocks the connection processing thread
  threading::Channel<std::vector<uint8_t>, 0> _receive;
  const StreamNumber _stream_number;
  const StreamEpoch _stream_epoch;
  const StreamQoS _stream_qos;
  // True when this stream was created in response to a peer CREATE (acceptor side).
  // The creator side is authoritative for the stream's incarnation (epoch), which
  // decides who yields when a CREATE with a different epoch arrives.
  const bool _created_by_peer;
  const int64_t _creation_time;
  std::mutex _sent_history_mutex;
  // Retransmission history entry. The sequence number is stored so a slot whose
  // seq was already allocated but not yet written (or that was recycled by ring
  // wrap-around) is never mistaken for the requested packet. The last send time
  // throttles retransmissions, see ScorpioUdpSettings::resend_interval.
  struct SentPacket {
    std::vector<uint8_t> data;
    size_t seq;
    int64_t last_send_time;
  };
  std::vector<std::optional<SentPacket>> _sent_history;
  // The connection, for everything this class does with it
  ScorpioUdpConnection* const _parent_raw{ nullptr };
  // Keeps the connection alive for the application. Empty while the stream waits in the queue of accepted streams: that
  // queue belongs to the connection, which would keep itself alive through it. Set by ScorpioUdpConnection::hand_out().
  std::shared_ptr<ScorpioUdpConnection> _parent;
  std::atomic<size_t> _sequence_number;
  std::atomic<size_t> _least_non_delivered_seq_number;
  std::atomic<State> _state;
  std::atomic<size_t> _creation_tries;
  // Set by activate_stream() under the connection's _streams_mask_write_mutex: only an activated stream holds its
  // bits in the connection's stream masks (a stream can be destroyed before it is ever activated)
  bool _activated;
  Orderer<std::pair<MessageHeader, std::vector<uint8_t>>> _orderer;
  threading::AtomicSharedPtr<logger::Logger> _logger;
  struct UnreliableData {
    int64_t receive_time;
    MessageHeader header;
    std::vector<uint8_t> data;
  };
  struct UnreliablePartialData {
    std::set<size_t, std::greater<>> first_frames;
    std::map<size_t, UnreliableData> received_frames;
  };
  std::variant<std::vector<uint8_t>, UnreliablePartialData> _partial_data;
  SeqNumberComplement _sequence_complement;
  SeqNumber _last_greatest_sequence_number;
  // Tracks, per seq, when it was first observed as an unrecoverable (out-of-history)
  // resend request that the peer is still making. Entries are erased once the peer's
  // ack cursor passes them (no longer requested). Bounded by SCU_UDP_STUCK_RESEND_TRACK_LIMIT
  // as a safety valve, though in practice it's already capped by the QoS depth window.
  std::map<size_t, int64_t> _stuck_resend_since;
  std::atomic<int64_t> _last_heartbeat_time;
  // When the CLOSING state was entered; a stream stuck in CLOSING for longer than
  // ScorpioUdpSettings::timeout is failed so it stops pinning its stream number forever.
  std::atomic<int64_t> _closing_since;
  // Drop/loss diagnostics: retransmissions of already-received data (reliable path:
  // Orderer TOO_OLD/ALREADY_PRESENT; unreliable path: duplicate fragment), heartbeat
  // resend requests for a seq that has fallen out of _sent_history, and unreliable
  // partial-data fragments discarded by remove_expired_unreliable_data().
  std::atomic<uint64_t> _duplicate_count;
  std::atomic<uint64_t> _out_of_history_drop_count;
  std::atomic<uint64_t> _expired_unreliable_fragment_count;
  // Distinct from is_panic()/state()==ERROR: this counts how many times panic()
  // actually committed (see panic()) and records when it last did, so a caller
  // doesn't need to already be watching the stream to notice a panic happened.
  std::atomic<uint64_t> _panic_count;
  std::atomic<int64_t> _last_panic_time;
  std::string _panic_message;
  std::mutex _panic_mutex;

  size_t get_packet_number(SeqNumber seq) noexcept;

  void send_create_packet();
  bool send_close_packet();
  ScorpioUdpStream(
    StreamNumber stream_number, StreamEpoch stream_epoch, StreamQoS stream_qos,
    bool created_by_peer, std::shared_ptr<ScorpioUdpConnection> parent);

  Expected<Success, StreamSendError> send(Code code, const std::vector<uint8_t>& data);
  void panic(std::string&& message);

  void connected();
  bool closed();
  void update();
  void handle_data_packet(const MessageHeader& header, UdpData&& data);
  bool append_heartbeat_data(std::vector<uint8_t>& heartbeat_data) const;
  void handle_heartbeat_data(const std::vector<uint8_t>& data, size_t& pos);
  void remove_expired_unreliable_data();
  void activate_stream();

public:
  SCU_ALWAYS_INLINE bool SCU_EAGER_SELECT_IS_READY() noexcept {
    return _receive.SCU_EAGER_SELECT_IS_READY();
  }

  SCU_ALWAYS_INLINE decltype(auto) SCU_EAGER_SELECT_GET_VALUE() noexcept {
    return _receive.SCU_EAGER_SELECT_GET_VALUE();
  }

  ~ScorpioUdpStream();

  Expected<Success, StreamSendError> send(const std::vector<uint8_t>& data);
  /// True when send() of a message of `bytes` bytes would return BUFFER_FULL right now. Lock-free; false for
  /// unreliable streams and for messages that are too large (send() rejects those with MESSAGE_TOO_LARGE)
  bool is_send_buffer_full(size_t bytes) const noexcept;
  template<bool Wait = false>
  SCU_ALWAYS_INLINE auto receive() {
    return _receive.receive<Wait>();
  }
  SCU_ALWAYS_INLINE auto available_receives() const noexcept {
    return _receive.available();
  }
  bool close();
  SCU_ALWAYS_INLINE constexpr auto stream_id() const noexcept {
    return _stream_number;
  }
  SCU_ALWAYS_INLINE bool is_alive() const noexcept {
    return _state.load(std::memory_order_relaxed) < State::CLOSED;
  }
  SCU_ALWAYS_INLINE auto state() const noexcept {
    return _state.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto qos() const noexcept {
    return _stream_qos;
  }
  SCU_ALWAYS_INLINE auto is_active() const noexcept {
    return _state.load(std::memory_order_relaxed) == State::CREATED;
  }
  SCU_ALWAYS_INLINE auto is_panic() const noexcept {
    return _state.load(std::memory_order_relaxed) == State::ERROR;
  }
  inline std::optional<std::string_view> panic_message() const {
    if (_state.load(std::memory_order_acquire) == State::ERROR) {
      return _panic_message;
    }
    return std::nullopt;
  }
  SCU_ALWAYS_INLINE auto duplicate_count() const noexcept {
    return _duplicate_count.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto out_of_history_drop_count() const noexcept {
    return _out_of_history_drop_count.load(std::memory_order_relaxed);
  }
  /// Sent packets kept for retransmission, i.e. not acknowledged by the peer yet (diagnostics, walks the history)
  size_t retained_packet_count();
  SCU_ALWAYS_INLINE auto expired_unreliable_fragment_count() const noexcept {
    return _expired_unreliable_fragment_count.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto reorder_count() const noexcept {
    return _orderer.get_reorder_count();
  }
  SCU_ALWAYS_INLINE auto panic_count() const noexcept {
    return _panic_count.load(std::memory_order_relaxed);
  }
  inline std::optional<int64_t> last_panic_time() const noexcept {
    return _panic_count.load(std::memory_order_relaxed) != 0 ?
           std::optional{ _last_panic_time.load(std::memory_order_relaxed) } :
           std::nullopt;
  }
  /// Works at any time. A thread that is logging finishes its message with the old logger, and may be the one that
  /// destroys it.
  SCU_ALWAYS_INLINE void set_logger(std::shared_ptr<logger::Logger> logger) noexcept {
    _logger.store(std::move(logger));
  }
  SCU_ALWAYS_INLINE auto get_logger() const noexcept {
    return _logger.load();
  }
  SCU_ALWAYS_INLINE auto get_connection() const noexcept {
    return _parent;
  }
};

class ScorpioUdpConnection : public std::enable_shared_from_this<ScorpioUdpConnection> {
public:
  enum class State : uint8_t {
    NEW,
    CONNECTING,
    CONNECTED,
    CLOSED,
    REJECTED,
    ERROR,
  };

private:
  friend class ScorpioUdp;
  friend class ScorpioUdpStream;
  const Ipv4 _remote_ip;
  const Port _remote_port;
  const ConnectionId _connection_id;
  // True when this side initiated the connection via ScorpioUdp::connect().
  // Used as a deterministic tie-break when both peers create the same stream
  // number concurrently: the dialer's stream wins on both sides.
  const bool _is_dialer;
  std::atomic<size_t> _sequence_number;
  std::atomic<bool> _panic;
  std::atomic<State> _state;
  // The ScorpioUdp, for everything this class does with it
  ScorpioUdp* const _parent_raw{ nullptr };
  // Keeps the ScorpioUdp alive for the application. Empty while the connection waits in the queue of accepted
  // connections: that queue belongs to the ScorpioUdp, which would keep itself alive through it. Set by
  // ScorpioUdp::hand_out(). Until then ~ScorpioUdp ends the thread of this connection before it is gone itself.
  std::shared_ptr<ScorpioUdp> _parent;
  std::string _panic_message;
  std::atomic<bool> _auto_accept_stream;
  std::atomic<bool> _stop;
  std::shared_ptr<TimeProvider> _time_provider;
  std::atomic<int64_t> _last_received_packet_time;
  std::atomic<size_t> _received_packet_count;
  std::atomic<int64_t> _last_received_heartbeat_time;
  std::atomic<uint64_t> _received_heartbeat_count;
  std::atomic<uint64_t> _send_heartbeat_count;
  std::atomic<uint64_t> _send_partial_heartbeat_count;
  std::mutex _panic_mutex;
  threading::Signal _start_signal;
  threading::AtomicSharedPtr<logger::Logger> _logger;
  std::atomic<uint64_t> _retransmission_count;
  std::atomic<uint64_t> _received_bytes;
  std::atomic<uint64_t> _send_bytes;
  // Distinct from is_panic(): counts how many times panic()/panic_soft() actually
  // committed (see their definitions) and records when it last happened.
  std::atomic<uint64_t> _panic_count;
  std::atomic<int64_t> _last_panic_time;

  uint16_t _next_stream_to_heartbeat;
  std::mutex _close_mutex;
  // Unbounded: memory follows the backlog and the receiving thread never blocks on a busy connection
  threading::Channel<std::pair<MessageHeader, UdpData>, 0> _incoming_packets;
  // Streams create_stream() made that the processing thread has to announce to the peer. Weak: the streams belong to
  // the application, one it dropped meanwhile is not created at all. Unbounded: without an answer from the peer
  // nothing empties the queue, and create_stream() must not block on it.
  threading::Channel<std::weak_ptr<ScorpioUdpStream>, 0> _awaiting_streams;
  // Held to add to _awaiting_streams and to empty and close it (fail_awaiting_streams()), not to take from it
  std::mutex _awaiting_streams_mutex;
  constexpr static size_t max_streams_count = std::numeric_limits<StreamNumber>::max() + 1;
  // The fact that there is a second level of stream mask makes stream removal impossible
  // to do without mutual exclusivity
  std::mutex _streams_mask_write_mutex;
  std::array<std::atomic<bool>, max_streams_count> _stream_exists;
  std::array<std::atomic<uint64_t>, max_streams_count / (64 * 64)> _streams_mask_level_2;
  std::array<std::atomic<uint64_t>, max_streams_count / 64> _streams_mask;
  // _streams (the weak_ptr objects themselves) must only be touched by the
  // connection processing thread, or after that thread has been joined
  // (close()/teardown). Stream destructors must NOT write into it - concurrent
  // weak_ptr::reset() vs lock() is a data race.
  std::array<std::weak_ptr<ScorpioUdpStream>, max_streams_count> _streams;
  // Written by app threads (create_stream) and the connection thread
  // (CREATE handler), read by the heartbeat handler - hence atomic.
  std::array<std::atomic<StreamEpoch>, max_streams_count> _streams_epoch;
  // Accepted streams nobody took yet. Declared after everything a stream uses of its connection when it is destroyed
  // (the masks, _stream_exists), because the ones still in here are destroyed together with the connection.
  threading::Channel<std::shared_ptr<ScorpioUdpStream>, SCU_UDP_ACCEPT_QUEUE_SIZE> _new_streams;
  std::thread _processing_thread;
  // Of the ScorpioUdp, for this class and its streams
  const ScorpioUdpSettings& settings() const noexcept;
  bool connected();
  std::shared_ptr<ScorpioUdpStream> get_stream(StreamNumber);
  void handle_new_packet(const MessageHeader& header, UdpData&& data);
  void pull_awaiting_streams(std::shared_ptr<scorpio_utils::network::ScorpioUdpStream> stream);
  void create_stream_packet_handler(const MessageHeader& header, UdpData&& data);
  void close_stream_packet_handler(const MessageHeader& header, UdpData&& data);
  void heartbeat_packet_handler(const MessageHeader& header, UdpData&& data);
  void disconnect_packet_handler(const MessageHeader& header, UdpData&& data);
  void process_packets(std::pair<scorpio_utils::network::MessageHeader, scorpio_utils::network::UdpData> packet);
  void send_heartbeat();
  void processing_thread();
  void panic_streams();
  // Fails the streams that wait for their creation and makes create_stream() return null from now on. Every way a
  // connection ends has to call it: nobody reads the queue afterwards, so a stream in it would stay NEW forever.
  void fail_awaiting_streams(const std::string& reason);

  ScorpioUdpConnection(
    Ipv4 remote_ip, Port remote_port, ConnectionId connection_id, bool is_dialer,
    std::shared_ptr<ScorpioUdp> parent);
  void panic(std::string&& message);
  void panic_soft(std::string&& message);
  auto generate_packets(
    Code code, const std::vector<uint8_t>& data, std::optional<StreamNumber> stream_number = std::nullopt,
    std::optional<std::reference_wrapper<std::atomic<size_t>>> sequence_number = std::nullopt,
    std::optional<StreamEpoch> stream_epoch = std::nullopt);
  bool send(
    Code code, const std::vector<uint8_t>& data, std::optional<StreamNumber> stream_number = std::nullopt,
    std::optional<std::reference_wrapper<std::atomic<size_t>>> sequence_number = std::nullopt);
  bool send(std::vector<uint8_t>&& packet);
  // ScorpioUdp::send_unless_stuck() to the peer of this connection
  SendQueueResult send_unless_stuck(std::vector<uint8_t>&& packet);
  void send_or_panic(
    Code code, const std::vector<uint8_t>& data,
    std::string&& message = "Failed to send message in send");

  bool close(bool send_disconnect_packet);

  // Makes a stream from _new_streams the application's: from now on it keeps this connection alive
  SCU_ALWAYS_INLINE std::shared_ptr<ScorpioUdpStream> hand_out(std::shared_ptr<ScorpioUdpStream> stream) {
    stream->_parent = shared_from_this();
    return stream;
  }

public:
  /// Throws ClosedChannelException once the connection is closed, like get_accepted_stream()
  SCU_ALWAYS_INLINE bool SCU_EAGER_SELECT_IS_READY() {
    return _new_streams.SCU_EAGER_SELECT_IS_READY();
  }

  SCU_ALWAYS_INLINE std::shared_ptr<ScorpioUdpStream> SCU_EAGER_SELECT_GET_VALUE() noexcept {
    return hand_out(_new_streams.SCU_EAGER_SELECT_GET_VALUE());
  }

  SCU_ALWAYS_INLINE ~ScorpioUdpConnection() {
    if (!close()) {
      _close_mutex.lock();
    }
  }

  SCU_ALWAYS_INLINE bool close() {
    return close(true);
  }

  /// Returns null when the stream number is taken or the connection is dead (closed, rejected or panicked). A
  /// connection that is just ending can still give a stream, which then fails (ERROR) instead of getting created.
  [[nodiscard]] std::shared_ptr<ScorpioUdpStream> create_stream(
    StreamNumber stream_id,
    ScorpioUdpStream::StreamQoS qos);

  /// The next stream the peer created. A stream that is never taken is closed together with this connection.
  template<bool Wait = false>
  SCU_ALWAYS_INLINE auto get_accepted_stream() {
    auto stream = _new_streams.receive<Wait>();
    if constexpr (Wait) {
      return hand_out(std::move(stream));
    } else {
      if (stream) {
        stream = hand_out(std::move(*stream));
      }
      return stream;
    }
  }
  SCU_ALWAYS_INLINE auto available_accepted_streams() const noexcept {
    return _new_streams.available();
  }
  SCU_ALWAYS_INLINE auto available_incoming_packets() const noexcept {
    return _incoming_packets.available();
  }
  SCU_ALWAYS_INLINE auto is_auto_accept_stream() const noexcept {
    return _auto_accept_stream.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto set_auto_accept_stream(bool auto_accept) noexcept {
    return _auto_accept_stream.exchange(auto_accept, std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto is_panic() const noexcept {
    return _panic.load(std::memory_order_relaxed);
  }
  inline std::optional<std::string_view> panic_message() const {
    if (_panic.load(std::memory_order_acquire)) {
      return _panic_message;
    }
    return std::nullopt;
  }
  SCU_ALWAYS_INLINE auto remote_ip() const noexcept {
    return _remote_ip;
  }
  SCU_ALWAYS_INLINE auto remote_port() const noexcept {
    return _remote_port;
  }
  SCU_ALWAYS_INLINE auto state() const noexcept {
    return _state.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto is_alive() const noexcept {
    return _state.load(std::memory_order_relaxed) <= State::CONNECTED;
  }
  SCU_ALWAYS_INLINE auto last_received_packet_time() const noexcept {
    return _received_packet_count.load(std::memory_order_relaxed) != 0 ?
           std::optional{ _last_received_packet_time.load(std::memory_order_relaxed) } :
           std::nullopt;
  }
  SCU_ALWAYS_INLINE auto received_packet_count() const noexcept {
    return _received_packet_count.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto last_heartbeat_time() const noexcept {
    return _received_heartbeat_count.load(std::memory_order_relaxed) != 0 ?
           std::optional{ _last_received_heartbeat_time.load(std::memory_order_relaxed) } :
           std::nullopt;
  }
  SCU_ALWAYS_INLINE auto received_heartbeat_count() const noexcept {
    return _received_heartbeat_count.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto send_partial_heartbeat_count() const noexcept {
    return _send_partial_heartbeat_count.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto send_heartbeat_count() const noexcept {
    return _send_heartbeat_count.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto retransmission_count() const noexcept {
    return _retransmission_count.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto received_bytes() const noexcept {
    return _received_bytes.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto send_bytes() const noexcept {
    return _send_bytes.load(std::memory_order_relaxed);
  }
  SCU_ALWAYS_INLINE auto panic_count() const noexcept {
    return _panic_count.load(std::memory_order_relaxed);
  }
  inline std::optional<int64_t> last_panic_time() const noexcept {
    return _panic_count.load(std::memory_order_relaxed) != 0 ?
           std::optional{ _last_panic_time.load(std::memory_order_relaxed) } :
           std::nullopt;
  }
  /// Works at any time. A thread that is logging finishes its message with the old logger, and may be the one that
  /// destroys it.
  SCU_ALWAYS_INLINE void set_logger(std::shared_ptr<logger::Logger> logger) noexcept {
    _logger.store(std::move(logger));
  }
  SCU_ALWAYS_INLINE auto get_logger() const noexcept {
    return _logger.load();
  }
  SCU_ALWAYS_INLINE auto get_socket() const noexcept {
    return _parent;
  }
  SCU_ALWAYS_INLINE auto connection_id() const noexcept {
    return _connection_id;
  }
  SCU_ALWAYS_INLINE auto is_stream_slot_occupied(StreamNumber stream_number) const noexcept {
    return _stream_exists[stream_number].load(std::memory_order_relaxed);
  }
};

class ScorpioUdp : public std::enable_shared_from_this<ScorpioUdp> {
  friend class ScorpioUdpConnection;
  std::shared_ptr<TimeProvider> _time_provider;
  const std::shared_ptr<DatagramSocket> _socket;
  std::mutex _random_engine_mutex;
  std::mt19937_64 _random_engine;
  std::atomic<size_t> _mock_sequence_number;
  std::atomic<uint64_t> _received_bytes;
  std::atomic<uint64_t> _send_bytes;
  std::atomic<bool> _auto_accept;
  std::atomic<bool> _auto_accept_streams;
  std::atomic<bool> _stop;
  threading::Signal _start_signal;
  threading::AtomicSharedPtr<logger::Logger> _logger;

  std::string _panic_message;
  std::atomic<bool> _panic;
  // Distinct from is_panic(): counts how many times panic() actually committed
  // (see its definition) and records when it last happened.
  std::atomic<uint64_t> _panic_count;
  std::atomic<int64_t> _last_panic_time;
  std::unordered_map<std::pair<Ipv4, Port>, std::weak_ptr<ScorpioUdpConnection>> _connections;
  // Rate limiter for "you are not connected" (DISCONNECT/ALREADY_DISCONNECTED)
  // replies to heartbeats from peers we have no connection for. Only ever touched
  // by the socket processing thread.
  std::unordered_map<std::pair<Ipv4, Port>, int64_t> _unknown_connection_reply_times;
  std::mutex _panic_mutex;
  std::unique_ptr<threading::Channel<std::shared_ptr<ScorpioUdpConnection>,
    SCU_UDP_ACCEPT_QUEUE_SIZE>> _new_connections;
  threading::Channel<UdpData, 1024 * 16> _sender_channel;
  // Control packets (everything except STREAM_DATA) bypass the bulk-data queue and
  // are always drained first by the sender thread. Under saturation this keeps
  // heartbeats and handshakes flowing, so connections do not falsely time out just
  // because application data flooded the socket.
  threading::Channel<UdpData, 1024 * 16> _control_sender_channel;
  threading::Channel<UdpData, 1024 * 16> _receiver_channel;
  threading::Channel<std::weak_ptr<ScorpioUdpConnection>> _awaiting_connections_channel;
  std::atomic<bool> _started{ false };
  // Does not change after start(), so every thread may read it. Initialized here and not by the constructors, because
  // the tests of scorpio_bridge define those themselves.
  ScorpioUdpSettings _settings;
  // Filled by start(), joined by the destructor and by nothing else: a thread that waits for the others can deadlock
  std::vector<std::thread> _threads;
  // Set by the destructor: the sender thread ends once its control queue is empty, and reports that it has ended
  std::atomic<bool> _finish_sending{ false };
  std::atomic<bool> _sending_finished{ false };
  // Waits, not for long, until the control packets queued so far are sent. stop() drops what is still in the queues,
  // and without the DISCONNECT of a connection closed just before, its peer waits for the timeout. For the destructor.
  void send_last_packets();
  // Puts this object into the panic state and stops it. Any thread may call it.
  void fail(std::string&& message);
  // Queues a packet for the sender thread without waiting for room. When the queue is full, `packet` is left as it was.
  SendQueueResult try_send(Ipv4 remote_ip, Port remote_port, std::vector<uint8_t>& packet);
  // Like try_send(), but waits for room as long as the link takes packets. The library threads must not wait longer:
  // they hold references, so waiting for a stuck link would keep everything alive after the application dropped it.
  SendQueueResult send_unless_stuck(Ipv4 remote_ip, Port remote_port, std::vector<uint8_t>&& packet);
  // fail(), then ends the calling thread with an exception. Only for the threads above, nobody else catches it.
  void panic(std::string&& message);
  bool send(
    std::optional<StreamNumber> stream_number,
    std::atomic<size_t>& sequence_number,
    Code code,
    Ipv4 remote_ip,
    Port remote_port,
    const std::vector<uint8_t>& data);
  // Stream data waits for room in the queue, which slows down an application that sends more than the link takes.
  // Control packets never wait: one that finds its queue full is lost, like a datagram on the way.
  // Returns false when this ScorpioUdp is stopped.
  bool send(
    Ipv4 remote_ip,
    Port remote_port,
    std::vector<uint8_t>&& packet
  );
  void send_or_panic(
    std::optional<StreamNumber> stream_number,
    std::atomic<size_t>& sequence_number,
    Code code,
    Ipv4 remote_ip,
    Port remote_port,
    const std::vector<uint8_t>& data,
    std::string&& panic_message = "Failed to send UDP packet");

  explicit ScorpioUdp(std::shared_ptr<logger::Logger> logger);
  ScorpioUdp(std::shared_ptr<DatagramSocket> socket, std::shared_ptr<logger::Logger> logger);

  void sender_thread();
  void receiver_thread();

  void processing_thread();
  void process_packet(UdpData udp_data);
  void handle_ping_packet(const MessageHeader& header, const UdpData& data);
  void handle_connect_packet(const MessageHeader& header, const UdpData& data);
  void handle_disconnect_packet(const MessageHeader& header, const UdpData& data);
  void reply_unknown_connection_heartbeat(const MessageHeader& header, const UdpData& data);
  void pull_awaiting_connections(std::weak_ptr<ScorpioUdpConnection> connection_weak);
  std::shared_ptr<ScorpioUdpConnection> get_connection(Ipv4 remote_ip, Port remote_port);

  // Makes a connection from _new_connections the application's: from now on it keeps this object alive
  SCU_ALWAYS_INLINE std::shared_ptr<ScorpioUdpConnection> hand_out(std::shared_ptr<ScorpioUdpConnection> connection) {
    connection->_parent = shared_from_this();
    return connection;
  }

  [[nodiscard]] SCU_ALWAYS_INLINE auto get_random_number() {
    std::lock_guard lock(_random_engine_mutex);
    return _random_engine();
  }

public:
  static std::shared_ptr<TimeProvider> get_time_provider();

  SCU_ALWAYS_INLINE bool SCU_EAGER_SELECT_IS_READY() noexcept {
    return _new_connections && _new_connections->SCU_EAGER_SELECT_IS_READY();
  }

  SCU_ALWAYS_INLINE std::shared_ptr<ScorpioUdpConnection> SCU_EAGER_SELECT_GET_VALUE() noexcept {
    return hand_out(_new_connections->SCU_EAGER_SELECT_GET_VALUE());
  }

  SCU_ALWAYS_INLINE auto available_new_connections() const noexcept {
    return _new_connections ? _new_connections->available() : 0;
  }

  SCU_ALWAYS_INLINE auto available_incoming_packets() const noexcept {
    return _receiver_channel.available();
  }

  SCU_ALWAYS_INLINE auto available_outgoing_packets() const noexcept {
    return _sender_channel.available();
  }

  /// A ScorpioUdp over a UdpSocket
  [[nodiscard]] static std::shared_ptr<ScorpioUdp> create(std::shared_ptr<logger::Logger> logger = nullptr);
  /**
   * A ScorpioUdp over any DatagramSocket (another kind of link, a test double).
   * \param socket Not null and used by nothing else. ScorpioUdp opens, binds and closes it, and keeps it alive until
   * its threads have ended, which can be a moment after the last ScorpioUdp pointer is gone.
   */
  [[nodiscard]] static std::shared_ptr<ScorpioUdp> create(
    std::shared_ptr<DatagramSocket> socket,
    std::shared_ptr<logger::Logger> logger = nullptr);
  ~ScorpioUdp();

  /**
   * Adapts this side to its link. Call it before `start()` and on the same thread.
   * \return An error that says which value cannot work, or that it is too late. The settings stay as they were then.
   */
  Expected<Success, std::string> set_settings(const ScorpioUdpSettings& settings);

  /**
   * Opens the socket and starts the threads. Works once: a panic (`is_panic()`) is final, create a new ScorpioUdp then.
   * \return false when it was started before, or when the socket could not be opened. The latter is a panic too:
   * `panic_message()` has the reason.
   */
  bool start();
  Expected<Success, std::string> listen(Ipv4, Port port);

private:
  // Tells the threads to end and wakes them, without waiting for them, so any thread may call it.
  // It is final, because closed channels cannot be reopened. That is why it is not public.
  // Returns false when already stopped or not started.
  bool stop();

public:
  [[nodiscard]] std::shared_ptr<ScorpioUdpConnection> connect(Ipv4 ip, Port port);

  SCU_ALWAYS_INLINE auto is_running() const noexcept {
    return _stop.load(std::memory_order_relaxed) == false;
  }

  SCU_ALWAYS_INLINE auto received_bytes() const noexcept {
    return _received_bytes.load(std::memory_order_relaxed);
  }

  SCU_ALWAYS_INLINE auto send_bytes() const noexcept {
    return _send_bytes.load(std::memory_order_relaxed);
  }

  SCU_ALWAYS_INLINE auto is_auto_accept() const noexcept {
    return _auto_accept.load(std::memory_order_relaxed);
  }

  SCU_ALWAYS_INLINE auto set_auto_accept(bool auto_accept) noexcept {
    return _auto_accept.exchange(auto_accept, std::memory_order_relaxed);
  }

  SCU_ALWAYS_INLINE auto is_auto_accept_streams() const noexcept {
    return _auto_accept_streams.load(std::memory_order_relaxed);
  }

  /**
   * Sets the initial `set_auto_accept_stream()` value of the connections created from now on (accepted and dialed).
   * Setting it on a connection after it is handed out leaves a window in which the peer, already connected,
   * gets its CREATE_STREAM rejected.
   */
  SCU_ALWAYS_INLINE auto set_auto_accept_streams(bool auto_accept) noexcept {
    return _auto_accept_streams.exchange(auto_accept, std::memory_order_relaxed);
  }

  /// The next connection a peer opened. A connection that is never taken is closed together with this ScorpioUdp.
  template<bool Wait = false>
  SCU_ALWAYS_INLINE auto get_accepted_connection() {
    auto connection = _new_connections ? _new_connections->receive<Wait>() : std::nullopt;
    if (connection) {
      connection = hand_out(std::move(*connection));
    }
    return connection;
  }

  SCU_ALWAYS_INLINE auto is_panic() const noexcept {
    return _panic.load(std::memory_order_relaxed);
  }

  inline std::optional<std::string_view> panic_message() const {
    if (_panic.load(std::memory_order_acquire)) {
      return _panic_message;
    }
    return std::nullopt;
  }

  SCU_ALWAYS_INLINE auto panic_count() const noexcept {
    return _panic_count.load(std::memory_order_relaxed);
  }

  inline std::optional<int64_t> last_panic_time() const noexcept {
    return _panic_count.load(std::memory_order_relaxed) != 0 ?
           std::optional{ _last_panic_time.load(std::memory_order_relaxed) } :
           std::nullopt;
  }

  /// Works at any time. A thread that is logging finishes its message with the old logger, and may be the one that
  /// destroys it.
  SCU_ALWAYS_INLINE void set_logger(std::shared_ptr<logger::Logger> logger) noexcept {
    _logger.store(std::move(logger));
  }
  SCU_ALWAYS_INLINE auto get_logger() const noexcept {
    return _logger.load();
  }
};
}  // namespace scorpio_utils::network

#if defined(SCORPIO_UTILS_MOCK_TIME) && SCORPIO_UTILS_MOCK_TIME == 1
std::optional<std::pair<size_t, std::vector<std::vector<uint8_t>>>> generate_packets(
  std::optional<scorpio_utils::network::StreamNumber> stream_number,
  std::atomic<size_t>& sequence_number,
  scorpio_utils::network::Code code,
  const std::vector<uint8_t>& data,
  std::optional<scorpio_utils::network::StreamEpoch> stream_epoch = std::nullopt,
  size_t max_packet_size = SCU_UDP_MAX_PACKET_SIZE);
#endif
