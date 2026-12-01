#!/usr/bin/env python3
"""Run a receive-only MOEX test feed until an absolute Moscow deadline."""

import argparse
from datetime import datetime
import hashlib
import json
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from zoneinfo import ZoneInfo

MOSCOW = ZoneInfo("Europe/Moscow")
ROLES = ("incr-a", "incr-b", "snap-a", "snap-b")


def feeds(path, environment, stream):
    contents = path.read_bytes()
    root = ET.fromstring(contents)
    endpoints = {}

    def add(kind, leg, node):
        role = f"{kind}-{leg.lower()}"
        if leg not in ("A", "B") or role in endpoints:
            raise ValueError(f"unrecognized or duplicate feed {role}")
        group, port, source = (node.findtext(key) for key in ("ip", "port", "src-ip"))
        if not (group and port and source):
            raise ValueError(f"incomplete {role} endpoint")
        endpoints[role] = f"{group}:{port}@{source}"

    if environment in ("T0", "T1"):
        if root.get("type") != "Test" or stream not in ("FO-BOOK-20", "ORDERS-LOG"):
            raise ValueError("SPECTRA requires a test configuration and a SPECTRA stream")
        for conn in root.findall(f".//MarketDataGroup[@feedType='{stream}']/connections/connection"):
            kind = {"Incremental": "incr", "Snapshot": "snap"}.get(conn.findtext("type"))
            if kind and conn.findtext("protocol") == "UDP/IP":
                add(kind, conn.findtext("feed", ""), conn)
    else:
        expected = {"UAT": "TestFeed_current_version", "NEXT": "TestFeed_next_version"}[environment]
        if root.get("environment") != expected or stream not in ("equities-orders", "fx-orders"):
            raise ValueError("ASTS requires a matching test configuration and an ASTS stream")
        market = "FOND" if stream == "equities-orders" else "CURR"
        for tag, kind in (("OLR", "incr"), ("OLS", "snap")):
            for conn in root.findall(f"./channel[@id='{market}']/connections/connection[@id='{tag}']"):
                if conn.findtext("protocol") == "UDP/IP":
                    for feed in conn.findall("feed"):
                        add(kind, feed.get("id", ""), feed)
    if set(endpoints) != set(ROLES) or len(set(endpoints.values())) != 4:
        raise ValueError("expected four distinct incremental/snapshot A/B endpoints")
    return endpoints, hashlib.sha256(contents).hexdigest()


def command(args):
    spectra = args.env in ("T0", "T1")
    if spectra:
        path = args.spec_root / "test" / "fast" / f"templates{args.env}" / "cache" / "configuration.xml"
    else:
        path = args.spec_root / "prod" / "fast_asts" / "cache" / f"config_test_{args.env.lower()}.xml"
    endpoints, digest = feeds(path, args.env, args.stream)
    if bool(args.symbol) != bool(args.board) or (args.symbol and spectra):
        raise ValueError("an ASTS ladder needs both --symbol and --board")
    exe = "moex_fast_md_runner" if spectra else "moex_asts_md_runner"
    argv = [str((args.bin_dir / exe).resolve()), "--interface", args.interface, "--verify"]
    if spectra:
        argv.extend(["--orders-log"] if args.stream == "ORDERS-LOG" else ["--depth", "20"])
    else:
        argv.extend(["--market", "fond" if args.stream == "equities-orders" else "curr", "--kind", "orders"])
        if args.symbol:
            argv.extend(["--symbol", args.symbol, "--board", args.board, "--depth", "20"])
    for role in ROLES:
        argv.extend(["--" + role, endpoints[role]])
    return argv, path, digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--env", required=True, choices=["T0", "T1", "UAT", "NEXT"])
    parser.add_argument("--stream", required=True, choices=["FO-BOOK-20", "ORDERS-LOG", "equities-orders", "fx-orders"])
    parser.add_argument("--stop-msk", required=True, metavar="YYYY-MM-DDTHH:MM:SS")
    parser.add_argument("--interface", required=True, help="local multicast interface IPv4 address")
    parser.add_argument("--symbol")
    parser.add_argument("--board")
    parser.add_argument("--spec-root", type=Path, default=Path("spec-lock"))
    parser.add_argument("--bin-dir", type=Path, default=Path("build/apps"))
    parser.add_argument("--log-dir", type=Path, default=Path(".codex-tmp/fast-runs"))
    parser.add_argument("--dry-command", action="store_true", help="validate configuration and print argv without opening a socket")
    args = parser.parse_args()
    try:
        deadline = datetime.strptime(args.stop_msk, "%Y-%m-%dT%H:%M:%S").replace(tzinfo=MOSCOW)
        if deadline <= datetime.now(MOSCOW):
            raise ValueError("stop time has already passed")
        argv, config, digest = command(args)
    except (ValueError, KeyError, OSError, ET.ParseError) as error:
        parser.error(str(error))
    manifest = dict(environment=args.env, stream=args.stream, deadline=deadline.isoformat(),
                    config=str(config), config_sha256=digest, argv=argv)
    if Path(argv[0]).is_file():
        manifest["runner_sha256"] = hashlib.sha256(Path(argv[0]).read_bytes()).hexdigest()
    if args.dry_command:
        print(json.dumps(manifest, indent=2))
        return 0
    day = args.log_dir / datetime.now(MOSCOW).date().isoformat()
    day.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix=f"{args.env}-{args.stream}-", dir=day))
    print(directory.resolve(), flush=True)
    (directory / "command.json").write_text(json.dumps(manifest, indent=2) + "\n")
    interrupted = False

    def request_stop(signum, frame):
        nonlocal interrupted
        interrupted = True

    signal.signal(signal.SIGTERM, request_stop)
    signal.signal(signal.SIGINT, request_stop)
    result = {"verdict": "FAIL"}
    child = None
    deadline_reached = False
    log_path = directory / "runner.log"
    try:
        with log_path.open("w") as log:
            if interrupted or time.time() >= deadline.timestamp():
                raise ValueError("stop requested before launch")
            child = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                while child.poll() is None:
                    remaining = deadline.timestamp() - time.time()
                    if interrupted or remaining <= 0:
                        deadline_reached = remaining <= 0 and not interrupted
                        break
                    try:
                        child.wait(timeout=min(remaining, 0.25))
                    except subprocess.TimeoutExpired:
                        pass
            finally:
                if child.poll() is None:
                    child.terminate()  # SIGTERM only, including manual shutdown.
                child.wait()
        with log_path.open() as log:
            records = [json.loads(line[7:]) for line in log if line.startswith("RESULT ")]
        if len(records) != 1:
            raise ValueError("runner did not produce exactly one final receipt")
        if not isinstance(records[0], dict) or records[0].get("verdict") not in ("PASS", "FAIL"):
            raise ValueError("invalid runner receipt")
        result = records[0]
        if interrupted or not deadline_reached or child.returncode != 0:
            result["verdict"] = "FAIL"
    except (OSError, ValueError) as error:
        result.update(verdict="FAIL", error=str(error))
    result.update(interrupted=interrupted, deadline_reached=deadline_reached, finished=datetime.now(MOSCOW).isoformat())
    if child is not None:
        result["runner_exit"] = child.returncode
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(result["verdict"])
    return int(result["verdict"] != "PASS")


if __name__ == "__main__":
    sys.exit(main())
