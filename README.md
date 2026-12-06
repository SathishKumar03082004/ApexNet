# ApexNet

ApexNet v2 is a C++17 UDP transport and authoritative 2D movement demo for
Windows. It supports IPv4, IPv6, and dual-stack servers. The transport uses
wire version 2. Both ends also need the connection handshake described below.

## Build and run

With MinGW GCC and CMake on Windows, run the following in PowerShell.

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
ctest --test-dir build --output-on-failure
.\build\apexnet.exe server 45000 127.0.0.1 20 32
```

In a second window, run the client.

```powershell
.\build\apexnet.exe client 127.0.0.1 45000
```

Use WASD to move, Space to stop, **R** for an ordered reset to spawn, **U** for
an unordered 2,500-byte echo, and Q to quit. The echo fragments in both
directions. A star marks your player in the snapshots. Start another client
to see both players. For an automated check, run
`apexnet client 127.0.0.1 45000 3 2 verify`. It sends both reliable demo
messages and checks for both replies.

The server defaults to 127.0.0.1, port 45000, 20 Hz, and 32 players. The fourth
argument after `server` sets capacity from 1 to 255, and the third sets the tick
rate from 1 to 120 Hz. Bind to `::1` for IPv6 loopback or `::` for a dual-stack
listener on all interfaces. Clients take a numeric IP address. Run the demo on
loopback or on a trusted LAN because the session ID supplies routing context
and the protocol has no authentication or encryption.

## LAN discovery

For discovery from another machine on the same IPv4 LAN, start the server on
`0.0.0.0` and run discovery on the client machine.

```powershell
.\build\apexnet.exe server 45000 0.0.0.0 30 64
.\build\apexnet.exe discover 45000
```

Discovery broadcasts on the selected UDP port and also queries IPv4 loopback
for local development. Each result shows the address, player count, capacity,
tick rate, and protocol compatibility. To query a known address over either
IP family, pass it after the port, as in `apexnet discover 45000 ::1`.
Broadcast discovery depends on local firewall and network broadcast rules.

## Connection lifecycle

1. The client sends a hello with a fresh 64-bit attempt nonce and its supported
   transport version range. It retries every 300 ms while waiting.
2. The server checks for a shared version and reserves a player slot. It
   replies with a welcome and a nonzero 32-bit session ID. Retrying the same
   hello returns the same ID. IDs are unique within a running server process.
3. The first ping and matching pong confirm the session. Game datagrams carry
   the assigned session ID and are accepted only from the associated endpoint.
4. Heartbeats run every second. The server expires pending or active sessions
   after five seconds without a new heartbeat. The client starts a fresh
   handshake after a heartbeat or reliable delivery timeout. Reconnection
   creates a fresh player and transport state, so pending actions from the
   previous session can remain unconfirmed.
5. Pressing Q or reaching the scripted client's duration sends a disconnect.
   The server releases the slot immediately on receipt and replies. The
   client retries if the reply is lost. Heartbeat expiry covers abrupt exits.

Both endpoints currently implement transport version 2. The hello carries a
version range, and the server explicitly rejects ranges that exclude v2.
Older ApexNet builds that sent input before a handshake need to be upgraded.

## Delivery and channels

Include `transport.hpp` and create one `apexnet::Link` per remote session.
Set matching channel modes on both ends. Each of the eight channels has
independent packet and message sequences in each direction.

| Mode | Default channels | Delivery behavior |
| --- | --- | --- |
| Unreliable sequenced | 0, 3 | A newer message supersedes an older one, including any incomplete reassembly. The demo uses channel 0 for input and snapshots. |
| Reliable ordered | 1, 4, 6 | Complete messages wait for preceding messages on the same channel. The demo uses channel 1 for resets. |
| Reliable unordered | 2, 5, 7 | Each message is released as soon as it is complete. The demo uses channel 2 for the echo. |

Use `Link::queue` to enqueue a nonempty payload. It returns false for invalid
input, a failed link, or a full reliable send queue. Call `Link::flush` regularly
with a monotonic clock, a session ID, and a callback that sends each datagram.
Validate the remote endpoint and session, then pass the result of
`decode_datagram` to `Link::receive` and process the complete messages it returns.

Reliable channels acknowledge the newest packet and up to 32 prior packets
with a selective bitmask. A sender keeps outstanding packets within that
window and retransmits only unacknowledged fragments every 200 ms using
their original packet sequences. A duplicate can trigger another ACK but is
suppressed before message delivery. ACKs confirm transport receipt. The demo
sends reliable application replies to confirm a reset or echo. If any packet
remains unacknowledged for five seconds, the link fails. A timeout leaves the
remote application outcome unconfirmed.

Messages are split into up to 16 fragments of 1,174 payload bytes each, for
a maximum message size of 18,784 bytes. A datagram is at most 1,200 bytes.
The receiver validates fragment metadata and releases only complete messages.
Reassembly state is bounded per channel and discarded with the link.

## v2 datagram format

All multi-byte integers are unsigned and big-endian.

| Offset | Bytes | Field |
| --- | --- | --- |
| 0 | 2 | ASCII magic `AN` |
| 2 | 1 | Envelope version, `2` |
| 3 | 1 | Channel ID, 0–7 |
| 4 | 4 | Session ID |
| 8 | 1 | Flags, bit 0 for data and bit 1 for ACK fields |
| 9 | 4 | Packet sequence |
| 13 | 4 | Latest acknowledged packet sequence |
| 17 | 4 | Previous ACKs, bit 0 for ACK minus 1 through bit 31 for ACK minus 32 |
| 21 | 4 | Message sequence |
| 25 | 1 | Fragment count minus one in the high nibble, fragment index in the low nibble |
| 26 | 0–1,174 | Fragment payload |

An ACK-only datagram has no payload and consumes no packet sequence.
Movement and snapshots retain their application payload encoding in
`apexnet.hpp`. The reset payload is byte `1`, and the unordered echo carries its
bytes unchanged.

### Connection control datagrams

The fixed 28-byte control frame starts with ASCII `AC`, control version `1`,
and a type byte. It then carries the attempt or discovery nonce (8 bytes),
session ID (4), minimum and maximum transport versions (1 each), active
players, capacity, and tick rate (2 each), and heartbeat probe number (4).
Integers are big-endian. Discovery offers fill the player, capacity, and tick
fields. Pong echoes the ping probe number.

| Type | Meaning |
| --- | --- |
| 1, 2 | Hello, welcome |
| 3, 4 | Ping, pong |
| 5, 6 | Disconnect, disconnected |
| 7, 8 | Incompatible version, server full |
| 9, 10 | Discover, offer |
