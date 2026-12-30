# SPDX-License-Identifier: MIT
"""Tests for the ML-DSA keypair, sign and verify build options.

Each test configures and builds liboqs with all six ML-DSA variants in a
throwaway build directory, then checks for every variant that:

  * `oqsconfig.h` defines exactly the enabled operations,
  * the library exposes the wrapper of the enabled operations only,
  * the enabled operations work and the disabled ones fail cleanly through
    the generic `OQS_SIG_*` API.

The functional check runs the `test_ml_dsa_options` program, which is built
from `tests/test_ml_dsa_options.c` by the normal liboqs build. The verify-only
build checks a signature that the default build made, because its own keypair
and sign wrappers are compiled out.
"""

import os
import platform
import re
import shutil

import helpers
import pytest

LIBOQS_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

pytestmark = pytest.mark.skipif(
    platform.system() == "Windows" or shutil.which("cmake") is None or shutil.which("nm") is None,
    reason="requires cmake, nm and a GCC/Clang-style compiler driver",
)

OPS = ("KEYPAIR", "SIGN", "VERIFY")

# liboqs names of the ML-DSA variants, and their OQS_MINIMAL_BUILD keys.
ALGS = {
    "ML-DSA-44": "ml_dsa_44",
    "ML-DSA-65": "ml_dsa_65",
    "ML-DSA-87": "ml_dsa_87",
    "ML-DSA-44-extmu": "ml_dsa_44_extmu",
    "ML-DSA-65-extmu": "ml_dsa_65_extmu",
    "ML-DSA-87-extmu": "ml_dsa_87_extmu",
}


def oqs_symbol(key, op):
    """Public liboqs wrapper symbol of one operation of one variant.

    A disabled operation's wrapper is compiled out, so its symbol is absent
    from the library.
    """
    return "OQS_SIG_%s_%s" % (key, op.lower())

COMMON_ARGS = [
    "-GNinja" if shutil.which("ninja") else "-GUnix Makefiles",
    "-DOQS_USE_OPENSSL=OFF",
    # All ML-DSA variants. example_sig, which uses ML-DSA-65, is built too.
    "-DOQS_MINIMAL_BUILD=" + ";".join("SIG_" + key for key in ALGS.values()),
    "-DCMAKE_BUILD_TYPE=Release",
]

APP_TARGET = "test_ml_dsa_options"
# Other programs that call ML-DSA functions directly. They must still compile
# when some operations are disabled.
EXTRA_TARGETS = ["example_sig"]


def configure(build_dir, *args):
    helpers.run_subprocess(["cmake", "-S", LIBOQS_ROOT, "-B", str(build_dir), *COMMON_ARGS, *args])


def build(tmp_path, enabled):
    """Build liboqs and the test program with the given operations enabled."""
    build_dir = tmp_path / ("build_" + ("_".join(enabled) or "none"))
    args = ["-DOQS_ENABLE_SIG_ML_DSA_%s=%s" % (op, "ON" if op in enabled else "OFF") for op in OPS]
    configure(build_dir, *args)
    helpers.run_subprocess(["cmake", "--build", str(build_dir), "--target", APP_TARGET, *EXTRA_TARGETS, "--parallel"])
    return build_dir


def app_path(build_dir):
    return str(build_dir / "tests" / APP_TARGET)


def defined_symbols(build_dir):
    output = helpers.run_subprocess(["nm", "-g", str(build_dir / "lib" / "liboqs.a")])
    # Defined text symbols only, with the leading underscore of Mach-O removed.
    return {m.group(1) for m in re.finditer(r"^[0-9a-fA-F]+ T _?(\S+)$", output, re.MULTILINE)}


@pytest.fixture(scope="module")
def reference(tmp_path_factory):
    """For each variant, a key pair and a signature made by a build that has all operations."""
    tmp_path = tmp_path_factory.mktemp("ml_dsa_reference")
    build_dir = build(tmp_path, OPS)
    files = {}
    for alg in ALGS:
        files[alg] = [str(tmp_path / ("%s.%s" % (alg, name))) for name in ("pk", "sk", "sig")]
        helpers.run_subprocess([app_path(build_dir), "gen", alg, *files[alg]])
    return files


def test_options_on_by_default(tmp_path):
    """Without explicit settings, all three operations stay enabled in a minimal build."""
    build_dir = tmp_path / "build_default"
    configure(build_dir)
    with open(str(build_dir / "CMakeCache.txt")) as f:
        cache = f.read()
    config = (build_dir / "include" / "oqs" / "oqsconfig.h").read_text()
    for op in OPS:
        assert "OQS_ENABLE_SIG_ML_DSA_%s:BOOL=ON" % op in cache
        assert "#define OQS_ENABLE_SIG_ML_DSA_%s 1" % op in config


def test_options_off_without_ml_dsa(tmp_path):
    """A build without ML-DSA does not define the per-operation macros."""
    build_dir = tmp_path / "build_no_ml_dsa"
    helpers.run_subprocess(["cmake", "-S", LIBOQS_ROOT, "-B", str(build_dir), COMMON_ARGS[0],
                            "-DOQS_USE_OPENSSL=OFF", "-DOQS_MINIMAL_BUILD=KEM_ml_kem_768"])
    config = (build_dir / "include" / "oqs" / "oqsconfig.h").read_text()
    for op in OPS:
        assert "#define OQS_ENABLE_SIG_ML_DSA_%s" % op not in config, op


@pytest.mark.parametrize("enabled", [
    ("KEYPAIR", "SIGN", "VERIFY"),
    ("SIGN", "VERIFY"),
    ("KEYPAIR", "VERIFY"),
    ("KEYPAIR", "SIGN"),
    ("VERIFY",),
], ids=lambda e: "+".join(e))
def test_ml_dsa_operations(tmp_path, reference, enabled):
    build_dir = build(tmp_path, enabled)

    config = (build_dir / "include" / "oqs" / "oqsconfig.h").read_text()
    symbols = defined_symbols(build_dir)
    for op in OPS:
        on = op in enabled
        assert ("#define OQS_ENABLE_SIG_ML_DSA_%s 1" % op in config) == on, op
        for key in ALGS.values():
            assert (oqs_symbol(key, op) in symbols) == on, oqs_symbol(key, op)

    for alg in ALGS:
        helpers.run_subprocess([app_path(build_dir), "run", alg, *reference[alg]])
