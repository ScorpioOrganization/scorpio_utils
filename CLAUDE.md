# CLAUDE.md

Do not edit implementations unless explicitly asked for - by implementation I don't mean tests, those may be freely edited. If you find an issue report it instead of fixing by yourself.

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

`scorpio_utils` is a ROS2 (humble/jazzy) C++17 utility library built with `ament_cmake`. It is a header-heavy collection of independent libraries (networking, threading primitives, geometry, GPS conversion, time handling, ROS helpers, testing aids) that other packages in the workspace depend on. Most of the public API lives in [include/scorpio_utils/](include/scorpio_utils/); the `src/` tree only holds out-of-line implementations.

Treat the package as a library — there are no executables, only shared libraries listed in `LIBRARY_LIST` in [CMakeLists.txt](CMakeLists.txt).

## Build, test, lint

Builds expect to live in a colcon workspace rooted at `/home/igor/ros2_ws` (one level up from `src/core/scorpio_utils`). Run all colcon commands from the workspace root, not from this package.

```bash
# Build (from workspace root)
colcon build --packages-select scorpio_utils

# Run all tests
colcon test --packages-select scorpio_utils --return-code-on-test-failure
colcon test-result --verbose

# Run a single test binary directly after build
./build/scorpio_utils/<test_name>           # e.g. ./build/scorpio_utils/test_channel
./build/scorpio_utils/<test_name> --gtest_filter='Suite.Case'
```

Compiler flags are strict: `-std=c++17 -Wall -Wextra -Wpedantic -pedantic-errors -Wdeprecated -Wc++17-compat -Wconversion -Wsign-conversion -Wpessimizing-move -Werror`. Any new warning fails the build — fix the root cause instead of suppressing.

Every test is built with AddressSanitizer and UndefinedBehaviorSanitizer (`-fsanitize=address,undefined -fno-sanitize-recover=all`, the `scu_sanitize` / `scu_sanitize_test` functions in [CMakeLists.txt](CMakeLists.txt)), and so is what it tests: `network_mock_time` and `<library>_sanitized`, a copy of every installed library built from the same sources. A sanitizer report fails the test (UBSan aborts instead of printing and going on). The installed libraries are not instrumented, since a process loading an ASan library needs the ASan runtime first. UBSan also changes what GCC can prove about value ranges, so it can raise `-Wconversion` errors a plain build does not (cast explicitly); `-Wmaybe-uninitialized` is off in sanitized GCC builds, whose false positives GCC documents. The ScorpioUdp test programs with real or mock sockets register `WaitForScorpioUdpThreads` ([test/network/scorpio_udp_threads.hpp](test/network/scorpio_udp_threads.hpp)): at exit they wait for every `sudp_*` thread to end, because ScorpioUdp winds down in the background and threads still running at `exit()` use destroyed globals; threads still there after `3 * SCU_UDP_TIMEOUT` fail the program as a leaked ScorpioUdp.

ASan does not see data races. `-DSCU_SANITIZER=thread` builds the same tests with ThreadSanitizer instead (the default is `address`), which needs its own build directory. The `thread_sanitizer` job of the CI runs them, on humble only. A race report fails the test also when all its assertions pass.

```bash
colcon build --build-base build_tsan --install-base install_tsan --packages-select scorpio_utils --cmake-args -DSCU_SANITIZER=thread
# setarch: the runtime of GCC 11 cannot start ("unexpected memory mapping") with the address randomization of new
# kernels. In Docker it needs --security-opt seccomp=unconfined.
setarch -R colcon test --build-base build_tsan --install-base install_tsan --packages-select scorpio_utils
```

That build leaves out some tests, the list with the reasons is in [CMakeLists.txt](CMakeLists.txt): `test_thread_pool`, `test_and_then` and `test_wait_group` because of known bugs in `ThreadPool` and `WaitGroup` that are still open (put each back when its bug is fixed), and `test_ros_variable` because FastDDS and spdlog are not instrumented. ThreadSanitizer only sees code the tests run, and it does not understand `std::atomic_thread_fence`. A test for a race has to make the threads really overlap: watch it fail without the fix. Timing differs a lot from a normal run, so tests wait for a state and not for a time.

