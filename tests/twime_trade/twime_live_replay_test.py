"""Verify the TEST session runner against a loopback SBE peer, including missing replay frames."""
import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time


def frame(template, fmt, *values):
    body = struct.pack("<" + fmt, *values)
    return struct.pack("<HHHH", len(body), template, 19781, 7) + body


def exercise(mode, next_seq, expected, reply, passed):
    with tempfile.TemporaryDirectory() as folder, socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        server.settimeout(4)
        login = Path(folder) / "login"
        login.write_text("TEST-LOCAL\n")
        login.chmod(0o600)
        profile = "twime_test_t0_recovery" if mode == "recovery" else "twime_test_t0"
        args = ["--replay-mode", mode] if mode else ["--retransmit-from", "1", "--retransmit-count", "5"]
        cmd = [sys.argv[1], "--scenario-id", "twime_live_test_session_heartbeat", "--hold-ms", "1050",
               "--keepalive-ms", "1000", "--endpoint-host", "127.0.0.1", "--endpoint-port",
               str(server.getsockname()[1]), "--external-test-endpoint-enabled", "true", "--armed-test-network",
               "--armed-test-session", "--credentials-source", "file", "--credentials-file", str(login),
               "--profile-id", profile, "--output-dir", folder, *args]
        seen = []
        with subprocess.Popen(cmd) as child:
            try:
                with server.accept()[0] as peer, peer.makefile("rb") as stream:
                    peer.settimeout(4)
                    while header := stream.read(8):
                        size, kind, schema, version = struct.unpack("<HHHH", header)
                        assert (schema, version) == (19781, 7)
                        body = stream.read(size)
                        if kind == 5000:
                            stamp, = struct.unpack_from("<Q", body)
                            peer.sendall(frame(5001, "QIQ", stamp, 1000, next_seq))
                        elif kind == 5006:
                            assert body == b"\xff" * 8
                            peer.sendall(frame(5006, "Q", next_seq))
                        elif kind == 5004:
                            stamp, first, count = struct.unpack("<QQI", body)
                            seen.append((first, count))
                            if reply != "silent":
                                data = frame(5005, "QQI", first, stamp + (reply == "wrong"), count)
                                for i in range(count - (reply == "short")):
                                    data += frame(7014, "QqiB", time.time_ns(), first + i, 1, 101)
                                peer.sendall(data)
                        elif kind == 5003:
                            peer.sendall(frame(5003, "B", 0))
                            break
                        else:
                            raise AssertionError(kind)
                code = child.wait(timeout=5)
            finally:
                if child.poll() is None:
                    child.kill()
        assert seen == expected and (code == 0) == passed, (mode, reply, seen, code)
        summary = json.loads(next(Path(folder).glob("*.summary.json")).read_text())
        assert (summary["replay_complete"] == "true") == passed
        if passed:
            assert (int(summary["replay_from"]), int(summary["replay_count"])) == expected[0]
            assert summary["final_state"] == "Terminated"


exercise("", 13, [(1, 5)], "short", False)
exercise("last-five", 13, [(8, 5)], "ok", True)
exercise("last-five", 5, [], "none", False)
exercise("last-five", 13, [(8, 5)], "silent", False)
exercise("last-five", 13, [(8, 5)], "wrong", False)
exercise("recovery", 1, [], "none", False)
exercise("recovery", 13, [(1, 12)], "ok", True)
exercise("recovery", 1010, [(1, 1000)], "ok", True)
