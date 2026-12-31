# liboqs version 0.18.0-dev

The **Open Quantum Safe (OQS) project** has the goal of developing and
prototyping quantum-resistant cryptography. More information on OQS can be
found on our website: <https://openquantumsafe.org/> and on Github at
<https://github.com/open-quantum-safe/>.

**liboqs** is an open source C library for quantum-resistant cryptographic
algorithms. Details about liboqs can be found in
[README.md](https://github.com/open-quantum-safe/liboqs/blob/main/README.md).
See in particular limitations on intended use.

liboqs can be used with the following Open Quantum Safe application integrations:

- **oqs-provider**: A standalone prototype [OpenSSL 3
provider](https://www.openssl.org/docs/manmaster/man7/provider.html) enabling
liboqs-based quantum-safe and hybrid key authentication and exchange for TLS
1.3, X.509 certificate generation and CMS operations.
- **OQS-BoringSSL**: A prototype integration of liboqs-based authentication and
key exchange into TLS 1.3 in our fork of BoringSSL; see
<https://github.com/open-quantum-safe/boringssl>.
- **OQS-OpenSSH**: A prototype integration of liboqs-based authentication and
key exchange into Secure Shell (SSH) version 2 in our fork of OpenSSH; see
<https://github.com/open-quantum-safe/openssh>.

Several [demos](https://github.com/open-quantum-safe/oqs-demos) are available
for using the above libraries in applications, including Apache, Chromium,
curl, haproxy, nginx, and Wireshark.

liboqs can also be used in the following programming languages via
language-specific wrappers:

- C++, via <https://github.com/open-quantum-safe/liboqs-cpp>
- Go, via <https://github.com/open-quantum-safe/liboqs-go>
- Java, via <https://github.com/open-quantum-safe/liboqs-java>
- Python 3, via <https://github.com/open-quantum-safe/liboqs-python>
- Rust, via <https://github.com/open-quantum-safe/liboqs-rust>

## Upcoming changes

The following changes have been merged since 0.17.0 and will be included in the
next release:

- **The Classic McEliece KEM family was removed.** Following the
  [OQS TSC decision of 2026-10-20](https://github.com/open-quantum-safe/tsc/blob/main/meetings/2026-10-20/minutes.md#classic-mceliece-future-status),
  the ten Classic McEliece parameter sets (Classic-McEliece-348864,
  Classic-McEliece-348864f, Classic-McEliece-460896, Classic-McEliece-460896f,
  Classic-McEliece-6688128, Classic-McEliece-6688128f, Classic-McEliece-6960119,
  Classic-McEliece-6960119f, Classic-McEliece-8192128 and
  Classic-McEliece-8192128f) and their implementations are no longer included.
  Classic McEliece had been disabled by default since 0.17.0. The
  `OQS_ENABLE_KEM_CLASSIC_MCELIECE` option, the per-parameter-set
  `OQS_ENABLE_KEM_classic_mceliece_*` options, their `oqsconfig.h` macros, the
  `OQS_KEM_alg_classic_mceliece_*` identifiers and the Zephyr
  `LIBOQS_ENABLE_KEM_CLASSIC_MCELIECE` option are gone, and
  `OQS_ALGS_ENABLED="NIST_R4"` now selects BIKE and HQC only.
  Applications that still need Classic McEliece can use liboqs 0.16.0, where it
  was enabled by default, or 0.17.0, where it could be enabled explicitly.
  [#2818](https://github.com/open-quantum-safe/liboqs/issues/2818)

