# SPDX-License-Identifier: MIT
"""Tests for scripts/update_docs_from_yaml.py.

Each test builds a minimal fake liboqs tree in a temporary directory (one KEM
datasheet, plus README.md and ALGORITHMS.md with their template markers), runs
the generator on it and checks the Markdown it writes. Nothing in the real
repository is read or modified.
"""

import os
import sys
import textwrap

import pytest

LIBOQS_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(LIBOQS_ROOT, "scripts"))

pytest.importorskip("yaml")
pytest.importorskip("tabulate")

import update_docs_from_yaml  # noqa: E402

FOO_KEM_YAML = textwrap.dedent("""\
    name: Foo
    type: kem
    principal-submitters:
    - Alice Example
    - Bob Example
    auxiliary-submitters:
    - Carol Example
    crypto-assumption: hardness of the foo problem
    website: https://foo.example.org/
    spec-version: Round 1
    standardization-status: Not standardized
    spec-url: https://foo.example.org/spec.pdf
    upstream-maintenance: Best effort
    upstream-statement-url: https://foo.example.org/statement
    oqs-support-tier: 2
    primary-upstream:
      source: https://github.com/example/foo/commit/0123456789abcdef0123456789abcdef01234567
      spdx-license-identifier: MIT
    optimized-upstreams:
      foo-asm:
        source: https://github.com/example/foo-asm
        spdx-license-identifier: Apache-2.0
    formally-verified-upstreams:
      foo-verified:
        source: https://github.com/example/foo-verified
        spdx-license-identifier: CC0-1.0
    upstream-ancestors:
    - https://github.com/example/foo-fork
    - https://github.com/example/foo-original
    parameter-sets:
    - name: Foo-512
      claimed-nist-level: 1
      claimed-security: IND-CCA2
      length-public-key: 800
      length-ciphertext: 768
      length-secret-key: 1632
      length-shared-secret: 32
      implementations-switch-on-runtime-cpu-features: true
      implementations:
      - upstream: primary-upstream
        upstream-id: ref
        supported-platforms: all
        no-secret-dependent-branching-claimed: true
        no-secret-dependent-branching-checked-by-valgrind: true
        large-stack-usage: false
        default: true
      - upstream: primary-upstream
        upstream-id: avx2
        supported-platforms:
        - architecture: x86_64
          operating_systems:
          - Linux
          - Darwin
          required_flags:
          - avx2
          - bmi2
        no-secret-dependent-branching-claimed: true
        no-secret-dependent-branching-checked-by-valgrind: false
        large-stack-usage: false
      - upstream: foo-asm
        upstream-id: aarch64_asm
        supported-platforms:
        - architecture: arm64v8
        no-secret-dependent-branching-claimed: false
        no-secret-dependent-branching-checked-by-valgrind: false
        large-stack-usage: true
    - name: Foo-1024
      alias: FooBig
      claimed-nist-level: 5
      claimed-security: IND-CCA2
      length-public-key: 1568
      length-ciphertext: 1568
      length-secret-key: 3168
      length-shared-secret: 32
      length-keypair-seed: 64
      length-encaps-seed: 32
      implementations-switch-on-runtime-cpu-features: false
      implementations:
      - upstream: primary-upstream
        upstream-id: ref
        supported-platforms: all
        no-secret-dependent-branching-claimed: true
        no-secret-dependent-branching-checked-by-valgrind: true
        large-stack-usage: false
        default: true
    """)

README_MD = textwrap.dedent("""\
    # Fake liboqs

    Text before the table.

    <!-- OQS_TEMPLATE_FRAGMENT_ALG_SUPPORT_START -->
    stale table
    <!-- OQS_TEMPLATE_FRAGMENT_ALG_SUPPORT_END -->

    Text after the table.
    """)

