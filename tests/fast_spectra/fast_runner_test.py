"""Normal runner entry points with local-only A/B multicast and the repository FAST encoders."""
from collections import defaultdict
import json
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


def run(exe, options, traffic):
    # Four distinct ports also keep this test isolated on systems that bind INADDR_ANY.
    reservations = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in roles]
    for sock in reservations:
        sock.bind(("127.0.0.1", 0))
    destinations = [(f"239.255.84.{i + 1}", sock.getsockname()[1]) for i, sock in enumerate(reservations)]
    argv = [exe, *options, "--verify", "--seconds", "1", "--interface", "127.0.0.1"]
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
    status, result, output = run(exe, opts, traffic)
    assert status == 0 and result["verdict"] == "PASS" and result["first_sync_ms"] is not None, output
    assert result["final_sync_ms"] > 0 and result["snapshot_packets"] >= 0, output
    if exe == spectra:
        assert "42 synced bid 0.00000" in output and result["applied"] == 41, output
    else:
        assert "USD/CETS synced" in output and result["ladder_printed"] and result["watched_synced"], output
    status, result, output = run(exe, opts, [])
    assert status and result["verdict"] == "FAIL" and result["first_sync_ms"] is None, output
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
