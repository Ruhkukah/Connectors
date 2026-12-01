"""Verify the absolute deadline, shutdown and receipts using an isolated child process."""
from datetime import datetime, timedelta
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from zoneinfo import ZoneInfo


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
            stop = datetime.now(ZoneInfo("Europe/Moscow")) + timedelta(seconds=seconds)
            done = subprocess.run([*argv, "--stop-msk", stop.strftime("%Y-%m-%dT%H:%M:%S")],
                                  capture_output=True, text=True, timeout=8)
            assert done.returncode == expected, done
            directory = Path(done.stdout.splitlines()[0])
            assert (directory / "command.json").is_file() and (directory / "runner.log").is_file()
            return json.loads((directory / "result.json").read_text())

        early = run('print(\'RESULT {"verdict":"PASS"}\')\n', 30, 1)
        assert not early["deadline_reached"] and early["runner_exit"] == 0
        malformed = run('print("RESULT null")\n', 30, 1)
        assert "invalid runner receipt" in malformed["error"]
        terminated = run("import signal, sys\n"
                         "def stop(*args):\n"
                         "    print('RESULT {\"verdict\":\"PASS\"}')\n"
                         "    sys.exit(0)\n"
                         "signal.signal(signal.SIGTERM, stop)\n"
                         "while True: signal.pause()\n", 3, 0)
        assert terminated["deadline_reached"] and not terminated["interrupted"] and terminated["runner_exit"] == 0
        config.write_text(config.read_text().replace('type="Test"', 'type="Production"'))
        assert subprocess.run([*argv, "--stop-msk", "2099-12-01T13:00:00", "--dry-command"],
                              capture_output=True).returncode == 2


if __name__ == "__main__":
    main()
