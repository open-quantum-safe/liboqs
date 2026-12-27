# SPDX-License-Identifier: MIT
"""Tests for the upstream implementation importer."""

import os
import sys

LIBOQS_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
COPY_SCRIPT_DIR = os.path.join(LIBOQS_ROOT, "scripts", "copy_from_upstream")
sys.path.insert(0, COPY_SCRIPT_DIR)

from upstream_platforms import normalize_platform  # noqa: E402


def test_normalize_arm_platform_flags():
    platform = {
        "architecture": "arm_8",
        "required_flags": ["asimd", "aes", "sha3"],
    }

    assert normalize_platform(platform) == {
        "architecture": "ARM64_V8",
        "required_flags": ["arm_neon", "arm_aes", "arm_sha3"],
    }
