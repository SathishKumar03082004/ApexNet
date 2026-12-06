# ApexStudio

ApexStudio is a local desktop workspace for the ApexNet dedicated server.
It uses the shared ApexNet SDK and Python's Tk interface. The app does not
require a web server or third-party Python packages.

## Launch

Build ApexNet with the shared SDK enabled, then run:

```sh
cmake -S . -B build -DAPEXNET_BUILD_SHARED=ON
cmake --build build --config Release
python studio/apexstudio.py
```

On Windows, use your Python 3 installation. On Linux or macOS, use a Python
distribution with Tk support. The app finds standard build and SDK install
locations. For other layouts, pass `--library` and the native library path
or set `APEXNET_LIBRARY`. An installed SDK includes the app under
`share/apexnet/studio`. Pass `--start` to start immediately, and `--port 0`
to let the operating system choose a free UDP port.

## Develop and debug

1. Open **Server**, set the bind address, UDP port, tick rate, player capacity,
   and bandwidth, then select **Start server**. Studio generates a connection
   key if `APEXNET_KEY` is unset. Use **Copy key** to connect an external
   ApexNet client with the same account and key.
2. Open **Load Test** to connect virtual clients to this server. It reports
   peak connections, received snapshots, elapsed time, and traffic volume.
   A run supports up to 64 clients within the configured server capacity.
3. Use **Overview** for throughput, RTT, estimated loss, and measured tick rate.
   The **Players** table shows per-client statistics. Select a player to
   change team or role, or kick them.
4. Use **World** to inspect authoritative player and marker positions by room.
   In **Packets**, filter RX, TX, and simulated drops and inspect the wire
   bytes. Encrypted packets remain ciphertext. The table retains a bounded
   buffer, and the skipped counter reports when packet samples were discarded.
5. Use **Simulator** to apply outgoing latency, jitter, and loss. Changes take
   effect without restarting the server.
6. In **Replay**, select **Record** to save the inspected world and metrics as
   an `.apexreplay` file. Stop recording, then open that file to scrub or play
   it offline. A recording is capped at 64 MiB.

The **Console** shows server lifecycle, moderation results, and network
rejection messages. Supported commands include `start`, `stop`, `status`,
`players`, `kick ID`, `team ID red|blue`, `spectate ID`, `play ID`, and
`simulate LATENCY JITTER LOSS`. Commands operate on the embedded server.

## Checks

```sh
python -m unittest discover -s studio
```

Set `APEXSTUDIO_TEST_LIBRARY` to the built shared library to also run the
authenticated loopback test. It exercises server management, telemetry,
wire inspection, moderation, simulated network conditions, recordings,
and virtual clients.
