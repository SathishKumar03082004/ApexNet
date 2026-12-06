# ApexNet

ApexNet v7 is a C++17 UDP transport, native client SDK, and authoritative 2D
movement demo. It supports IPv4, IPv6, and dual-stack servers. The transport uses
wire version 7. Upgrade both endpoints for paced batches and compact snapshots.

See [the SDK guide](SDK.md) for Windows, Linux, macOS, Android, and iOS builds,
static and shared distribution, the C API, Python and C# bindings, and Raylib,
SFML, and Godot integration.

See [the API and automation guide](API.md) for event callbacks, embedded server
settings, custom packets, serialization, load and fuzz tests, Docker, and the
Grid Duel and Counter Rush sample games.

[ApexStudio](STUDIO.md) is the graphical workspace for local ApexNet servers,
live network and world inspection, simulated impairment, replay, and load testing.

## Build and run

With MinGW GCC and CMake on Windows, run the following in PowerShell.

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
ctest --test-dir build --output-on-failure
$env:APEXNET_KEY = [Convert]::ToHexString([Security.Cryptography.RandomNumberGenerator]::GetBytes(32))
.\build\apexnet.exe dedicated 45000 127.0.0.1 20 32
```

In a second window, set `APEXNET_KEY` to the same value and run the client.

```powershell
.\build\apexnet.exe client 127.0.0.1 45000
```

Use WASD to move, Space to stop, **R** to reset to spawn, **U** for an unordered
2,500-byte echo, **F** to tag a nearby player, and Q to quit. A star marks your
predicted position. Press **P** for an immediate ping. The console also shows
the remote view tick, latest ping, smoothed RTT, jitter, packet loss, and
upload/download rates. Start another client to see interpolation and try tagging a
nearby player. For an automated check, run
`apexnet client 127.0.0.1 45000 3 2 verify`. It checks the reset, fragmented echo,
and historical tag response.

Press **B** to spawn a marker, **V** to increment its score, **O** to transfer
it to a nearby player, **N** to destroy it, or **E** to wave. Clients report
marker ownership, score changes, removals, and received waves in the console.
With two clients, press **B** and **V** in the first before connecting the
second to see a late join synchronize the existing marker and score. You can
also run `apexnet client 127.0.0.1 45000 5 0 replicate` to exercise marker
spawning, a score update, a live event, and destruction.

The server defaults to 127.0.0.1, port 45000, 20 Hz, and 32 players. The fourth
argument after `dedicated` sets capacity from 1 to 255, and the third sets the tick
rate from 1 to 120 Hz. Bind to `::1` for IPv6 loopback or `::` for a dual-stack
listener on all interfaces. Clients take a numeric IP address.

## Authentication and server policy

- A client uses a username from `APEXNET_USER` (default `player`) and a
  32-byte key from `APEXNET_KEY`, encoded as 64 hex characters. A dedicated
  server can set `APEXNET_CREDENTIALS` to a file containing one
  `username:hexkey` entry per line. Without a credential file the server
  uses the environment username and key. Use distinct randomly generated
  keys for separate accounts and protect the file as a secret.
- Set `APEXNET_BAN_FILE` to a file with one numeric IPv4 or IPv6 address
  per line. The server loads it at startup and drops packets from listed
  addresses, including discovery. IPv4-mapped IPv6 addresses match the IPv4
  entry. Blank lines and `#` comments are accepted.
- A stateless, short-lived HMAC-SHA-256 cookie is tied to the source IP and UDP
  port. A client must return the cookie and prove credential possession
  before the server reserves a slot. The server also suppresses reuse of
  accepted handshake tickets and applies bounded global and per-IP packet
  budgets, with tighter limits for discovery and new handshakes.
- Each session uses separate client and server AES-256-GCM keys derived from
  the account key and challenge transcript via HMAC-SHA-256. A 64-packet replay
  window admits authenticated reordering and rejects duplicates. Reconnection
  establishes fresh keys. Direct peer routes receive distinct directional
  AES-GCM keys through the encrypted server connection. Public discovery
  remains an unauthenticated LAN announcement.
- The server drops malformed datagrams and validates movement masks, tick
  windows, spectator permissions, RPC authority, and action rates. The
  `apexnet::AntiCheatHook` in `simulation.hpp` can reject an input before
  simulation or rollback. The server logs aggregate rejection counts.

