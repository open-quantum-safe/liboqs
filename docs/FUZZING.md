# Fuzzing

Fuzz testing is an automated software testing method that injects invalid, 
malformed, or unexpected inputs to reveal defects and vulnerabilities. A fuzzing 
tool monitors the system for exceptions like crashes, information leakage, or 
errors, helping developers identify and fix bugs and security loopholes.

## Current state of fuzzing in liboqs
- [ ] kem 
  - [ ] bike
  - [ ] classic_mceliece
  - [ ] frodokem
  - [ ] hqc
  - [ ] kyber
  - [ ] ml_kem
  - [ ] ntruprime
- [ ] sig
  - [x] falcon
  - [x] mayo
  - [x] ml_dsa
- [ ] sig_stfl
  - [ ] lms
  - [ ] sig_stfl
  - [ ] xmss

## Building and running fuzz tests

Building fuzz tests is very similar to building normally with some optional
steps to target different types of bugs. The most basic ways to build the
fuzz tests is as follows;

```bash
mkdir build && cd build
cmake -GNinja -DOQS_BUILD_FUZZ_TESTS=ON ..
ninja
```

`OQS_BUILD_FUZZ_TESTS` builds the fuzz test binaries under `tests/`, including
`fuzz_test_sig`, `fuzz_test_kem`, the stateful-signature harnesses, and
`fuzz_test_sig_verify`.

`fuzz_test_sig_verify` targets the `OQS_SIG_verify` path with an
attacker-controlled public key and signature (rather than signing freshly
generated material and only mutating the message, as `fuzz_test_sig` does),
reflecting that in a real protocol the signature — and often the public key —
arrive from the wire. Per input it either fills the public key and signature
straight from the fuzz data (reaching the length/format rejection and parsing
paths) or starts from a genuine keypair and signature and flips bits to drive
the deeper verification arithmetic with a near-valid input. It asserts nothing
about verify's accept/reject result — a sanitizer is the oracle — because a
mutated public key or signature that still verifies reflects exclusive-ownership
or strong-unforgeability properties the EUF-CMA schemes are not required to
provide, not a forgery. Randomness is seeded from the input (via `srand`/`rand`,
as in `fuzz_test_sig`) so a crash replays deterministically on the same libc.

A seed corpus for `fuzz_test_sig_verify` can be generated with the
`gen_sig_verify_corpus` helper (also built by `OQS_BUILD_FUZZ_TESTS`). It writes one
genuine, self-verified `(public key, signature, message)` triple per enabled signature
algorithm, in the harness's exact wire layout, so libFuzzer starts from near-valid
inputs and its mutations reach the arithmetic deep in `OQS_SIG_verify` rather than
spending the budget in the early length/format rejection paths:

```
mkdir -p corpus/sig_verify
./tests/gen_sig_verify_corpus corpus/sig_verify
./tests/fuzz_test_sig_verify corpus/sig_verify
```

Generation is deterministic (fixed `srand` seeds), so re-running produces byte-identical
seeds.

The fuzzer will run indefinitely or;
- until it finds a bug and crashes,
- you manually stop the fuzzer i.e. CTRL-C
- you set a timeout using the command line.

For more details on the available command line args please consult the [libfuzzer docs](https://llvm.org/docs/LibFuzzer.html).

## Sanitizers
It is a common pattern to combine fuzzing with various sanitizers to catch different bugs.
One of the simpler sanitizers is the fuzzing sanitizer, which will instrument the code
for coverage driven fuzzing. To enable this simply add this to your environment variables
before configuring cmake;

```
export CFLAGS=-fsanitize=fuzzer-no-link
```

It is common to combine the fuzzer sanitizer with either the [address](https://clang.llvm.org/docs/AddressSanitizer.html)
or the [undefined behaviour sanitizer](https://clang.llvm.org/docs/UndefinedBehaviorSanitizer.html). To
add these simply add the relevant flags to BOTH the CFLAGS and LDFLAGS e.g.

```
export CFLAGS=-fsanitize=fuzzer-no-link,address
export LDFLAGS=-fsanitize=address
```

Then rerun cmake as normal i.e.
```bash
mkdir build && cd build
cmake -GNinja ..  -DOQS_BUILD_FUZZ_TESTS=ON
ninja -j$(nproc)
```