Linting (mirrors `.github/workflows/ci-core.yml`; CI gates merges to `master`):

```bash
# C++ style — cpplint config in CPPLINT.cfg (line length 120, copyright check disabled)
find . \( -name "*.cpp" -o -name "*.hpp" \) | xargs ament_cpplint

# C++ formatting — uncrustify against the in-repo config
find . \( -name "*.cpp" -o -name "*.hpp" \) | xargs ament_uncrustify -c uncrustify.cfg

# Other linters CI runs
find . -name CMakeLists.txt | xargs ament_lint_cmake
find . -name "*.xml"        | xargs ament_xmllint
```

VSCode is configured to format C++ on save with the `zachflower.uncrustify` extension using the repo's `uncrustify.cfg`.

## Architecture

### Naming, macros, headers

- All public symbols live in `namespace scorpio_utils` (sub-namespaces by module: `::network`, `::threading`, `::geometry`, `::ros`, `::time_provider`, `::time_utils`, `::testing`, `::logger`, `::gps`, `::literals`).
- [scorpio_utils/prelude.hpp](include/scorpio_utils/prelude.hpp) is the catch-all "bring everything common" header; including it also pulls in size literals (`_K`, `_KB`, `_M`, etc.) and aliases the namespace as `scu`.
- Every macro is prefixed `SCU_`. Common ones:
  - [decorators.hpp](include/scorpio_utils/decorators.hpp): `SCU_ALWAYS_INLINE`, `SCU_LIKELY` / `SCU_UNLIKELY`, `SCU_HOT`, `SCU_COLD`, `SCU_UNREACHABLE`, `SCU_NORETURN`, `SCU_PURE`, `SCU_CONST_FUNC`, `SCU_UNCOPYBLE`, `SCU_UNMOVABLE`, `SCU_AS(T, x)`, `SCU_UNIQUE_NAME`.
  - [assert.hpp](include/scorpio_utils/assert.hpp): `SCU_ASSERT(cond, msg)`, `SCU_DO_AND_ASSERT`, `SCU_UNIMPLEMENTED()`. Asserts call `std::terminate()`; can be compiled out with `-DSCU_NO_ASSERT`.
  - [logger/logger.hpp](include/scorpio_utils/logger/logger.hpp): `SCU_LOG_{FATAL,ERROR,WARNING,INFO,DEBUG,TRACE}(loggerPtr, fmt, args...)`. Compile-time gated by `SCU_LOG_LEVEL` (default 3 = INFO; the `network` library is built with `SCU_LOG_LEVEL=5`). All formatting goes through `fmt::format`; enums are pretty-printed via `magic_enum`.
- Error handling uses the custom [`Expected<T, E>`](include/scorpio_utils/expected.hpp) (variant-based) and `Unexpected<E>`. There is no `std::expected` dependency — do not reach for the standard one.
- `Success` and `Empty` (in [types.hpp](include/scorpio_utils/types.hpp)) are the sentinel value types for `Expected<Success, std::string>`-style returns; `Impossible` is the uninhabited "this branch cannot happen" type.

### The socket ScorpioUdp runs on

`ScorpioUdp` sends and receives its packets through [`DatagramSocket`](include/scorpio_utils/network/datagram_socket.hpp), an abstract class. `ScorpioUdp::create(logger)` runs over a `UdpSocket` ([udp.hpp](include/scorpio_utils/network/udp.hpp)), `ScorpioUdp::create(socket, logger)` over whatever is passed in. To run it over another link (a radio), implement `DatagramSocket`: the comments in its header are the contract (threads, when `receive()` may return, which errors are fatal, how a link without IP addresses uses `Ipv4`/`Port`). A socket never splits or joins datagrams. It reports the largest one it can carry (`max_datagram_size()`), the application chooses `ScorpioUdpSettings::max_packet_size`, ScorpioUdp splits messages into packets of that size and fails when the socket cannot carry them.

`RadioSocket` ([radio_socket.hpp](include/scorpio_utils/network/radio_socket.hpp)) does this for RFD868x / RFD900x modems: framing ([serial_framing.hpp](include/scorpio_utils/network/serial_framing.hpp)), rate limit and the check of the modem's settings. `UartRadioSocket` and `EthernetRadioSocket` only read and write the bytes. [RADIO_LINK.md](RADIO_LINK.md) has the settings of the modem, the converter and ScorpioUdp.

