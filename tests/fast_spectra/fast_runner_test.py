"""Normal runner entry points with local-only A/B multicast and the repository FAST encoders."""
from collections import defaultdict
import json
import signal
import socket
import subprocess
import sys
import time

spectra, asts, packets_exe = sys.argv[1:]
packets = defaultdict(list)
for row in subprocess.check_output([packets_exe], text=True).splitlines():
    name, data = row.split()
    packets[name].append(bytes.fromhex(data))

roles = ("incr-a", "incr-b", "snap-a", "snap-b")


def run(exe, options, traffic, *, deadline=None, terminate_at=None):
    # Four distinct ports also keep this test isolated on systems that bind INADDR_ANY.
    reservations = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in roles]
    for sock in reservations:
        sock.bind(("127.0.0.1", 0))
    destinations = [(f"239.255.84.{i + 1}", sock.getsockname()[1]) for i, sock in enumerate(reservations)]
    limits = ["--seconds", "1"] if deadline is None else ["--stop-epoch", str(deadline), "--seconds", "4"]
    argv = [exe, *options, "--verify", *limits, "--interface", "127.0.0.1"]
    for role, (group, port) in zip(roles, destinations):
        argv.extend(["--" + role, f"{group}:{port}"])
    for sock in reservations:
        sock.close()
    with subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as child:
        startup = [child.stdout.readline() for _ in roles]
        assert all(line.startswith("socket ") for line in startup), startup
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
            sender.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
            sender.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
            sender.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 0)
            for targets, data in traffic:
                for index in targets:
                    sender.sendto(data, destinations[index])
                time.sleep(0.015)
        if terminate_at == "early":
            child.terminate()
        elif terminate_at == "deadline":
            # At the scheduled stop, both the launcher's SIGTERM and the child's deadline can be pending.
            child.send_signal(signal.SIGSTOP)
            try:
                time.sleep(max(0, deadline - time.time()))
                child.terminate()
            finally:
                child.send_signal(signal.SIGCONT)
        tail, _ = child.communicate(timeout=6)
    output = "".join(startup) + tail
    print(output, end="")
    lines = [line[7:] for line in tail.splitlines() if line.startswith("RESULT ")]
    assert len(lines) == 1, output
    result = json.loads(lines[0])
    assert all(v["rcvbuf"] > 0 for v in result["feeds"].values())
    return child.returncode, result, output


inc, snap = (0, 1), (2, 3)
spectra_traffic = [((2,), packets["spectra_snapshot"][0]), (inc, packets["spectra_reset"][0]),
                   (inc, packets["spectra_book"][0]), ((3,), packets["spectra_snapshot"][0])]
asts_traffic = [(inc, packets["asts_book"][0])]
for start, end in zip(packets["asts_cycle"], packets["asts_end"]):
    asts_traffic.extend([(snap, start), (snap, end)])

for exe, opts, traffic in [(spectra, ["--security-id", "42", "--depth", "20"], spectra_traffic),
                           (asts, ["--market", "curr", "--kind", "orders", "--symbol", "USD",
                                   "--board", "CETS", "--depth", "20"], asts_traffic)]:
    # Both bounds are set. Only the absolute deadline should expire during this run.
    deadline = int(time.time()) + 2
    status, result, output = run(exe, opts, traffic, deadline=deadline)
    assert result["stop_reason"] == "deadline" and time.time() >= deadline, output
    assert status == 0 and result["verdict"] == "PASS" and result["first_sync_ms"] is not None, output
    assert result["final_sync_ms"] > 0 and result["snapshot_packets"] >= 0, output
    assert result["book_synced_ms"] is not None and result["book_synced_ms"] <= result["first_sync_ms"], output
    if exe == spectra:
        assert "42 synced bid 0.00000" in output and result["applied"] == 41, output
    else:
        assert "USD/CETS synced" in output and result["ladder_printed"] and result["watched_synced"], output
    status, result, output = run(exe, opts, [])
    assert result["stop_reason"] == "seconds", output
    assert status and result["verdict"] == "FAIL" and result["first_sync_ms"] is None, output
    assert result["book_synced_ms"] is None, output
    status, result, output = run(exe, opts, [], deadline=int(time.time()) + 10, terminate_at="early")
    assert status and result["stop_reason"] == "signal", output
    status, result, output = run(exe, opts, [], deadline=int(time.time()) + 2, terminate_at="deadline")
    assert status and result["stop_reason"] == "deadline", output
    # Delayed exec after the deadline and invalid CLI values must fail before joining any group.
    for value in (str(int(time.time()) - 1), "0", "-1", "abc", "100000000000000000000"):
        args = [exe, *opts, "--incr-a", "239.255.84.1:12345", "--interface", "127.0.0.1", "--stop-epoch", value]
        rejected = subprocess.run(args, capture_output=True, timeout=2, text=True)
        assert rejected.returncode == 2 and "socket " not in rejected.stdout, rejected
# A quiet market: every book is built from snapshots and held, and both incremental legs
# carry only heartbeats. The run is IDLE (exit 3), not PASS, and not a plain FAIL.
idle = [(inc, packets["asts_idle"][0])]
for start, end in zip(packets["asts_cycle"], packets["asts_end"]):
    idle.extend([(snap, start), (snap, end)])
idle_opts = ["--market", "curr", "--kind", "orders", "--symbol", "USD", "--board", "CETS", "--depth", "20"]
status, result, output = run(asts, idle_opts, idle, deadline=int(time.time()) + 2)
assert status == 3 and result["verdict"] == "IDLE" and result["applied"] == 0, output
assert result["book_synced_ms"] is not None and result["first_sync_ms"] is None, output
assert result["all_four_legs"] and result["unsynced"] == 0 and result["watched_synced"], output
# Without the B incremental leg the same quiet run is a FAIL.
status, result, output = run(asts, idle_opts, [((0,), packets["asts_idle"][0])] + idle[1:],
                             deadline=int(time.time()) + 2)
assert status == 1 and result["verdict"] == "FAIL" and not result["all_four_legs"], output

status, result, output = run(spectra, [], [(snap, packets["spectra_snapshot"][0]),
                                           ((0,), packets["spectra_reset"][0]), ((0,), packets["spectra_book"][0])])
assert status and result["applied"] == 41 and not result["all_four_legs"], output

orders = [(snap, packets["spectra_snapshot"][0]), (inc, packets["spectra_reset"][0]),
          (inc, packets["spectra_order"][0])]
status, result, output = run(spectra, ["--orders-log"], orders)
assert status == 0 and result["applied"] == 1 and result["unknown_deletes"] == 0, output
status, result, output = run(spectra, ["--orders-log"], orders + [(inc, packets["spectra_unknown_delete"][0])])
assert status and result["verdict"] == "FAIL" and result["unknown_deletes"] == 1, output

# A corrupt B copy has the already-processed A sequence and would normally be deduplicated.
bad_b = [(snap, packets["spectra_snapshot"][0]), ((0,), packets["spectra_reset"][0]),
         ((0,), packets["spectra_book"][0]), ((1,), packets["spectra_book"][0][:-1])]
status, result, output = run(spectra, [], bad_b)
assert status and result["all_four_legs"] and result["invalid_first_incrementals"] == 1, output
