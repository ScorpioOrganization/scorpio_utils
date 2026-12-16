# ScorpioUdp over RFD868x / RFD900x radios

ScorpioUdp runs over a pair of RFD radio modems through one of two sockets. They differ only in how the modem is
connected, and both work on either side of the link:

| Socket | Modem connected to | Meant for |
|---|---|---|
| [`UartRadioSocket`](include/scorpio_utils/network/uart_radio_socket.hpp) | a serial port of this computer | rover |
| [`EthernetRadioSocket`](include/scorpio_utils/network/ethernet_radio_socket.hpp) | a UART-Ethernet converter USR-TCP232-E2 | base |

RFD868x (EU) and RFD900x (US, AU) use the same code, only the numbers below change.

**Nothing here has run on real modems or a real converter yet.** The tests use simulated ones. Do the
[bench test](#bench-test) before anything depends on this link. The rates are estimates until they are measured.

## Example

The rover:

```cpp
UartRadioSocketConfig radio;
radio.device = "/dev/ttyTHS1";
radio.baud_rate = 115200;
radio.air_frame_size = 120;             // AIR_FRAMELEN of the modem
radio.byte_rate = 1300;                 // EU, 200 kbps
radio.peer_ip = Ipv4{ 10, 0, 1, 1 };    // Made up, the link has no addresses
radio.peer_port = 1;
auto socket = std::make_shared<UartRadioSocket>(radio, logger);

ScorpioUdpSettings settings;
settings.max_packet_size = socket->max_datagram_size();  // 114
settings.heartbeat_period = 250'000'000;
settings.resend_interval = 750'000'000;

auto scorpio_udp = ScorpioUdp::create(socket, logger);
if (const auto result = scorpio_udp->set_settings(settings); result.is_err()) {
  // result.err_value() says which value cannot work
}
if (!scorpio_udp->start()) {            // Takes about 3 s
  // scorpio_udp->panic_message() says what is wrong, e.g. the modem does not answer
}
auto connection = scorpio_udp->connect(radio.peer_ip, radio.peer_port);
```

The base, up to the settings of ScorpioUdp, which are the same:

```cpp
EthernetRadioSocketConfig radio;
radio.converter_ip = Ipv4{ 10, 0, 0, 7 };
radio.converter_port = 20108;           // "Local port" of the converter
radio.local_port = 8234;                // "Remote port" of the converter
radio.air_frame_size = 120;
radio.byte_rate = 1300;
radio.peer_ip = Ipv4{ 10, 0, 1, 2 };
radio.peer_port = 2;
auto socket = std::make_shared<EthernetRadioSocket>(radio, logger);
// ...
scorpio_udp->listen(Ipv4{ 10, 0, 1, 1 }, 1);  // Any address will do, but without listen() no connection is accepted
```

## Settings of the modem

The same on both modems, set with AT commands or the RFD tools. `open()` reads them with `ATI5` and writes them to the
log.

| Setting | Value | Why |
|---|---|---|
| `MAVLINK` | 0 | The default 1 regroups the data and adds packets of the modem's own. **Checked**, `start()` fails otherwise |
| `AIR_FRAMELEN` | `air_frame_size`, 120 by default | More only works on V2 hardware (board marked `9X2`). **Checked**, `start()` fails if it is less |
| `ENCRYPTION_LEVEL` | not 0, with the same key on both | Off by default. Then anyone with such a modem and our `NETID` can listen and drive the rover. The log has a **warning** |
| `SERIAL_SPEED` | `baud_rate` | 57600 by default, which is slower than the radio in the US and AU modes |
| `RTSCTS` | 1 with `hardware_flow_control`, else 0 | |
| `ECC` | 0 to start with | 1 halves the rate, so `byte_rate` has to be halved too |
| `NETID` | our own | Keeps pairs apart. It is no protection |
| `DUTY_CYCLE` | 10 for the EU high power channel, 100 in the US and AU | Required by law in the EU |

`TXPOWER` and frequencies depend on the country and the antenna. They do not matter to this code.

## Settings of the converter

| Setting | Value | Why |
|---|---|---|
| Work mode | UDP client | It sends to the remote address only and accepts packets from nobody else |
| Remote IP and port | the base computer and `local_port` | The computer needs a fixed IP address |
| Local port | `converter_port` | Must not be 0, which means a random one |
| Serial port | UART 0 | Only this one has RTS/CTS |
| Baud rate, 8N1 | `SERIAL_SPEED` of the modem | |
| Similar RFC2217 | off | Changes the baud rate when 8 certain bytes are in the data |
| Heartbeat packet, registration packet | off | They would end up in the radio data |

The converter throws data away when it gets more than about half of what the baud rate allows. So `byte_rate` must stay
below `baud_rate / 20`: 2880 at 57600, 5760 at 115200.

## Choosing the numbers

| | EU, 56 kbps | EU, 200 kbps | US / AU |
|---|---|---|---|
| `byte_rate` | 500 | 1300 | 4000 at 115200 baud |
| `max_queue_time` | 500 ms | 200 ms | 200 ms |
| `heartbeat_period` | 250 ms | 250 ms | 100 ms |
| `resend_interval` | 750 ms | 750 ms | 300 ms |
| `max_packet_size` | 114 | 114 | 114 |

Starting points for the range tests, not measurements. The EU rates are what a duty cycle of 10 % leaves in each
direction (estimated 590 and 1450 B/s).

- **`byte_rate`** is what this side may send per second on average, framing included. If it is too high, the modem
  buffers about 2 KB, which is seconds of old data, and then throws data away. If it is too low, rate is wasted. Measure
  with `statistics()`: compare `sent` on one side with `received` on the other.
- **`max_packet_size`** is chosen by the application, and ScorpioUdp splits messages into packets of this size. The
  socket never splits. It only reports the largest datagram it can carry (`max_datagram_size()`): what fits into one air
  frame together with 6 bytes of framing. `set_settings()` and `start()` fail when the application asks for more,
  also when it does not ask at all, because the default is 512.
- **One message, one packet** for unreliable streams. A message in several packets is lost when one of them is, and
  after 500 ms in any case. With 114 bytes a message can have 107 on an unreliable stream and 106 on a reliable one.
- **`max_queue_time`**: a datagram that would leave later than this is dropped. Unreliable data is gone then, reliable
  data is sent again after `resend_interval`. Sending never waits for the radio, because ScorpioUdp would then collect
  thousands of old packets. Two full air frames should fit into it, otherwise a full packet only leaves when the link
  is idle.
- **Heartbeats** cost `15 + 8 * reliable streams` bytes each, per direction. With 5 reliable streams that is 1100 B/s at
  the default 50 ms, all there is in the EU, and 220 B/s at 250 ms.
- **`timeout`** can stay at 5 s. It must be at least 4 heartbeat periods.

This link cannot carry what the WiFi link carries. Give it few streams with small messages.

## What happens on the link

```
COBS(datagram + CRC-32) + 0x00
```

The modem carries a stream of bytes and does not know where a datagram ends, and it loses and damages some. COBS
replaces every zero in the content, so a zero always ends a frame and the receiver finds the next one after any damage.
Frames with a wrong CRC-32 are dropped, because ScorpioUdp relies on datagrams that arrive being intact. The datagram
itself is unchanged, see [SCORPIO_UDP_PROTOCOL.md](SCORPIO_UDP_PROTOCOL.md). Both sides need this version of the format.
The CRC protects against noise, not against people: that is what the encryption of the modem is for.

At the start the socket sends nothing for a second, then `+++`, waits for another second, reads the settings with `ATI5`
and returns to data with `ATO`. It tries that 3 times. The peer drops what reaches it of this.

## When something fails

- **`start()` fails** when the modem does not answer (after about 13 s) or is set wrong, or the port is missing or in
  use. `panic_message()` says which. This is final, like every panic: create a new socket and a new ScorpioUdp to try
  again. An application that has to work without the radio needs to retry in the background.
- **The old one may still hold the port** for a moment. ScorpioUdp winds down in the background after the application
  released it and its connections and streams, so a new one can fail with "in use" until then. Retrying is enough.
- **The modem loses power or the peer is out of range**: nothing fails on the socket. The connection times out after
  `timeout`, and `connect()` works again once the link is back. The modem is only asked for its settings at the start, so
  one that comes back with other settings is not noticed.
- **A serial port that disappears** (a USB adapter) is a panic.

## Bench test

In this order, since each step relies on the one before:

1. **`+++` through the converter.** The manual of the modem says this is all it takes, but a note in our tasks says
   command mode needs RTS/CTS. If `start()` says that the modem does not answer, check this first with a terminal.
2. The same over the UART of the rover.
3. The marking on the boards: only `9X2` can do more than 120 bytes per air frame.
4. `sent` and `received` at the chosen `byte_rate` next to each other, without and with load, with the final
   `ENCRYPTION_LEVEL`, `AIR_SPEED` and duty cycle.
5. The round trip. `resend_interval` has to be longer than the round trip and the heartbeat period of the peer together.
6. Range, with the values from above.
