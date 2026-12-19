# SPDX-License-Identifier: MIT
"""Tests that CMake configuration options are honoured.

These tests only run the CMake configuration step (no compilation) against a
throwaway build directory and inspect the generated `compile_commands.json`.
A minimal algorithm set is selected to keep the configuration cheap.
"""

import json
import os
import platform
import re
import shutil
import subprocess

import pytest

LIBOQS_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

# `-fPIC` is a GCC/Clang spelling; MSVC has no equivalent flag and always
# generates position independent code.
pytestmark = pytest.mark.skipif(
    platform.system() == "Windows" or shutil.which("cmake") is None,
    reason="requires cmake and a GCC/Clang-style compiler driver",
)

# Configure a single KEM and no test targets: the position independent code
# setting is global, so one algorithm exercises it just as well as all of them.
COMMON_ARGS = [
    "-GNinja",
    "-DOQS_USE_OPENSSL=OFF",
    "-DOQS_BUILD_ONLY_LIB=ON",
]

# Prefix of the configure-time warning emitted for an OQS_MINIMAL_BUILD entry
# that ends up enabling no algorithm at all.
MINIMAL_BUILD_WARNING = (
    "OQS_MINIMAL_BUILD requested identifier(s) that enabled no algorithm"
)


def configure(build_dir, *args, minimal_build="KEM_ml_kem_512"):
    """Run `cmake` and return (stdout+stderr, compile_commands entries)."""
    command = ["cmake", "-S", LIBOQS_ROOT, "-B", str(build_dir), *COMMON_ARGS]
    command.append("-DOQS_MINIMAL_BUILD=" + minimal_build)
    command.extend(args)
    result = subprocess.run(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        universal_newlines=True,
    )
    assert result.returncode == 0, result.stdout
    with open(os.path.join(str(build_dir), "compile_commands.json")) as f:
        entries = json.load(f)
    assert entries, "no compile commands were generated"
    return result.stdout, entries


def pic_entries(entries):
    return [e for e in entries if "-fPIC" in e["command"]]



def read_config(build_dir):
    path = os.path.join(str(build_dir), "include", "oqs", "oqsconfig.h")
    with open(path, "rb") as f:
        return f.read()


def enabled_identifiers(tmp_path):
    """Return a real KEM/SIG/family/stateful id from an all-enabled configure."""
    reference = tmp_path / "reference"
    configure(reference, minimal_build="")
    config = read_config(reference).decode()
    kems = sorted(
        name
        for name in re.findall(r"^#define OQS_ENABLE_KEM_([a-z][a-z0-9_]*) 1$", config, re.M)
        if not name.endswith("_aarch64")
    )
    sigs = sorted(
        name
        for name in re.findall(r"^#define OQS_ENABLE_SIG_([a-z][a-z0-9_]*) 1$", config, re.M)
        if not name.endswith("_aarch64")
    )
    families = re.findall(
        r"^#define OQS_ENABLE_(KEM|SIG)_([A-Z][A-Z0-9_]*) 1$", config, re.M
    )
    sig_family = next(
        f"SIG_{name.lower()}" for kind, name in families if kind == "SIG"
    )
    with open(os.path.join(LIBOQS_ROOT, "src", "sig_stfl", "sig_stfl.h")) as f:
        stfl_header = f.read()
    stateful = re.search(
        r"^#define OQS_SIG_STFL_alg_([a-z0-9_]+) ", stfl_header, re.M
    ).group(1)
    return {
        "kem": "KEM_" + kems[0],
        "sig": "SIG_" + sigs[0],
        "sig_family": sig_family,
        "stateful": "SIG_STFL_" + stateful,
        "stateful_flag": "-DOQS_ENABLE_SIG_STFL_"
        + ("LMS" if stateful.startswith("lms_") else "XMSS")
        + "=ON",
    }


def test_position_independent_code_on_by_default(tmp_path):
    """Without an explicit setting, liboqs is built as position independent code."""
    _, entries = configure(tmp_path / "build", "-DBUILD_SHARED_LIBS=OFF")
    assert len(pic_entries(entries)) == len(entries)


