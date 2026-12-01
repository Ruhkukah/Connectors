"""Both checkers must distinguish insufficient capture evidence from a damaged recording."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def main():
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "fixture.pcap"
        header = struct.pack("<IHHIIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1)
        for payload, expected in ((header, 3), (header + b"\x00", 1),
                                  (header + struct.pack("<IIII", 0, 0, 48, 48) + bytes(8), 1)):
            path.write_bytes(payload)
            for executable in sys.argv[1:]:
                result = subprocess.run([executable, str(path), "--incr", "239.255.81.1:21000",
                                         "--snap", "239.255.81.2:21001"], text=True, capture_output=True)
                assert result.returncode == expected, (executable, result.returncode, result.stdout, result.stderr)
                if expected == 3:
                    assert "PARTIAL" in result.stdout, result.stdout


if __name__ == "__main__":
    main()