ALGORITHMS_MD = textwrap.dedent("""\
    # Algorithms

    Hand-written prose.

    <!-- OQS_TEMPLATE_FRAGMENT_ALGORITHMS_KEM_START -->
    stale kem table
    <!-- OQS_TEMPLATE_FRAGMENT_ALGORITHMS_KEM_END -->

    <!-- OQS_TEMPLATE_FRAGMENT_ALGORITHMS_SIG_START -->
    <!-- OQS_TEMPLATE_FRAGMENT_ALGORITHMS_SIG_END -->

    <!-- OQS_TEMPLATE_FRAGMENT_ALGORITHMS_SIG_STFL_START -->
    <!-- OQS_TEMPLATE_FRAGMENT_ALGORITHMS_SIG_STFL_END -->
    """)


def _write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def _read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def _make_root(root, kem_yaml=FOO_KEM_YAML):
    """Create a fake liboqs tree with a single KEM datasheet at docs/algorithms/kem/foo.yml."""
    _write(os.path.join(root, "docs", "algorithms", "kem", "foo.yml"), kem_yaml)
    os.makedirs(os.path.join(root, "docs", "algorithms", "sig"))
    os.makedirs(os.path.join(root, "docs", "algorithms", "sig_stfl"))
    _write(os.path.join(root, "README.md"), README_MD)
    _write(os.path.join(root, "ALGORITHMS.md"), ALGORITHMS_MD)
    return root


@pytest.fixture
def foo_md(tmp_path):
    """Run the generator on the fake tree and return the generated foo.md."""
    root = _make_root(str(tmp_path))
    update_docs_from_yaml.do_it(root)
    return _read(os.path.join(root, "docs", "algorithms", "kem", "foo.md"))


def _section(md, heading):
    """Return the text of the '## heading' section, up to the next '## ' heading."""
    start = md.index("\n## {}\n".format(heading))
    end = md.find("\n## ", start + 1)
    return md[start:end if end >= 0 else len(md)]


def _table_rows(text):
    """Return the cells of every pipe-table row in text, header and separator excluded."""
    rows = []
    for line in text.splitlines():
        if line.startswith("|") and not set(line) <= set("|:- "):
            rows.append([c.strip() for c in line.strip("|").split("|")])
    return rows[1:]


def test_kem_datasheet_header(foo_md):
    """Each YAML header field lands in its own bullet with the expected label and punctuation."""
    assert foo_md.startswith("# Foo\n\n")
    assert "- **Algorithm type**: Key encapsulation mechanism.\n" in foo_md
    assert "- **Main cryptographic assumption**: hardness of the foo problem.\n" in foo_md
    assert "- **Principal submitters**: Alice Example, Bob Example.\n" in foo_md
    assert "- **Auxiliary submitters**: Carol Example.\n" in foo_md
    assert "- **Authors' website**: https://foo.example.org/\n" in foo_md
    assert "- **Specification version**: Round 1.\n" in foo_md
    assert (
        '- **Primary Source**<a name="primary-source"></a>:\n'
        "  - **Source**: https://github.com/example/foo/commit/0123456789abcdef0123456789abcdef01234567\n"
        "  - **Implementation license (SPDX-Identifier)**: MIT\n"
    ) in foo_md


def test_kem_datasheet_implementation_sources(foo_md):
    """Optimized, formally verified and ancestor sources are listed, and the default implementation is not.

    The anchors matter: the implementation tables link to them.
    """
    # Non-default primary-upstream implementations and optimized-upstreams are
    # both listed as optimized sources, each with an anchor.
    assert (
        "- **Optimized Implementation sources**:\n"
        '  - **avx2**:<a name="avx2"></a>\n'
        "      - **Source**: https://github.com/example/foo/commit/0123456789abcdef0123456789abcdef01234567\n"
        "      - **Implementation license (SPDX-Identifier)**: MIT\n"
        '  - **foo-asm**:<a name="foo-asm"></a>\n'
        "      - **Source**: https://github.com/example/foo-asm\n"
        "      - **Implementation license (SPDX-Identifier)**: Apache-2.0\n"
    ) in foo_md
    # The default implementation is not an optimized source.
    assert '<a name="ref"></a>' not in foo_md
    assert (
        '  - **foo-verified**:<a name="foo-verified"></a>\n'
        "      - **Source**: https://github.com/example/foo-verified\n"
        "      - **Implementation license (SPDX-Identifier)**: CC0-1.0\n"
    ) in foo_md
    assert (
        "- **Ancestors of primary source**:\n"
        "  - https://github.com/example/foo-fork, which takes it from:\n"
        "  - https://github.com/example/foo-original\n"
    ) in foo_md


