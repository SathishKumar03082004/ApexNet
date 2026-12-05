# ApexNet

A C++17 networking prototype for a 2D multiplayer game. The Windows demo uses
IPv4 UDP and an authoritative server. Clients send movement intent and the server
advances player positions and broadcasts the resulting state 20 times per second.

## Build and run

With MinGW GCC and CMake on Windows, run these commands from the project folder.

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
.\build\apexnet.exe server
```

Open a second PowerShell window in the same folder and launch a client.

```powershell
.\build\apexnet.exe client
```

Open a third window and run the same client command to see both players. Press
W, A, S, or D to set movement direction, Space to stop, and Q to quit. A star
marks your own player in the snapshot output. To run a scripted client that
moves right for three seconds, use the following command.

```powershell
.\build\apexnet.exe client 127.0.0.1 45000 3 2
```

The server binds to loopback on port 45000 by default. On a trusted LAN, pass the
server's LAN IPv4 address as the second server argument after the port, and use
that same IP and port in your clients. The prototype has no authentication or
encryption. Keep it on loopback or a trusted LAN.

## Wire format

All multi-byte integers are unsigned and big-endian. Each datagram starts with
the two ASCII bytes `AN`, version byte `1`, and a one-byte message type.

| Type | Payload after the four-byte header |
| --- | --- |
| 1 — Input | 32-bit sequence, 8-bit movement mask (left = 1, right = 2, up = 4, down = 8) |
| 2 — Snapshot | 32-bit server tick, 32-bit recipient player ID, 8-bit player count, then one record per player |

A player record holds a 32-bit ID and two 16-bit coordinates in pixels, X then Y.
The first valid input from a new UDP endpoint creates a player if the server has
room. The snapshot identifies the recipient and contains every active player.
The server accepts up to 32 players, stops applying stale input after 250 ms,
and removes the peer after five seconds without newer input. Inputs and snapshots
supersede earlier packets, so they use no retransmission. Sequence and tick
comparisons handle normal 32-bit wraparound.

To integrate a game, include `apexnet.hpp` for the packet codec. Send the current
movement mask with an increasing sequence, then use each newer snapshot to
update entities by player ID. The demo simulation in `main.cpp` uses a fixed
800×600 arena. A game server can replace that simulation with its own tick logic.