## Multiplayer lobby

The headless `dedicated` command runs the lobby and the authoritative simulation
without a local player. `server` is an alias. Clients start in public room 1,
the default lobby. In the interactive client, press **:** to enter a command,
then press Enter. A scripted client can take one quoted command as its last
argument, for example `apexnet client 127.0.0.1 45000 5 0 none "match"`.

| Command | Behavior |
| --- | --- |
| `rooms [PAGE]` | List public room IDs, occupancy, and peer mode |
| `create public NAME [p2p]` | Create and enter a public room |
| `create private NAME [p2p]` | Create and enter an unlisted room and receive its invite code |
| `join ID [INVITE]` | Enter a room as a player |
| `spectate ID [INVITE]` | Enter a room as a read-only spectator with a room-wide view |
| `match [p2p]` | Join an open public room of the requested mode or create one |
| `members [PAGE]` | List player IDs, teams, spectators, and the current host |
| `team red\|blue [PLAYER]` | Change your team. A room host can also assign another player. |
| `leave` | Leave the current room and stay connected to the lobby |

Room names are up to 16 letters, numbers, underscores, or hyphens. A new
dedicated room has 16 slots and a peer-to-peer room has eight. Players and
spectators share those slots and the server's overall capacity. Matchmaking
prefers the fullest available public room of the requested mode. Room
membership scopes state, tags, ownership transfers, and event delivery.

The longest-standing connected player becomes host when the previous host
leaves, spectates, or times out. Spectators cannot become host. The host role
controls room administration. The dedicated process continues to own
gameplay state during migration.

### Optional direct peer networking

Rooms created or matched with `p2p` exchange the connected peers' observed UDP
endpoints through the dedicated server. A wave in these rooms goes directly
to the other reachable clients as an unreliable sequenced event. The server
still handles admission, matchmaking, entities, and authoritative movement.
Use mutually reachable addresses, such as clients on the same LAN. This mode
requires direct UDP reachability and supplies no NAT traversal or relay.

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

1. The client sends an account-name query with a fresh 64-bit attempt nonce.
   It receives an endpoint-bound cookie and uses its account key to encrypt
   a hello containing its supported transport version range. The client
   retries every 300 ms while waiting.
2. The server checks for a shared version and reserves a player slot. It
   replies with a welcome, player ID, recovery key, and nonzero 32-bit
   transport session ID. Retrying the same hello returns the same ID. IDs
   are unique within a running server process.
3. The first ping and matching pong confirm the session. Game datagrams carry
   the assigned session ID and are accepted only from the associated endpoint.
4. Heartbeats run every second. After five seconds without a heartbeat, the
   server marks the player offline and holds their room slot, team, position,
   and owned entities for another 20 seconds. The client retries the handshake
   with its recovery key after a heartbeat or reliable delivery timeout.
   Recovery keeps the player ID and uses a fresh transport session. Pending
   actions from the previous transport can remain unconfirmed.
5. Pressing Q or reaching the scripted client's duration sends a disconnect.
   The server releases the slot immediately on receipt and replies. The
   client retries if the reply is lost. After the recovery window ends, the
   server releases the slot and destroys that player's remaining entities.
   Recovery state is in memory and lasts while the dedicated server runs.

Both endpoints implement transport version 7. An authenticated hello that
excludes v7 receives an authenticated incompatibility response.

## Prediction, rollback, and presentation

- The client simulates its own movement with the same fixed-point, fixed-tick
  step as the server. It sends batches of up to eight pending tick commands.
  When an authoritative snapshot arrives, the client restores its position
  at that tick and replays later commands.
- The server uses neutral input for a missing command. If the first valid
  command for that tick arrives late, the server restores the preceding state
  and replays that player's subsequent ticks. The rewind window is about
  250 ms rounded up to a whole tick. Spawn resets act as checkpoints. The demo
  has independent player movement, so rollback covers movement trajectories.
  Interacting physics or gameplay systems would need their own saved state.
- The client estimates server clock offset using heartbeat round-trip
  midpoints. Snapshots carry server time for presentation. The remote view
  uses two observed snapshot intervals plus an allowance for jitter and
  half the round-trip time. Remote positions interpolate between snapshots.
  Past the newest snapshot, the client extrapolates velocity for at most
  100 ms and then holds.