def test_kem_datasheet_support_section(foo_md):
    """The maintenance statement is linked and the support tier is taken from the YAML."""
    support = _section(foo_md, "Support")
    assert "- **Upstream maintenance**: Best effort ([statement](https://foo.example.org/statement))\n" in support
    assert "- **OQS support tier**: Tier 2\n" in support


def test_kem_datasheet_support_defaults(tmp_path):
    """Datasheets without maintenance fields fall back to "TBD" and Tier 3 instead of failing."""
    yaml_text = "\n".join(
        line for line in FOO_KEM_YAML.splitlines()
        if not line.startswith(("upstream-maintenance:", "upstream-statement-url:", "oqs-support-tier:"))
    )
    root = _make_root(str(tmp_path), kem_yaml=yaml_text)
    update_docs_from_yaml.do_it(root)
    support = _section(_read(os.path.join(root, "docs", "algorithms", "kem", "foo.md")), "Support")
    assert "- **Upstream maintenance**: TBD\n" in support
    assert "[statement]" not in support
    assert "- **OQS support tier**: Tier 3\n" in support


def test_kem_parameter_set_summary(foo_md):
    """One row per parameter set, with the columns in header order and optional fields shown as NA."""
    rows = _table_rows(_section(foo_md, "Parameter set summary"))
    # Missing alias and seed lengths are shown as NA.
    assert rows == [
        ["Foo-512", "NA", "IND-CCA2", "1", "800", "1632", "768", "32", "NA", "NA"],
        ["Foo-1024", "FooBig", "IND-CCA2", "5", "1568", "3168", "1568", "32", "64", "32"],
    ]


def test_kem_implementation_characteristics(foo_md):
    """Implementations link to their source, list each platform, and only the first table has the footnote."""
    first = _section(foo_md, "Foo-512 implementation characteristics")
    assert _table_rows(first) == [
        ["[Primary Source](#primary-source)", "ref", "All", "All", "None", "True", "True", "False"],
        ["[Primary Source](#primary-source)", "avx2", "x86\\_64", "Linux,Darwin", "AVX2,BMI2", "True", "False", "False"],
        ["[foo-asm](#foo-asm)", "aarch64\\_asm", "arm64v8", "All", "None", "False", "False", "True"],
    ]
    # Only the first parameter set's table carries the footnote marker and note.
    assert "Large stack usage?‡" in first
    assert "‡For an explanation of what this denotes" in first
    assert "Are implementations chosen based on runtime CPU feature detection? **Yes**." in first

    second = _section(foo_md, "Foo-1024 implementation characteristics")
    assert "‡" not in second
    assert "Are implementations chosen based on runtime CPU feature detection? **No**." in second


def test_kem_parameter_set_heading_escapes_underscores(tmp_path):
    """Underscores in parameter set names are escaped so Markdown does not render them as emphasis."""
    root = _make_root(str(tmp_path), kem_yaml=FOO_KEM_YAML.replace("name: Foo-512", "name: Foo_512"))
    update_docs_from_yaml.do_it(root)
    md = _read(os.path.join(root, "docs", "algorithms", "kem", "foo.md"))
    assert "\n## Foo\\_512 implementation characteristics\n" in md