def test_position_independent_code_can_be_disabled(tmp_path):
    """A static build honours CMAKE_POSITION_INDEPENDENT_CODE=OFF."""
    _, entries = configure(
        tmp_path / "build",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DCMAKE_POSITION_INDEPENDENT_CODE=OFF",
    )
    assert pic_entries(entries) == []


def test_position_independent_code_can_be_disabled_in_toolchain_file(tmp_path):
    """A toolchain file setting CMAKE_POSITION_INDEPENDENT_CODE=OFF is honoured."""
    toolchain = tmp_path / "toolchain.cmake"
    toolchain.write_text("set(CMAKE_POSITION_INDEPENDENT_CODE OFF)\n")
    _, entries = configure(
        tmp_path / "build",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DCMAKE_TOOLCHAIN_FILE=" + str(toolchain),
    )
    assert pic_entries(entries) == []


def test_position_independent_code_kept_for_shared_builds(tmp_path):
    """Disabling it for a shared build is refused, with a warning.

    liboqs is assembled from OBJECT libraries, which do not inherit the implicit
    position independent code setting of the shared `oqs` target, so honouring
    OFF here would produce a shared library from non-PIC objects.
    """
    output, entries = configure(
        tmp_path / "build",
        "-DBUILD_SHARED_LIBS=ON",
        "-DCMAKE_POSITION_INDEPENDENT_CODE=OFF",
    )
    assert len(pic_entries(entries)) == len(entries)
    # CMake hard-wraps warning text, so compare against whitespace-collapsed output.
    assert "not supported together with BUILD_SHARED_LIBS=ON" in " ".join(output.split())


def collapsed(output):
    """Collapse CMake's hard-wrapped output into single-spaced lines."""
    return " ".join(output.split())


def test_minimal_build_unknown_identifier_warns(tmp_path):
    """A typo in OQS_MINIMAL_BUILD is reported instead of silently ignored."""
    output, _ = configure(tmp_path / "build", minimal_build="KEM_ml_kem_999")
    output = collapsed(output)
    assert MINIMAL_BUILD_WARNING in output
    assert "KEM_ml_kem_999" in output


def test_minimal_build_stateful_identifier_without_family_warns(tmp_path):
    """A stateful algorithm without its family switch enables nothing, and warns."""
    output, _ = configure(
        tmp_path / "build", minimal_build="SIG_STFL_xmss_sha256_h10"
    )
    output = collapsed(output)
    assert MINIMAL_BUILD_WARNING in output
    assert "SIG_STFL_xmss_sha256_h10" in output


def test_minimal_build_valid_identifiers_do_not_warn(tmp_path):
    """Valid exact, family, list, and stateful identifiers do not warn."""
    ids = enabled_identifiers(tmp_path)
    cases = [
        ("exact-kem", ids["kem"], ()),
        ("list", ids["kem"] + ";" + ids["sig"], ()),
        ("exact-sig", ids["sig"], ()),
        ("family", ids["sig_family"], ()),
        ("stateful", ids["stateful"], (ids["stateful_flag"],)),
    ]
    for name, minimal_build, extra_args in cases:
        output, _ = configure(
            tmp_path / name, *extra_args, minimal_build=minimal_build
        )
        assert MINIMAL_BUILD_WARNING not in collapsed(output), name


def test_minimal_build_warning_does_not_change_generated_config(tmp_path):
    """Reporting an unmatched identifier leaves oqsconfig.h byte-identical."""
    ids = enabled_identifiers(tmp_path)
    valid_dir = tmp_path / "valid"
    typo_dir = tmp_path / "typo"
    configure(valid_dir, minimal_build=ids["kem"])
    output, _ = configure(
        typo_dir, minimal_build=ids["kem"] + ";KEM_nonexistent_999"
    )
    assert MINIMAL_BUILD_WARNING in collapsed(output)
    assert read_config(valid_dir) == read_config(typo_dir)