- A tag asks the server to evaluate the positions at the remote view tick.
  The server checks its bounded history, enforces a 56-pixel radius and a
  per-player cooldown, and returns the nearest matching player or a miss.
  Hit testing uses recorded state and leaves the live simulation untouched.

## Delivery and channels

Include `transport.hpp` and create one `apexnet::Link` per remote session.
Set matching channel modes on both ends. Each of the eight channels has
independent packet and message sequences in each direction.

| Mode | Default channels | Delivery behavior |
| --- | --- | --- |
| Unreliable sequenced | 0, 3 | A newer message supersedes an older one, including any incomplete reassembly. The demo uses channel 0 for input and snapshots. |
| Reliable ordered | 1, 4, 6 | Complete messages wait for preceding messages on the same channel. The demo uses these channels for resets, tags, and RPCs. |
| Reliable unordered | 2, 5, 7 | Each message is released as soon as it is complete. The demo uses channel 2 for the echo and channel 5 for events. |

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

Messages are split into up to 16 fragments of 1,129 payload bytes each, for
a maximum message size of 18,064 bytes. An encrypted datagram is at most
1,200 bytes.
The receiver validates fragment metadata and releases only complete messages.
Reassembly state is bounded per channel and discarded with the link.

## Entity replication

`replication.hpp` provides a generic entity store, snapshot publisher and
subscriber, an RPC router, and event codecs. Entities have stable IDs, numeric
types, owner session IDs, 2D coordinates, and up to eight replicated signed
32-bit variables keyed by one-byte IDs. The server authorizes demo marker
mutations using the caller's session, and checks that transfer recipients are
active and near the marker. Markers are destroyed when their current owner
disconnects. Transferred markers stay with the new owner.

The server publishes a separate world view for each client. A client always
receives its own entities, plus entities within 240 pixels of its authoritative
position. Entering interest creates a local replica. Leaving interest removes
the replica until the entity re-enters. The same radius scopes live wave events.

Late joiners get a full snapshot of their current view, including entity owners
and variable values. Subsequent snapshots can encode changed fields and removals
against a client-acknowledged baseline. The server sends a delta only when it
is smaller than a full snapshot. A missing baseline triggers a full-state
request, and the server also sends a full snapshot at least every two seconds.
Live game events are delivered to connected recipients with no historical replay.

## Bandwidth and packet processing

Set `APEXNET_BANDWIDTH_KIB` on either endpoint to cap its paced game traffic at
8–1,024 KiB/s per peer. The default is 128 KiB/s. The token bucket measures
encrypted UDP payload bytes. Handshakes, heartbeats, and direct peer waves use
their own paths. ACKs have a small reserve so data traffic cannot block delivery
feedback.

The sender packs multiple transport frames into one encrypted datagram when
they fit. ACKs go first, then RPCs, reset and tag messages, state receipts,
movement and snapshots, events, and bulk echo traffic. If the budget runs out,
reliable messages and partially sent fragments wait for capacity. New
unreliable snapshots replace older snapshots that haven't started sending.

The sender estimates RTT and loss from batch acknowledgments. It raises its
send target gradually after healthy feedback and reduces it when batches are
lost or RTT stays above the path baseline. The client adapts its input send
rate, and the server chooses a snapshot frequency per peer using that peer's
send budget and recent snapshot sizes. The configured simulation tick rate
stays fixed. The client console shows the current send target.

Set `APEXNET_PACKET_THREADS` on the dedicated server to 1–8. It defaults to up
to four threads based on hardware concurrency. Snapshot encoding and outbound
packet batching and encryption run across peers in parallel. The simulation
and inbound application dispatch stay ordered on the main thread. Each packet
thread reuses pooled plaintext and encrypted buffers. The socket also reuses
its receive buffers.

## Network diagnostics and replay

The client measures heartbeat RTT automatically and can send an immediate
probe with **P**. The displayed smoothed RTT uses heartbeat samples. Link
jitter is the smoothed absolute difference between consecutive batch RTT
samples. Loss estimates count expired or unacknowledged data batches against
all resolved data batches for the current link. Upload and download show
measured UDP payload throughput in KiB/s.

