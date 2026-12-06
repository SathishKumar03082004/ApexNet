"""ApexStudio data, local server control, capture, and load testing."""

from bisect import bisect_right
from collections import deque
from dataclasses import dataclass
import ipaddress
import json
import os
from pathlib import Path
import shlex
import sys
import threading
import time

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "bindings" / "python"))
import apexnet


def find_library():
    if os.environ.get("APEXNET_LIBRARY"):
        return os.environ["APEXNET_LIBRARY"]
    name = {"win32": "apexnet.dll", "darwin": "libapexnet.dylib"}.get(sys.platform, "libapexnet.so")
    bundle = getattr(sys, "_MEIPASS", None)
    if bundle and (Path(bundle) / name).is_file():
        return str(Path(bundle) / name)
    if getattr(sys, "frozen", False):
        return str(Path(__file__).resolve().parent / name)
    prefix = ROOT.parent.parent
    candidates = [
        ROOT / "build" / "sdk" / name, ROOT / "build" / name,
        ROOT / "build" / "Release" / name, ROOT / "build" / "Debug" / name,
        ROOT / "build" / "sdk-dist" / "bin" / name, ROOT / "build" / "sdk-dist" / "lib" / name,
        prefix / "bin" / name, prefix / "lib" / name, prefix / "lib64" / name,
    ]
    available = [path for path in candidates if path.is_file()]
    return str(max(available, key=lambda path: path.stat().st_mtime)) if available else None


@dataclass(frozen=True)
class Settings:
    address: str
    port: int
    tick_rate: int
    capacity: int
    bandwidth: int
    threads: int
    account: str
    key: str

    def verify(self):
        ipaddress.ip_address(self.address)
        if (len(self.key) != 64 or any(char not in "0123456789abcdefABCDEF" for char in self.key)):
            raise ValueError("Enter a 64-digit hex key, or generate one.")
        if not self.account:
            raise ValueError("Enter an account name.")

    @property
    def local_address(self):
        return {"0.0.0.0": "127.0.0.1", "::": "::1"}.get(self.address, self.address)


@dataclass(frozen=True)
class WirePacket:
    number: int
    time: float
    direction: str
    endpoint: str
    data: bytes

    @classmethod
    def decode(cls, number, raw):
        if len(raw) < 10 or raw[0] > 2 or len(raw) < 10 + raw[9]:
            return None
        end = 10 + raw[9]
        return cls(number, int.from_bytes(raw[1:9], "big") / 1_000_000,
                   ("RX", "TX", "DROP")[raw[0]], raw[10:end].decode("ascii", "replace"), raw[end:])

    @property
    def kind(self):
        if self.data.startswith(b"AS\x01") and len(self.data) > 27:
            return "Encrypted"
        return {b"AC": "Control", b"AQ": "Auth query", b"AK": "Auth challenge",
                b"AB": "Auth proof", b"AF": "Handshake status"}.get(self.data[:2], "Unknown")

    def details(self):
        lines = [
            f"{self.direction}   {self.endpoint}   {len(self.data)} bytes",
            f"{self.kind}  ·  {self.time:.6f} s after startup",
        ]
        if self.kind == "Encrypted":
            lines += [f"Authenticated wire counter  {int.from_bytes(self.data[3:11], 'big')}",
                      "The payload is ciphertext. The final 16 bytes are the authentication tag."]
        elif self.kind == "Control" and len(self.data) >= 4:
            lines += [f"Control message type  {self.data[3]}"]
        lines.append("")
        for offset in range(0, len(self.data), 16):
            chunk = self.data[offset:offset + 16]
            text = "".join(chr(byte) if 32 <= byte < 127 else "." for byte in chunk)
            lines.append(f"{offset:04x}  {chunk.hex(' '):47s}  {text}")
        return "\n".join(lines)


class Recording:
    FORMAT = "apexstudio-replay-v1"
    LIMIT = 64 * 1024 * 1024

    def __init__(self, path):
        self.file = Path(path).open("w", encoding="utf-8", newline="\n")
        self.written = self.file.write(json.dumps({"format": self.FORMAT}) + "\n")
        self.start = time.monotonic()
        self.count = 0

    def append(self, snapshot):
        frame = json.dumps({"at": round(time.monotonic() - self.start, 5), "state": snapshot},
                           separators=(",", ":"), allow_nan=False) + "\n"
        if self.written + len(frame) > self.LIMIT:
            raise ValueError("Recording reached the 64 MiB replay limit.")
        self.written += self.file.write(frame)
        self.count += 1
        if self.count % 5 == 0:
            self.file.flush()

    def close(self):
        self.file.close()


