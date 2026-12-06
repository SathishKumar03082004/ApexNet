# ApexNet API and automation

The native API is declared in [apexnet.h](include/apexnet/apexnet.h). The
[SDK guide](SDK.md) covers installation, linking, language bindings, and
platform builds. This release adds SDK functions without changing the v7
transport version.

## Client and server lifecycle

| API | Behavior |
| --- | --- |
| `apexnet_client_create` / `apexnet_client_pump` | Create an authenticated client and advance it from an application loop. Pump is nonblocking. |
| `apexnet_client_disconnect` / `apexnet_client_destroy` | Start graceful disconnect, pump until closed, then release the handle. |
| `apexnet_server_config_init` / `apexnet_server_create` | Initialize defaults and copy settings into an embedded dedicated server. |
| `apexnet_server_start` / `apexnet_server_poll` | Start the server on a worker thread and deliver its events on the polling thread. |
| `apexnet_server_port` / `apexnet_server_state` | Read the bound UDP port and server startup status. Port zero requests an ephemeral port. |
| `apexnet_server_stop` / `apexnet_server_destroy` | Join the server worker and release its resources. Create a new handle to restart a stopped server. |

Server settings include bind address, UDP port, tick rate, capacity, per-peer
bandwidth, packet workers, idle timeout, and session recovery window. The
configuration can contain a username and key. When both are null, the
server uses the same credential environment as the dedicated CLI.

Each handle belongs to its application thread. Client callbacks run inside
`pump`. Server callbacks run inside `poll`. The event and its payload are
borrowed for the callback, so copy any data you need afterward. Callbacks can
queue packets. Pumping, polling, and destroying the same handle from within
its callback are outside the API contract.

Clients can receive connection and reconnection notifications, snapshot
ticks, application messages, custom packets, and errors. Server events
include startup, peer lifecycle, custom packets, errors, and shutdown.
The `peer` field is the stable player ID. On the client it refers to the
local player for lifecycle notifications. Incoming server events are bounded
to 1,024 entries, so keep polling during gameplay. The server preserves
lifecycle events preferentially when the queue is full.

## Registering custom packets

Register each application packet ID on both endpoints with
`apexnet_client_register_packet` and `apexnet_server_register_packet`. Each
registration has a maximum payload of 0–1,024 bytes. An ID belongs to the
application, so pick stable numbers and keep the schema consistent across
peers.

Send custom data with `apexnet_client_send_packet` or target a connected
player with `apexnet_server_send_packet`. The receiving callback sees
`APEXNET_EVENT_PACKET` and the registered ID. Custom packets travel on
encrypted reliable unordered channel 7. Receiving an unknown ID or oversized
payload does not deliver an application event. A successful send queues the
packet locally. It does not confirm remote delivery.

## Local diagnostics and moderation

`apexnet_server_observe` opts an embedded host into telemetry and/or wire
packet events. The latest telemetry event carries JSON for aggregate rates,
tick timing, connected peers, and authoritative 2D entities. Packet events
carry one direction byte (0 RX, 1 TX, 2 simulated drop), an eight-byte
big-endian microsecond timestamp, one byte of address length, the numeric
endpoint label, and the original UDP datagram. The observer retains a
bounded packet queue.

`apexnet_server_set_simulation` changes outbound latency, jitter, and loss in
the running host. `apexnet_server_admin` queues a kick, team reassignment, or
player/spectator role change by stable player ID. The server reports the
result through a log event.

The Python and C# client bindings expose the same event and custom packet
functions. Register before sending and pump repeatedly to deliver incoming
packets to your event handler.

## Automatic serialization

Include [serialization.hpp](include/apexnet/serialization.hpp) and describe
your fields once in the same namespace as the type:

```cpp
struct Score {
    std::uint32_t player = 0;
    std::int32_t points = 0;
    std::string name;
};

template<class Archive>
void apexnet_fields(Archive& archive, Score& score) {
    archive(score.player, score.points, score.name);
}

auto bytes = apexnet::serialization::encode(Score{42, 7, "Player"});
if (bytes) {
    auto decoded = apexnet::serialization::decode<Score>(*bytes);
}
```

The serializer supports fixed-width integers, booleans, enums, IEEE floats,
strings, arrays, vectors, optionals, and nested objects with declared fields.
Integers are big-endian. Schema order defines the wire layout. Decode rejects
invalid booleans, truncated fields, and trailing data. Serializer limits are
1 MiB, 4,096 elements per vector, and 32 nested fields. Custom packets retain
the smaller registered payload limit.

## Tests and load checks

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/apexnet_load_test 16 10
```

The integration test starts an embedded server on an ephemeral loopback
port, connects authenticated SDK clients, observes snapshots, exchanges
custom requests and replies, rejects an unregistered packet, and shuts down.
The load runner takes a concurrent client count and replies per client. It
prints the completed exchanges and average application round-trip time.

The portable parser smoke target mutates a valid seed corpus. On a Clang
toolchain with libFuzzer, build the sanitizer target and optionally reuse the
generated corpus:

```sh
CC=clang CXX=clang++ cmake -S . -B build-fuzz -DAPEXNET_FUZZ_LIBFUZZER=ON
cmake --build build-fuzz --target apexnet_parser_smoke apexnet_parser_fuzz
./build-fuzz/apexnet_parser_smoke build-fuzz/corpus
./build-fuzz/apexnet_parser_fuzz build-fuzz/corpus -runs=20000 -max_len=4096
```

## Sample games

Set `APEXNET_KEY` to the same 64-digit hexadecimal key in all windows and run:

```sh
apexnet_games server grid 127.0.0.1 45000
apexnet_games client grid 127.0.0.1 45000
```

Open two clients. **Grid Duel** is two-player tic-tac-toe. Press **1–9** to
place a mark. **Counter Rush** starts with two to eight players and awards a
point when you press **Space**. Start it by replacing `grid` with `rush` in
both commands. The first player to ten wins. In either game, **R** starts a
new round after a finish and **Q** exits. The embedded server validates moves
and broadcasts serialized game state.

## Docker and GitHub Actions

```sh
docker build -t apexnet:local .
docker run --rm -p 45000:45000/udp -e APEXNET_KEY apexnet:local
```

Set `APEXNET_KEY` in the host environment before running the container. The
image runs as an unprivileged user and defaults to UDP port 45000. Override
the image command arguments for a different tick rate, bind address, or
capacity.

The [GitHub Actions workflow](.github/workflows/ci.yml) builds and tests on
Windows, Linux, and macOS, publishes SDK artifacts from successful builds,
and runs a sanitizer-backed parser job and a Docker smoke test. Pushing a
`v*` tag triggers publishing the verified dedicated image to GitHub Container
Registry with the repository's workflow token.