Set `APEXNET_DASHBOARD` before starting the dedicated server to write a live,
auto-refreshing HTML dashboard. It shows measured simulation Hz, tick work
time, traffic, simulated drops, rejection counters, and per-client RTT,
jitter, loss, throughput, pacing target, and snapshot frequency.

```powershell
$env:APEXNET_DASHBOARD = "$PWD\build\dashboard.html"
.\build\apexnet.exe dedicated
```

Open `build\dashboard.html` in a browser. The dashboard is a local file.

Optional environment settings on either endpoint:

| Setting | Effect |
| --- | --- |
| `APEXNET_TRAFFIC_LOG` | CSV log with timestamps, source or destination, direction, size, and visible packet type |
| `APEXNET_CAPTURE` | Binary `.apxcap` recording of wire datagrams and simulated drops. Clients also record accepted player-position snapshots for offline replay. |
| `APEXNET_SIM_LATENCY_MS` | Outbound UDP delay, 0–1,000 ms |
| `APEXNET_SIM_JITTER_MS` | Random outbound delay variation around the configured delay, 0–1,000 ms |
| `APEXNET_SIM_LOSS_PERCENT` | Random outbound UDP drop probability, 0–100 |
| `APEXNET_SIM_SEED` | Optional unsigned seed for repeatable drop decisions on that endpoint |

Use distinct paths for the server dashboard, server and client captures, and
CSV logs. Captures preserve gameplay datagrams as ciphertext. Client
recordings also contain the player IDs and positions shown in decoded
snapshots. Stop the client with **Q** to close and flush its recording.

```powershell
$env:APEXNET_CAPTURE = "$PWD\build\client.apxcap"
$env:APEXNET_TRAFFIC_LOG = "$PWD\build\client-traffic.csv"
$env:APEXNET_SIM_LATENCY_MS = "75"
$env:APEXNET_SIM_LOSS_PERCENT = "5"
.\build\apexnet.exe client
.\build\apexnet.exe inspect .\build\client.apxcap 30
.\build\apexnet.exe replay .\build\client.apxcap 4 snapshots
```

`inspect` lists up to 80 records by default. A limit of zero lists all
records. `replay` plays the original timing divided by the speed multiplier.
It can show `all`, `traffic`, or `snapshots`. Replay runs offline and leaves
live sessions untouched.

## v7 datagram format

Encrypted packets use ASCII `AS`, one byte of security framing version
(`1`), and an eight-byte big-endian counter. The 11-byte header is
authenticated as associated data. The ciphertext follows, then a 16-byte
GCM tag. The GCM nonce is four zero bytes followed by the counter. Counters
are scoped to a key and direction. Transport retransmissions are wrapped
with fresh encryption counters.

The plaintext of an encrypted game datagram starts with ASCII `AT`, batch
version `1`, and a flags byte (bit 0 data, bit 1 ACK). It then carries a
32-bit batch sequence, latest acknowledged sequence, and 32-bit selective
ACK mask. A data batch follows that header with one or more inner frames,
each prefixed by a 16-bit byte length. An ACK-only batch consumes no sequence.
Batch ACKs drive congestion control. The channel's own ACKs still govern
reliable delivery.

All multi-byte integers are unsigned and big-endian.

| Offset | Bytes | Field |
| --- | --- | --- |
| 0 | 2 | ASCII magic `AN` |
| 2 | 1 | Inner transport version, `7` |
| 3 | 1 | Channel ID, 0–7 |
| 4 | 4 | Session ID |
| 8 | 1 | Flags, bit 0 for data and bit 1 for ACK fields |
| 9 | 4 | Packet sequence |
| 13 | 4 | Latest acknowledged packet sequence |
| 17 | 4 | Previous ACKs, bit 0 for ACK minus 1 through bit 31 for ACK minus 32 |
| 21 | 4 | Message sequence |
| 25 | 1 | Fragment count minus one in the high nibble, fragment index in the low nibble |
| 26 | 0–1,129 | Fragment payload |