The threads of a ScorpioUdp use its socket while another one closes it. `UdpSocket` therefore shares its descriptor: `close()` only wakes the others, and the last one that uses the descriptor releases it. Its number must never be freed earlier, the system gives it to the next file or socket. `set_logger()` can replace a logger while the threads use it, so loggers of ScorpioUdp are `AtomicSharedPtr`s and `SCU_LOG` reads them once per message.

The tests plug in their own sockets the same way, all in [test/network/](test/network/):

| Socket | Used by | What it does |
|---|---|---|
| `UdpSocket` | `test_udp`, `test_scorpio_udp` | Real loopback UDP |
| `MemorySocket` | `test_scorpio_udp_injection`, `test_scorpio_udp_accept_queue` | Two sockets joined in memory, can lose packets, carry only small ones or fail |
| `SimulatedSocket` | `test_udp`, `test_scorpio_udp_mock` | In-process network with addresses and 10-100 ms of random delay (so reordering), no loss |
| `GmockSocket` | `test_scorpio_udp_gmock` | gmock expectations; compiled with `-std=gnu++17` because gmock needs it |
| `ScriptedSocket` | `test_scorpio_udp_framework` | Send and receive queues, so tests script the traffic packet by packet |

The radio sockets themselves are tested against a simulated modem (`FakeModem` in `fake_modem.hpp`), on a pseudo terminal or behind a simulated converter (`modem_thread.hpp`). `test_radio_link` runs ScorpioUdp from end to end over both.

The clock is still chosen at compile time. `SCORPIO_UTILS_MOCK_TIME=1` swaps the production `LazyTimeProvider` for `MockTimeProvider` in [scorpio_udp.hpp](include/scorpio_utils/network/scorpio_udp.hpp) and exposes `generate_packets()`, so time-dependent logic (heartbeats, timeouts, retries) is driven by test code. The test library `network_mock_time` is built that way for the gmock, framework and accept queue tests; the other tests link the production sources (`network_sanitized`). When editing ScorpioUdp code, make sure both builds compile and pass.

Compile-time tunables that govern ScorpioUDP behavior (override via `target_compile_definitions` if needed):

```
SCU_UDP_MAX_PACKET_SIZE              = 512
SCU_UDP_QOS_DEPTH_SAFETY_BUFFER      = 4096
SCU_UDP_UNRELIABLE_DATA_EXPIRY_NS    = 500'000'000
SCU_UDP_HEARTBEAT_PERIOD             = 50'000'000  (ns)
SCU_UDP_RESEND_INTERVAL              = 150'000'000
SCU_UDP_TIMEOUT                      = 5'000'000'000
SCU_UDP_CREATE_RETRY_PERIOD          = 5'000'000'000
SCU_UDP_IDLE_MAX_SLEEP               = 1'000'000  (ns, longest poll sleep of the ScorpioUdp threads while idle)
SCU_UDP_ACCEPT_QUEUE_SIZE            = 1024  (accepted connections / streams waiting to be taken, no answer to the peer while full)
```

Four of them are only defaults: `ScorpioUdp::set_settings()` changes the heartbeat period, resend interval, timeout and create retry period of one ScorpioUdp before `start()`, and its packet size up to `SCU_UDP_MAX_PACKET_SIZE`. Code in `scorpio_udp.cpp` reads `settings()` (or `_settings`) and not these macros. The exceptions are the steps of the shared clock and the wait of a stream in state `NEW`.

Only `~ScorpioUdp` joins the threads of a ScorpioUdp. `ScorpioUdp::stop()` just tells them to end and wakes them
(closes the channels and the socket). `panic()` runs on one of those threads and calls it, so neither may wait for
another thread: the others can be panicking too or be running the destructor. A panic is final, `start()` works once.
`panic()` ends its thread by throwing, so only those threads may call it. Code that runs on a thread of the application
(`start()` when `open()` fails) calls `fail()`, which does the same without the throw.

