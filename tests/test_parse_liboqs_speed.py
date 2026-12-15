# SPDX-License-Identifier: MIT

import json
import subprocess
import sys
from pathlib import Path

import pytest


@pytest.mark.parametrize("header,unit", [
    ("CPU cycles: mean", "cycles"),
    ("High-prec time (ns): mean", "ns"),
])
def test_speed_json_units(tmp_path, header, unit):
    script = Path(__file__).resolve().parents[1] / "scripts" / "parse_liboqs_speed.py"
    log = tmp_path / "speed.log"
    log.write_text(f"""Configuration info
==================
Compiler: clang

Speed test
==========
Started at 2026-01-01 00:00:00
Operation | Iterations | Total time (s) | Time (us): mean | pop. stdev | {header} | pop. stdev
----------|-----------:|---------------:|----------------:|-----------:|--------------------------:|-----------:
ML-KEM-768 |         |     |     |   |      |
keygen     | 1000000 | 1.0 | 1.0 | 0 | 1000 | 0
encaps     |  500000 | 1.0 | 2.0 | 0 | 2000 | 0
decaps     |  250000 | 1.0 | 4.0 | 0 | 4000 | 0
Ended at 2026-01-01 00:00:03
""")
    subprocess.run(
        [sys.executable, str(script), log.name, "--algorithm", "ML-KEM-768"],
        cwd=tmp_path, check=True,
    )
    rows = json.loads((tmp_path / "ML-KEM-768_formatted.json").read_text())
    assert [(row["name"], row["value"], row["unit"]) for row in rows] == [
        ("ML-KEM-768 keygen", 1000, unit),
        ("ML-KEM-768 encaps", 2000, unit),
        ("ML-KEM-768 decaps", 4000, unit),
    ]
