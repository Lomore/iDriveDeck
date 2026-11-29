#!/usr/bin/env python3
"""Offline BM3 CLI regression test. Never connects to a vehicle."""

from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]

if len(sys.argv) > 2:
    raise SystemExit("Usage: test_bm3_offline_cli.py [recorded-response.bin]")

marker = bytearray(255)
marker[9:9+31] = b"#MEVD17.2.G________#C1#DST#BM3_"
marker[104:104+12] = b"~|~________#"
marker[124:124+9] = b"#500_S55_"
prefix = bytes.fromhex("71 01 02 05 FF")
valid = prefix + bytes(marker)
assert len(marker) == 255 and len(valid) == 260

with tempfile.TemporaryDirectory(prefix="bm3-cli-test-") as temp:
    exe = Path(temp) / "bm3_offline_worker"

    subprocess.run([
        "gcc", "-std=c11",
        "-ffunction-sections", "-fdata-sections",
        "-Isource/native/src/common",
        "-Wl,--gc-sections",
        "source/native/src/workers/bootmod3_suite_worker.c",
        "source/tests/bm3_no_network_stubs.c",
        "-o", str(exe),
    ], cwd=ROOT, check=True)

    count = 0

    def check(label, payload, code, expected):
        global count

        result = subprocess.run(
            [str(exe), "--identify-recorded"],
            input=payload,
            capture_output=True,
            timeout=5
        )

        output = result.stdout.decode(errors="replace")
        errors = result.stderr.decode(errors="replace")

        assert result.returncode == code, (label, result.returncode, errors)
        assert expected in output, (label, output)
        assert not errors, (label, errors)

        count += 1
        print(f"PASS {count}: {label}")

    detected = "Control profile unverified"
    rejected = "No control profile authorised"

    check("Valid S55 signature", valid, 0, detected)
    check("Truncated response", valid[:-1], 1, rejected)
    check("Oversized response", valid + b"\x00", 1, rejected)
    check("Empty response", b"", 1, rejected)

    altered = bytearray(valid)
    altered[0] = 0x70
    check("Invalid UDS header", altered, 1, rejected)

    altered = bytearray(valid)
    altered[5 + 124] = ord("X")
    check("Invalid S55 signature", altered, 1, rejected)

    mg1 = bytearray(255)
    mg1[:4] = b"BM3_"
    mg1[68:68+19] = b"~|~_#F4C900001ABCDE"
    assert len(mg1) == 255
    check("MG1 marker not misidentified as S55",
          prefix + mg1, 1, rejected)

    if len(sys.argv) == 2:
        captured = Path(sys.argv[1]).read_bytes()
        assert len(captured) == 260, "Capture must contain 260 UDS bytes"
        check("Genuine recorded S55 response", captured, 0, detected)

    print(f"ALL {count} OFFLINE COMMAND-LINE TESTS PASSED")