A stream keeps its connection alive and a connection its ScorpioUdp (`_parent`), but only once the application has
it. What waits in a queue inside the library must never own what the queue belongs to, or nothing is released any more.
So accepted connections and streams have just `_parent_raw` until `hand_out()` gives them to the application, and the
ones nobody takes are closed by `~ScorpioUdp` / destroyed with their connection. Library code uses `_parent_raw`.
For the same reason a library thread must not wait for the application or for a stuck link: it holds a reference
meanwhile. A request that finds the accept queue full stays unanswered and the peer repeats it (`network_mock_time` has a
queue of 8 to test that). Control packets that find their send queue full are dropped, and a retransmission waits for room
only while the link takes packets (`send_unless_stuck()`). Not waiting at all starves retransmissions when the
application floods the link. Only `ScorpioUdpStream::send()`, on the thread of the application, waits without a limit.
`~ScorpioUdp` gives the sender thread up to 100 ms to send the control packets still queued (`send_last_packets()`),
because `stop()` drops them: a lost DISCONNECT leaves the peer waiting for its timeout.

ScorpioUdp measures its heartbeats and timeouts on the monotonic clock (its shared `LazyTimeProvider` uses
`Clock::MONOTONIC`), so a step of the system time cannot fake or delay a timeout; no time goes on the wire.
`ScorpioUdp::set_auto_accept_streams(true)` makes every new connection (accepted or dialed) accept peer-created
streams before it is handed out; setting `set_auto_accept_stream` on a connection afterwards leaves a window in
which the already connected peer gets its CREATE_STREAM rejected. Its threads are named `sudp_recv`, `sudp_send`,
`sudp_proc`, `sudp_conn`.

A reliable stream keeps each sent packet in a ring of `depth + SCU_UDP_QOS_DEPTH_SAFETY_BUFFER` slots until the
peer's heartbeat acknowledges it, then releases it (`retained_packet_count()` shows what is still held); a later
request for an acknowledged packet is handled like one for an evicted packet (stuck tracking, the stream panics if
the peer keeps asking for `ScorpioUdpSettings::timeout`). `ScorpioUdpStream::send()` returns `Expected<Success, StreamSendError>`:
a message whose packets do not all fit the free slots gets `BUFFER_FULL` (nothing sent, no sequence number used, no
panic: retry once the peer acknowledged more, `is_send_buffer_full(bytes)` checks without sending, lock-free), one
bigger than the whole ring or than 65537 packets gets `MESSAGE_TOO_LARGE` (no panic either), an inactive stream
`INACTIVE`; only `SEND_FAILED` (socket or connection gone) panics the stream. `network_mock_time` shrinks
`SCU_UDP_QOS_DEPTH_SAFETY_BUFFER` to 8 (library and test executable alike) so these limits take a handful of packets.
`create_stream()` on a dead connection (closed, rejected or panicked) returns null, and a stream created while the
connection is ending fails. Both come from `fail_awaiting_streams()`, which every way a connection ends has to call:
nobody reads the queue of streams to create afterwards, so a stream left in it would stay `NEW` forever. Only an
activated stream owns bits in the connection's stream masks.

The scorpio_udp protocol is described in @SCORPIO_UDP_PROTOCOL.md.

### Threading primitives

[threading/](include/scorpio_utils/threading/) is the largest module. Notable pieces:

