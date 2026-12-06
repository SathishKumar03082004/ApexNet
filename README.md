# ApexNet

ApexNet v2 is a C++17 UDP transport and authoritative 2D movement demo for
Windows. It supports IPv4, IPv6, and dual-stack servers. The v2 transport
envelope changes the wire format. Use v2 on both ends of a connection.

## Build and run

With MinGW GCC and CMake on Windows, run the following in PowerShell.

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
ctest --test-dir build --output-on-failure
.\build\apexnet.exe server 45000 127.0.0.1 20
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

The server defaults to 127.0.0.1, port 45000, and 20 Hz. Set the tick rate from
1 to 120 Hz with the final server argument. Bind to `::1` for IPv6 loopback,
or to `::` for a dual-stack listener on all interfaces. Clients take a numeric
IP address. The default server can host up to 32 players. Run the demo on
loopback or on a trusted LAN because the session ID supplies routing context
and the protocol has no authentication or encryption.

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
The demo starts with session zero on inputs until a snapshot supplies a nonzero
session ID. Movement and snapshots retain their application payload encoding in
`apexnet.hpp`. The reset payload is byte `1`, and the unordered echo carries its
bytes unchanged.
