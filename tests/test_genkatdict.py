# SPDX-License-Identifier: MIT
"""Focused regression test for scripts/genkatdict.py."""

import json
import subprocess
import sys
from pathlib import Path

LIBOQS_ROOT = Path(__file__).resolve().parent.parent
GENKATDICT = LIBOQS_ROOT / "scripts" / "genkatdict.py"


def test_genkatdict_writes_collected_kats_to_json(tmp_path):
    """Running genkatdict.py must write the collected .kat.sha256 values to kats.json."""
    # Fixtures as produced by scripts/genkatsha256.sh (hash only, no trailing newline).
    (tmp_path / "algo-a.kat.sha256").write_text("aaaa")
    (tmp_path / "algo-b.kat.sha256").write_text("bbbb")

    proc = subprocess.run(
        [sys.executable, str(GENKATDICT)],
        cwd=tmp_path,
        capture_output=True,
        text=True,
    )

    assert proc.returncode == 0, proc.stderr
    out = tmp_path / "kats.json"
    assert out.is_file()
    with out.open() as f:
        data = json.load(f)
    assert data == {"algo-a": "aaaa", "algo-b": "bbbb"}