- `Channel<T, Capacity>` ([channel.hpp](include/scorpio_utils/threading/channel.hpp)) — fixed-capacity MPMC queue, throws `ClosedChannelException` on send/receive after close. `Capacity` is a compile-time constant (the `ScriptedSocket` test class's socket channels use `1024 * 1024`); every slot is a cache line touched in the constructor, so RSS is the full capacity. `Channel<T, 0>` is the unbounded variant (deque behind a mutex, same API and semantics, sending never blocks): use it where a full channel would block a producer that must not stall, or where a big capacity would only be reserved memory (ScorpioUdp stream and connection channels, `OSLogger`).
- `EagerSelect` ([eager_select.hpp](include/scorpio_utils/threading/eager_select.hpp)) — `select`-style multiplexer over anything exposing `SCU_EAGER_SELECT_IS_READY()` / `SCU_EAGER_SELECT_GET_VALUE()`. Channels and `ScorpioUdpStream` both implement this protocol so they can be waited on uniformly. It polls: `eager_select<Sleep, MaxSleep>` sleeps `Sleep` ns between checks and, with `MaxSleep > Sleep`, doubles the sleep while nothing is ready up to `MaxSleep` (cheap idle loops, at the cost of noticing a signal up to `MaxSleep` later).
- `AtomicSharedPtr<T>` ([atomic_shared_ptr.hpp](include/scorpio_utils/threading/atomic_shared_ptr.hpp)): a `shared_ptr` that threads can replace while others read it, like `std::atomic<std::shared_ptr>` of C++20.
- `set_current_thread_name` ([thread_name.hpp](include/scorpio_utils/threading/thread_name.hpp)) — names the calling thread (15 characters at most) for `top -H` and debuggers.
- `Signal`, `WaitGroup`, `AndThen`, `Future`, `JThread`, `ThreadPool`, `ThreadStreams`, `Waitable` round out the rest.

When adding a type that should compose with `EagerSelect`, implement both `SCU_EAGER_SELECT_IS_READY` and `SCU_EAGER_SELECT_GET_VALUE` and check the trait check in [eager_select.hpp](include/scorpio_utils/threading/eager_select.hpp) passes.

### Time providers and dependency injection

Code that reads "now" takes a `time_provider::TimeProvider*` rather than calling `std::chrono` directly. Production code uses [`LazyTimeProvider`](include/scorpio_utils/time_provider/lazy_time_provider.hpp); tests inject [`MockTimeProvider`](include/scorpio_utils/testing/mock_time_provider.hpp) to drive simulated clocks. Don't bypass this — the ScorpioUDP test variants depend on it for deterministic time travel.

`SystemTimeProvider` and the default `LazyTimeProvider` follow the wall clock (`system_clock`), which jumps when the system time is set (NTP at rover boot). Durations and timeouts should use [`SteadyTimeProvider`](include/scorpio_utils/time_provider/steady_time_provider.hpp) or `LazyTimeProvider(offset, LazyTimeProvider::Clock::MONOTONIC)`; keep the wall clock for timestamps people read or record.

### ROS-specific helpers

[ros/](include/scorpio_utils/ros/) is the only directory that links `rclcpp` into the public API. `RosVariable<T, IgnoreSameValue>` ([ros_variable.hpp](include/scorpio_utils/ros/ros_variable.hpp)) wraps a publisher/subscriber pair around a single value type. The non-ROS modules (`threading`, `network`, `geometry`, …) do not include `rclcpp` and should stay that way — keep the dependency contained.

### Vendored submodule: `itertools`

[itertools/](itertools/) is a **git submodule** (`github.com/igorosky/itertools.git`, Apache-2.0 — distinct from this package's Proprietary license). It is a self-contained header-only library that is **not** wired into the `colcon` build, not listed in `LIBRARY_LIST`, and not referenced by any `scorpio_utils` code. Populate it with `git submodule update --init --recursive`; it builds and tests on its own, not via colcon:

```bash
cd itertools && mkdir -p build && cd build
cmake -DTESTING=ON .. && cmake --build .
./tests
```

Don't add it to the package build or include it from package headers unless that integration is explicitly requested.

## Conventions

- C++17 only. No `std::expected`, `std::format`, structured bindings in `if`, etc. — use `Expected` and `fmt::format` instead.
- Prefer header-only templates; put non-template definitions in `src/<module>/`.
- Public headers must be self-contained and use angle-quoted absolute includes (`#include "scorpio_utils/foo.hpp"`).
- License header (GPL-3.0-or-later block in [prelude.hpp](include/scorpio_utils/prelude.hpp)) appears at the top of source files but is *disabled* in cpplint config — don't add the cpplint copyright check back.
- Architecture is detected at CMake time and exposed as `ARCH_X64` / `ARCH_ARM` / `ARCH_UNKNOWN` defines. Use these rather than re-detecting in code.
- `DOCKER_BUILD` is defined when CMake is invoked with `-DDOCKER_BUILD=ON` (container/CI builds); guard container-only behavior behind it.
