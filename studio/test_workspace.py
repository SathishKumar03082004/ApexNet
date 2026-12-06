import os
from pathlib import Path
import secrets
import tempfile
import time
import unittest

from workspace import Recording, Replay, Settings, WirePacket, Workspace, apexnet


class StudioFormats(unittest.TestCase):
    def test_trace(self):
        wire = b"AS\x01" + (17).to_bytes(8, "big") + bytes(17)
        endpoint = b"[::1]:45000"
        packet = WirePacket.decode(1, b"\x01" + (2000).to_bytes(8, "big") +
                                   bytes([len(endpoint)]) + endpoint + wire)
        self.assertEqual((packet.direction, packet.kind, packet.data), ("TX", "Encrypted", wire))
        self.assertIn("counter  17", packet.details())
        self.assertIsNone(WirePacket.decode(0, bytes(9)))

    def test_recording_and_seek(self):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / "test.apexreplay"
            recording = Recording(path)
            recording.append({"tick": 1, "entities": []})
            time.sleep(.015)
            recording.append({"tick": 2, "entities": []})
            recording.close()
            replay = Replay(path)
            self.assertEqual(replay.frame_at(0)["tick"], 1)
            self.assertEqual(replay.frame_at(replay.duration)["tick"], 2)
            path.write_text('{"format":"apexstudio-replay-v1"}\n{"at":0,"state":{"tick":2,"entities":[{}]}}\n',
                            encoding="utf-8")
            with self.assertRaises(ValueError):
                Replay(path)


@unittest.skipUnless(os.environ.get("APEXSTUDIO_TEST_LIBRARY"), "native loopback test is opt-in")
class StudioServer(unittest.TestCase):
    def test_observation_simulation_controls_and_load(self):
        library = os.environ["APEXSTUDIO_TEST_LIBRARY"]
        workspace = Workspace(library)
        settings = Settings("127.0.0.1", 0, 30, 8, 128, 2, "player", secrets.token_hex(32))
        client = None

        def until(predicate, timeout=4):
            end = time.monotonic() + timeout
            while time.monotonic() < end:
                workspace.poll()
                if client:
                    client.pump()
                if predicate():
                    return
                time.sleep(.01)
            self.fail(f"Timed out with state {workspace.frame}, console {list(workspace.logs)}")

        try:
            workspace.start(settings)
            until(lambda: workspace.running and workspace.server.port)
            client = apexnet.Client(settings.address, workspace.server.port, settings.account, settings.key, library)
            client.set_input(apexnet.RIGHT)
            until(lambda: workspace.frame.get("players") and workspace.frame.get("entities"))
            player = workspace.frame["players"][0]["id"]
            until(lambda: workspace.frame["entities"][0]["x"] > 420)
            self.assertTrue(any(packet.kind == "Encrypted" for packet in workspace.packets))
            self.assertTrue(workspace.frame["up"] > 0 and workspace.frame["down"] > 0)

            workspace.command(f"team {player} blue")
            until(lambda: workspace.frame["players"][0]["team"] == "Blue")
            workspace.admin("spectate", player)
            until(lambda: workspace.frame["players"][0]["role"] == "Spectator")
            self.assertEqual(workspace.frame["entities"], [])
            workspace.admin("play", player)
            until(lambda: workspace.frame.get("entities"))

            with tempfile.TemporaryDirectory() as root:
                path = Path(root) / "live.apexreplay"
                workspace.record(path)
                workspace.simulate(90, 20, 0)
                until(lambda: client.stats().rtt_ms > 55)
                before = workspace.frame["drops"]
                workspace.simulate(0, 0, 100)
                until(lambda: workspace.frame["drops"] > before)
                workspace.simulate(0, 0, 0)
                until(lambda: workspace.recorder.count >= 3)
                workspace.stop_recording()
                replay = Replay(path)
                self.assertGreaterEqual(len(replay.frames), 3)
                self.assertEqual(replay.frame_at(replay.duration)["entities"][0]["id"], player)

            workspace.admin("kick", player)
            until(lambda: not workspace.frame.get("players") and client.pump() == apexnet.CLOSED)
            client.close()
            client = None
            workspace.start_load(3, 3)
            until(lambda: workspace.load.progress.get("done"), 6)
            self.assertEqual(workspace.load.progress["peak"], 3)
            self.assertGreater(workspace.load.progress["snapshots"], 0)
        finally:
            if client:
                client.close()
            workspace.stop()


if __name__ == "__main__":
    unittest.main()
