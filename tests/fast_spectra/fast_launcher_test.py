"""Verify the absolute deadline, shutdown and receipts using an isolated child process."""
from datetime import datetime, timedelta
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
from zoneinfo import ZoneInfo


MOSCOW = ZoneInfo("Europe/Moscow")

# The fixture implements the same absolute-deadline argument and receipt as the runners.
# Synchronize through files because a disconnected launcher's stdout is unavailable.
SIGNAL_RUNNER = """\
import json
import os
from pathlib import Path
import signal
import sys
import time

directory = Path(os.environ["FAST_FIXTURE_DIR"])
deadline = int(sys.argv[sys.argv.index("--stop-epoch") + 1])

def finish(reason):
    print("RESULT " + json.dumps({"verdict": "PASS", "stop_reason": reason}), flush=True)
    (directory / "finished").write_text(reason)
    sys.exit(0)

signal.signal(signal.SIGTERM, lambda *_: finish("signal"))
(directory / "pid.tmp").write_text(str(os.getpid()))
(directory / "pid.tmp").rename(directory / "pid")
while time.time() < deadline:
    if (directory / "exit_early").exists():
        finish("signal")
    time.sleep(0.01)
finish("deadline")
"""


def wait_for_text(path, timeout=5):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if path.exists():
            text = path.read_text()
            if text:
                return text
        time.sleep(0.01)
    raise AssertionError(f"fixture timed out waiting for {path}")


def check_disconnects(binary, argv, root):
    binary.write_text("#!" + sys.executable + "\n" + SIGNAL_RUNNER)
    binary.chmod(0o700)
    for case in ("hangup", "launcher_lost", "child_deadline", "child_early"):
        fixture = root / case
        fixture.mkdir()
        # A long deadline for hangup proves prompt shutdown. The other cases need
        # only a few seconds, including the deadline crossed while the launcher is stopped.
        epoch = int(time.time()) + (20 if case == "hangup" else 3)
        date = datetime.fromtimestamp(epoch, MOSCOW).strftime("%Y-%m-%dT%H:%M:%S")
        cmd = [*argv, "--stop-msk", date]
        preview = json.loads(subprocess.check_output([*cmd, "--dry-command"], text=True))
        assert preview["argv"].count("--stop-epoch") == 1
        assert preview["argv"][preview["argv"].index("--stop-epoch") + 1] == str(epoch)
        # Test signals go only to this fixture's launcher or child.
        launcher = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True,
                                    start_new_session=True, env={**os.environ, "FAST_FIXTURE_DIR": str(fixture)})
        try:
            wait_for_text(fixture / "pid")
            if case == "hangup":
                launcher.send_signal(signal.SIGHUP)
                assert wait_for_text(fixture / "finished") == "signal"
            elif case == "launcher_lost":
                # SIGUSR1 has its default, terminating disposition. The parent cannot run cleanup.
                launcher.send_signal(signal.SIGUSR1)
                assert launcher.wait(timeout=2) == -signal.SIGUSR1
                assert wait_for_text(fixture / "finished") == "deadline"
            else:
                launcher.send_signal(signal.SIGSTOP)
                if case == "child_early":
                    (fixture / "exit_early").touch()
                reason = wait_for_text(fixture / "finished")
                assert reason == ("deadline" if case == "child_deadline" else "signal"), reason
                time.sleep(max(0, epoch + 0.05 - time.time()))
                launcher.send_signal(signal.SIGCONT)
            output, _ = launcher.communicate(timeout=3)
            directory = Path(output.splitlines()[0])
            assert json.loads((directory / "command.json").read_text())["argv"] == preview["argv"]
            if case == "launcher_lost":
                receipt = (directory / "runner.log").read_text().splitlines()
                assert len(receipt) == 1 and json.loads(receipt[0].removeprefix("RESULT "))["stop_reason"] == "deadline"
                print("launcher_lost: isolated child exited at its absolute deadline")
                continue
            result = json.loads((directory / "result.json").read_text())
            assert result["interrupted"] == (case == "hangup"), result
            assert result["stop_signal"] == ("SIGHUP" if case == "hangup" else None), result
            assert result["deadline_reached"] == (case == "child_deadline"), result
            assert result["runner_exit"] == 0, result
            assert result["verdict"] == ("PASS" if case == "child_deadline" else "FAIL"), result
            assert launcher.returncode == (0 if case == "child_deadline" else 1)
            print(f"{case}: {result['verdict']}, child reason {result['stop_reason']}, launcher signal {result['stop_signal']}")
        finally:
            if launcher.poll() is None:
                launcher.send_signal(signal.SIGCONT)
                launcher.terminate()
                launcher.wait(timeout=3)
            if (fixture / "pid").exists() and not (fixture / "finished").exists():
                try:
                    os.kill(int((fixture / "pid").read_text()), signal.SIGTERM)
                except ProcessLookupError:
                    pass