def test_kem_datasheet_ends_with_explanation_of_terms(foo_md):
    """The section the ‡ footnote links to closes the file, with no trailing newline, as in the committed datasheets."""
    assert foo_md.endswith(
        "\n## Explanation of Terms\n\n"
        "- **Large Stack Usage**: Implementations identified as having such may cause "
        "failures when running in threads or in constrained environments."
    )


def _between(text, start_marker, end_marker):
    """Return the text between two template markers, checking that each occurs exactly once."""
    assert text.count(start_marker) == 1 and text.count(end_marker) == 1
    return text.split(start_marker)[1].split(end_marker)[0]


def test_readme_support_table_is_regenerated(tmp_path):
    """do_it() replaces the README support table and leaves the text around the markers alone.

    The row format itself is covered by test_alg_support_generators.py; this
    only checks that do_it() feeds the datasheet through to README.md.
    """
    root = _make_root(str(tmp_path))
    update_docs_from_yaml.do_it(root)
    readme = _read(os.path.join(root, "README.md"))

    assert readme.startswith("# Fake liboqs\n\nText before the table.\n\n<!-- OQS_TEMPLATE_FRAGMENT_ALG_SUPPORT_START -->\n")
    assert readme.endswith("<!-- OQS_TEMPLATE_FRAGMENT_ALG_SUPPORT_END -->\n\nText after the table.\n")
    fragment = _between(readme, "<!-- OQS_TEMPLATE_FRAGMENT_ALG_SUPPORT_START -->",
                        "<!-- OQS_TEMPLATE_FRAGMENT_ALG_SUPPORT_END -->")
    assert "stale table" not in fragment
    kem = fragment.split("#### Key encapsulation mechanisms\n")[1].split("#### Signature schemes")[0]
    rows = _table_rows(kem)
    assert len(rows) == 1
    assert rows[0][1] == "[Not standardized](https://foo.example.org/spec.pdf)"
    assert rows[0][4] == "Tier 2 (Supported)"


def test_algorithms_md_kem_table_is_regenerated(tmp_path):
    """do_it() replaces the ALGORITHMS.md KEM table and keeps the hand-written prose.

    As above, the row format is covered by test_alg_support_generators.py.
    """
    root = _make_root(str(tmp_path))
    update_docs_from_yaml.do_it(root)
    algorithms = _read(os.path.join(root, "ALGORITHMS.md"))

    assert algorithms.startswith("# Algorithms\n\nHand-written prose.\n\n<!-- OQS_TEMPLATE_FRAGMENT_ALGORITHMS_KEM_START -->\n")
    kem = _between(algorithms, "<!-- OQS_TEMPLATE_FRAGMENT_ALGORITHMS_KEM_START -->",
                   "<!-- OQS_TEMPLATE_FRAGMENT_ALGORITHMS_KEM_END -->")
    assert "stale kem table" not in kem
    rows = _table_rows(kem)
    assert len(rows) == 1
    assert rows[0][0] == "Foo"
    # NIST levels are collected from both parameter sets.
    assert rows[0][5] == "1, 5"


def _snapshot(root):
    files = {}
    for dirpath, _, filenames in os.walk(root):
        for name in filenames:
            path = os.path.join(dirpath, name)
            with open(path, "rb") as f:
                files[os.path.relpath(path, root)] = f.read()
    return files


def test_second_run_changes_nothing(tmp_path):
    """Running the generator twice leaves every file byte-identical.

    The docs-sync workflow fails a PR when regeneration changes anything, so
    output that depends on the previous run (for example a README table that
    grows on each run) would break it.
    """
    root = _make_root(str(tmp_path))
    update_docs_from_yaml.do_it(root)
    first = _snapshot(root)
    assert os.path.join("docs", "algorithms", "kem", "foo.md") in first

    update_docs_from_yaml.do_it(root)
    assert _snapshot(root) == first