An ACK-only datagram has no payload and consumes no packet sequence.
Client movement on channel 0 starts with ASCII `AN`, application payload
version `2`, and type `1`. It carries one to eight consecutive commands,
each with a 32-bit tick and one-byte direction mask. The server sends entity
snapshots on channel 0 in the opposite direction. The snapshot header is
ASCII `W`, a flags byte (bit 0 delta, bit 1 fixed-width fallback), the current tick, baseline tick,
recipient ID (all 32-bit), server time in milliseconds (64-bit), and record
count (16-bit). Records are sorted by entity ID. Each starts with the ID
difference from the previous record, then a five-bit field mask. Packed
fields are written least significant bit first. Compact numeric fields use
unsigned base-128 varints and signed values use ZigZag. Fixed-width fallback
uses 32-bit numeric fields and a 16-bit type.

| Mask | Field |
| --- | --- |
| 0 | Remove the entity from the replica |
| 1 | Entity type |
| 2 | Owner ID |
| 4, 8 | X and Y in thousandths of a pixel in the demo, or ZigZag changes from the baseline |
| 16 | Four-bit variable count, then an eight-bit key and ZigZag value for each variable |

Full snapshots and newly visible entities carry all fields. Delta records include
only changed fields, in mask order. Channel 3 acknowledges a decoded snapshot
with byte `1` and its 32-bit tick. Byte `0` requests a full snapshot.

Ordered channel 6 carries RPCs and replies with a 16-bit method, 32-bit request
ID, 32-bit entity ID, and up to 512 application bytes. The demo reserves methods
1–4 for spawn, destroy, transfer, and set score. Replies include a one-byte
success status. Channel 5 carries custom events with a 16-bit type, 32-bit
sender ID, and up to 512 application bytes. The demo validates and relays wave
events with the sender ID assigned by the server.

RPC method 100 carries lobby commands and text replies. In the server-to-client
direction, channel 3 carries lobby status starting with ASCII `L`, a 32-bit room
ID, 32-bit host ID, 64-bit direct-room key, and a flags byte (bit 0 spectator,
bit 1 blue team). A direct-room status appends routing entries with a 32-bit
player ID, 32-bit transport session, 16-bit UDP port, permission byte, and a
one-byte-length-prefixed numeric address. Two 32-byte directional peer keys
follow each address. The full roster is sent inside the encrypted server link.

A direct peer datagram starts with ASCII `AP` and version byte `1`, then the
32-bit room ID, 64-bit direct-room marker, 32-bit sender player ID, 32-bit sender
transport session, and the normal game-event payload. The packet is wrapped
in the encrypted format above. Clients check the sender session and observed
endpoint against lobby status and apply a replay window to the outer counter.

The reset payload is byte `1`, and the unordered echo carries its bytes
unchanged. Ordered channel 4 accepts a 32-bit historical view tick and
returns the same tick plus a 32-bit matching player ID. An ID of zero is a miss.

### Connection control datagrams

The 28-byte base control frame starts with ASCII `AC`, control version `1`,
and a type byte. It then carries the attempt or discovery nonce (8 bytes),
session ID (4), minimum and maximum transport versions (1 each), active
players, capacity, and tick rate (2 each), and heartbeat probe number (4).
Integers are big-endian. Discovery offers fill the player, capacity, and tick
fields. Welcome includes the simulation tick rate. Pong echoes the ping probe
number and repurposes the three 16-bit metadata fields as one 48-bit server
timestamp in milliseconds.

Welcome and recovery hello frames append a 32-bit stable player ID and 64-bit
recovery key. A fresh hello omits this extension. A recovering hello uses a
zero player ID and presents the key from its welcome.

Authentication starts with an `AQ` query carrying framing version `1`, the
attempt nonce, a length-prefixed username, and 20 padding bytes. The `AK`
reply carries version `1`, the nonce, a 32-bit five-second time bucket, and a
16-byte cookie. An `AB` proof replaces the original padding with the bucket
and cookie and appends the encrypted hello. The server accepts the current
or preceding bucket. Handshake status responses use an `AF` prefix and a
separate derived key. Welcome and later control messages use the session's
encryption keys. Discovery requests and replies retain the clear `AC` frame.

| Type | Meaning |
| --- | --- |
| 1, 2 | Hello, welcome |
| 3, 4 | Ping, pong |
| 5, 6 | Disconnect, disconnected |
| 7, 8 | Incompatible version, server full |
| 9, 10 | Discover, offer |