def main():
    launcher = Path(sys.argv[1])
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        config = root / "test/fast/templatesT1/cache/configuration.xml"
        config.parent.mkdir(parents=True)
        connections = []
        for i, (kind, leg) in enumerate((("Incremental", "A"), ("Incremental", "B"),
                                          ("Snapshot", "A"), ("Snapshot", "B"))):
            connections.append(
                f"<connection><type>{kind}</type><feed>{leg}</feed><protocol>UDP/IP</protocol>"
                f"<ip>239.255.81.{i+1}</ip><port>{21000+i}</port><src-ip>127.0.0.1</src-ip></connection>")
        config.write_text('<configuration type="Test"><MarketDataGroup feedType="FO-BOOK-20"><connections>'
                          + "".join(connections) + "</connections></MarketDataGroup></configuration>")
        binary = root / "moex_fast_md_runner"
        argv = [sys.executable, str(launcher), "--env", "T1", "--stream", "FO-BOOK-20",
                "--interface", "127.0.0.1", "--spec-root", str(root), "--bin-dir", str(root),
                "--log-dir", str(root / "logs")]
        assert subprocess.run(argv, capture_output=True).returncode == 2
        assert subprocess.run([*argv, "--stop-msk", "2000-01-01T10:00:00"], capture_output=True).returncode == 2

        def run(body, seconds, expected):
            binary.write_text("#!" + sys.executable + "\n" + body)
            binary.chmod(0o700)
            stop = datetime.now(MOSCOW) + timedelta(seconds=seconds)
            done = subprocess.run([*argv, "--stop-msk", stop.strftime("%Y-%m-%dT%H:%M:%S")],
                                  capture_output=True, text=True, timeout=8)
            assert done.returncode == expected, done
            directory = Path(done.stdout.splitlines()[0])
            assert (directory / "command.json").is_file() and (directory / "runner.log").is_file()
            return json.loads((directory / "result.json").read_text())

        early = run('print(\'RESULT {"verdict":"PASS"}\')\n', 30, 1)
        assert not early["deadline_reached"] and early["runner_exit"] == 0
        premature = run('print(\'RESULT {"verdict":"PASS","stop_reason":"deadline"}\')\n', 30, 1)
        assert not premature["deadline_reached"] and premature["verdict"] == "FAIL"
        malformed = run('print("RESULT null")\n', 30, 1)
        assert "invalid runner receipt" in malformed["error"]
        unhashable = run('print(\'RESULT {"verdict":[]}\')\n', 30, 1)
        assert "invalid runner receipt" in unhashable["error"] and unhashable["verdict"] == "FAIL"
        terminated = run("import json, signal, sys, time\n"
                         "deadline = int(sys.argv[sys.argv.index('--stop-epoch') + 1])\n"
                         "def stop(*args):\n"
                         "    reason = 'deadline' if time.time() >= deadline else 'signal'\n"
                         "    print('RESULT ' + json.dumps({'verdict': 'PASS', 'stop_reason': reason}))\n"
                         "    sys.exit(0)\n"
                         "signal.signal(signal.SIGTERM, stop)\n"
                         "while True: signal.pause()\n", 3, 0)
        assert terminated["deadline_reached"] and not terminated["interrupted"] and terminated["runner_exit"] == 0
        assert terminated["stop_reason"] == "deadline" and terminated["verdict"] == "PASS"
        # IDLE counts only with the runner's matching exit status at the deadline.
        def deadline_runner(verdict, status):
            return ("import json, signal, sys, time\n"
                    "deadline = int(sys.argv[sys.argv.index('--stop-epoch') + 1])\n"
                    "def stop(*args):\n"
                    "    reason = 'deadline' if time.time() >= deadline else 'signal'\n"
                    f"    print('RESULT ' + json.dumps({{'verdict': '{verdict}', 'stop_reason': reason}}))\n"
                    f"    sys.exit({status})\n"
                    "signal.signal(signal.SIGTERM, stop)\n"
                    "while True: signal.pause()\n")
        idle = run(deadline_runner("IDLE", 3), 3, 3)
        assert idle["verdict"] == "IDLE" and idle["deadline_reached"] and idle["runner_exit"] == 3
        mismatched = run(deadline_runner("IDLE", 0), 3, 1)
        assert mismatched["verdict"] == "FAIL" and mismatched["runner_exit"] == 0
        early_idle = run('import sys\nprint(\'RESULT {"verdict":"IDLE","stop_reason":"deadline"}\')\nsys.exit(3)\n', 30, 1)
        assert early_idle["verdict"] == "FAIL" and not early_idle["deadline_reached"]
        check_disconnects(binary, argv, root)
        config.write_text(config.read_text().replace('type="Test"', 'type="Production"'))
        assert subprocess.run([*argv, "--stop-msk", "2099-12-01T13:00:00", "--dry-command"],
                              capture_output=True).returncode == 2


if __name__ == "__main__":
    main()