class Replay:
    def __init__(self, path):
        path = Path(path)
        if path.stat().st_size > Recording.LIMIT:
            raise ValueError("Replay exceeds the 64 MiB Studio limit.")
        self.times, self.frames = [], []
        with path.open(encoding="utf-8") as source:
            header = json.loads(source.readline())
            if not isinstance(header, dict) or header.get("format") != Recording.FORMAT:
                raise ValueError("This is not an ApexStudio replay.")
            for line in source:
                packet = json.loads(line)
                if not isinstance(packet, dict):
                    raise ValueError("Invalid replay frame.")
                at, state = packet.get("at"), packet.get("state")
                if (not isinstance(at, (int, float)) or not 0 <= at <= 7 * 86400 or
                        (self.times and at < self.times[-1]) or not isinstance(state, dict) or
                        not isinstance(state.get("entities"), list) or not isinstance(state.get("tick"), int)):
                    raise ValueError("Invalid replay frame.")
                for entity in state["entities"]:
                    if (not isinstance(entity, dict) or
                            any(not isinstance(entity.get(key), int) for key in ("id", "owner", "room", "type")) or
                            any(not isinstance(entity.get(key), (int, float)) or
                                not 0 <= entity[key] <= 65535 for key in ("x", "y"))):
                        raise ValueError("Invalid replay entity.")
                if not isinstance(state.get("players", []), list):
                    raise ValueError("Invalid replay player list.")
                self.times.append(at)
                self.frames.append(state)
        if not self.frames:
            raise ValueError("This replay has no frames.")

    @property
    def duration(self):
        return self.times[-1]

    def frame_at(self, seconds):
        return self.frames[max(0, bisect_right(self.times, seconds) - 1)]


class VirtualClients:
    def __init__(self, library, settings, port, count, seconds):
        self.cancel = threading.Event()
        self.progress = {"launched": 0, "connected": 0, "peak": 0, "snapshots": 0,
                         "elapsed": 0, "sent": 0, "received": 0, "error": "", "done": False}
        self.worker = threading.Thread(target=self._run, args=(library, settings, port, count, seconds),
                                       daemon=True)
        self.worker.start()

    def _run(self, library, settings, port, count, seconds):
        clients, previous_ticks = [], []
        start = next_client = time.monotonic()
        snapshots = peak = 0
        try:
            while not self.cancel.is_set() and (now := time.monotonic()) - start < seconds:
                if len(clients) < count and now >= next_client:
                    clients.append(apexnet.Client(settings.local_address, port, settings.account,
                                                  settings.key, library))
                    previous_ticks.append(0)
                    next_client = now + 0.22
                connected = sent = received = 0
                for i, client in enumerate(clients):
                    if client.pump() == apexnet.CONNECTED:
                        connected += 1
                        client.set_input((apexnet.RIGHT, apexnet.DOWN, apexnet.LEFT, apexnet.UP)
                                         [(int((now - start) * 2.2) + i) % 4])
                        tick = client.snapshot_tick
                        if tick and tick != previous_ticks[i]:
                            previous_ticks[i] = tick
                            snapshots += 1
                        stats = client.stats()
                        sent += stats.sent_bytes
                        received += stats.received_bytes
                peak = max(peak, connected)
                self.progress = {"launched": len(clients), "connected": connected, "peak": peak,
                                 "snapshots": snapshots, "elapsed": now - start, "sent": sent,
                                 "received": received, "error": "", "done": False}
                time.sleep(0.01)
        except (OSError, RuntimeError, ValueError) as error:
            self.progress = {**self.progress, "error": str(error)}
        finally:
            for client in clients:
                client.disconnect()
            until = time.monotonic() + .5
            while clients and time.monotonic() < until:
                for client in clients[:]:
                    try:
                        closed = client.pump() == apexnet.CLOSED
                    except RuntimeError:
                        closed = True
                    if closed:
                        client.close()
                        clients.remove(client)
                time.sleep(.01)
            for client in clients:
                client.close()
            self.progress = {**self.progress, "connected": 0, "done": True}


class Workspace:
    ACTIONS = {"kick": apexnet.KICK, "red": apexnet.RED, "blue": apexnet.BLUE,
               "spectate": apexnet.SPECTATE, "play": apexnet.PLAY}

    def __init__(self, library=None):
        self.library = library or find_library()
        self.server = None
        self.settings = None
        self.frame = {}
        self.history = deque(maxlen=150)
        self.packets = deque(maxlen=800)
        self.logs = deque(maxlen=400)
        self.sequence = 0
        self.recorder = None
        self.load = None
        self.trace_enabled = True
        self.simulation = (0, 0, 0)

    def log(self, message):
        self.logs.append((time.strftime("%H:%M:%S"), str(message)))

    @property
    def running(self):
        return self.server is not None and self.server.state == apexnet.SERVER_RUNNING

    def start(self, settings):
        settings.verify()
        if self.server:
            raise RuntimeError("Stop the current server first.")
        server = apexnet.Server(settings.address, settings.port, settings.account, settings.key,
                               settings.tick_rate, settings.capacity, settings.bandwidth,
                               settings.threads, self.library)
        try:
            server.observe(packets=self.trace_enabled)
            server.simulate(*self.simulation)
            server.start()
        except Exception:
            server.close()
            raise
        self.server, self.settings = server, settings
        self.frame = {}
        self.history.clear()
        self.packets.clear()
        self.log(f"Starting dedicated server on {settings.address}:{settings.port}")

    def stop(self):
        if self.load:
            self.load.cancel.set()
        if self.server:
            self.server.stop()
            self.poll()
            self.server.close()
            self.server = None
        self.stop_recording()
        self.frame = {}

    def poll(self):
        if not self.server:
            return
        for event in self.server.poll():
            if event.type == apexnet.STARTED:
                self.log(f"Server listening on {self.settings.address}:{self.server.port}")
            elif event.type == apexnet.STOPPED:
                self.log("Dedicated server stopped")
            elif event.type in (apexnet.ERROR, apexnet.LOG):
                self.log(event.data.decode("utf-8", "replace"))
            elif event.type in (apexnet.PEER_CONNECTED, apexnet.PEER_RECONNECTED, apexnet.PEER_DISCONNECTED):
                action = {apexnet.PEER_CONNECTED: "joined", apexnet.PEER_RECONNECTED: "reconnected",
                          apexnet.PEER_DISCONNECTED: "disconnected"}[event.type]
                self.log(f"Player {event.peer} {action}")
            elif event.type == apexnet.TELEMETRY:
                self.frame = json.loads(event.data)
                self.history.append(self.frame)
                if self.recorder:
                    try:
                        self.recorder.append(self.frame)
                    except (OSError, ValueError) as error:
                        self.log(error)
                        self.stop_recording()
            elif event.type == apexnet.TRACE:
                self.sequence += 1
                packet = WirePacket.decode(self.sequence, event.data)
                if packet:
                    self.packets.append(packet)

    def set_trace(self, enabled):
        self.trace_enabled = enabled
        if self.server:
            self.server.observe(packets=enabled)

    def simulate(self, latency, jitter, loss):
        if not (0 <= latency <= 1000 and 0 <= jitter <= 1000 and 0 <= loss <= 100):
            raise ValueError("Latency and jitter must be 0–1000 ms, and loss 0–100%.")
        if self.server:
            self.server.simulate(latency, jitter, loss)
        self.simulation = latency, jitter, loss
        self.log(f"Outbound simulation set to {latency} ms latency, {jitter} ms jitter, {loss}% loss")

    def admin(self, action, player):
        if not self.running or not self.server.admin(int(player), self.ACTIONS[action]):
            raise RuntimeError("The server could not queue that player action.")

    def command(self, line):
        args = shlex.split(line)
        if not args:
            return
        self.log(f"> {line}")
        name = args[0].lower()
        if name == "help" and len(args) == 1:
            self.log("status · players · kick ID · team ID red|blue · spectate ID · play ID · simulate LAT JIT LOSS · stop")
        elif name == "status" and len(args) == 1:
            self.log(f"Online · tick {self.frame.get('tick', 0)} · {len(self.frame.get('players', []))} players"
                     if self.running else "Server is offline")
        elif name == "players" and len(args) == 1:
            self.log(", ".join(str(p["id"]) for p in self.frame.get("players", [])) or "No connected players")
        elif name in ("kick", "spectate", "play") and len(args) == 2:
            self.admin(name, args[1])
        elif name == "team" and len(args) == 3 and args[2] in ("red", "blue"):
            self.admin(args[2], args[1])
        elif name == "simulate" and len(args) == 4:
            self.simulate(*(int(value) for value in args[1:]))
        elif name == "stop" and len(args) == 1:
            self.stop()
        else:
            raise ValueError("Unknown command or arguments. Enter help for commands.")

    def record(self, path):
        if not self.running or self.recorder:
            raise RuntimeError("Start a server and finish any current recording first.")
        self.recorder = Recording(path)
        self.log(f"Recording world state to {path}")

    def stop_recording(self):
        if self.recorder:
            recording, self.recorder = self.recorder, None
            recording.close()
            self.log(f"Saved {recording.count} world frames")

    def start_load(self, count, duration):
        if not self.running:
            raise RuntimeError("Start a local server before testing.")
        if self.load and not self.load.progress["done"]:
            raise RuntimeError("A load test is already running.")
        if not 1 <= count <= min(64, self.settings.capacity) or not 3 <= duration <= 120:
            raise ValueError("Choose 1–64 clients within server capacity and a 3–120 second test.")
        self.load = VirtualClients(self.library, self.settings, self.server.port, count, duration)
        self.log(f"Load test started with up to {count} virtual clients for {duration} seconds")
