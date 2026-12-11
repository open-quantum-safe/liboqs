// SPDX-License-Identifier: MIT

// Fuzz the signature *verification* path with attacker-controlled bytes.
//
// tests/fuzz_test_sig.c generates a fresh keypair, signs fuzzer-provided data
// with it and verifies the result, so the public key and signature it hands to
// OQS_SIG_verify are always well formed and only the message is mutated. In a
// real protocol the message is the one part the attacker does not choose: the
// signature, and in many deployments the public key, arrive from the wire.
//
// This harness drives OQS_SIG_verify with attacker-controlled public key and
// signature instead, across the algorithms the build actually enabled.
//
// Reproducibility: as in fuzz_test_sig.c, a seed from the input drives
// OQS_randombytes through srand()/rand(), so a crashing input replays
// deterministically on the same libc.
//
// Two strategies, chosen per input by a flag bit, because they reach different
// code:
//   WIRE  - fill the public key and signature straight from the fuzz input and
//           use the remainder as the message. Every byte verify compares
//           appears verbatim in the input, so libFuzzer's value profiling can
//           steer it. Exercises the length/format rejection paths and whatever
//           parsing precedes them.
//   FORGE - start from a genuine keypair and signature, then flip bits whose
//           positions are read from the input. Keeps enough structure to clear
//           the early checks and reach the arithmetic, and lets us assert that a
//           changed signature/public key is never accepted.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <oqs/oqs.h>

typedef struct {
	uint32_t random_seed;
	uint32_t algorithm_index;
	uint32_t siglen_sel;
	uint8_t strategy;
	uint8_t flips;
	uint8_t pad[2];
} fuzz_hdr_t;

#define STRATEGY_WIRE 0
#define STRATEGY_FORGE 1

// rand()-backed OQS randomness, seeded per input for reproducibility (see
// fuzz_test_sig.c). Only reached by the FORGE strategy, which makes a keypair.
static void fuzz_rand(uint8_t *out, size_t len) {
	for (size_t i = 0; i < len; i++) {
		out[i] = (uint8_t)rand();
	}
}

// Selecting modulo OQS_SIG_algs_length would pick from every identifier liboqs
// knows rather than the ones this build contains, so most inputs would be spent
// on a disabled algorithm. Collect the enabled set once.
static int sig_enabled[OQS_SIG_algs_length];
static size_t sig_enabled_count;

static const char *enabled_alg(uint32_t raw) {
	if (sig_enabled_count == 0) {
		for (size_t i = 0; i < OQS_SIG_algs_length; i++) {
			const char *name = OQS_SIG_alg_identifier(i);
			if (name != NULL && OQS_SIG_alg_is_enabled(name)) {
				sig_enabled[sig_enabled_count++] = (int)i;
			}
		}
	}
	if (sig_enabled_count == 0) {
		return NULL;
	}
	return OQS_SIG_alg_identifier((size_t)sig_enabled[raw % sig_enabled_count]);
}

// Copy up to dst_len bytes from the cursor into dst, zero-padding any shortfall,
// and advance the cursor. A destination byte that came from the input is the
// literal input byte, so libFuzzer can drive it.
static void take(uint8_t *dst, size_t dst_len, const uint8_t **cur, size_t *rem) {
	const size_t n = (*rem < dst_len) ? *rem : dst_len;
	if (n > 0) {
		memcpy(dst, *cur, n);
		*cur += n;
		*rem -= n;
	}
	if (n < dst_len) {
		memset(dst + n, 0, dst_len - n);
	}
}

static void fuzz_verify(const uint8_t *data, size_t data_len) {
	if (data_len <= sizeof(fuzz_hdr_t)) {
		return;
	}
	fuzz_hdr_t hdr;
	memcpy(&hdr, data, sizeof(hdr));
	const uint8_t *body = data + sizeof(hdr);
	const size_t body_len = data_len - sizeof(hdr);

	// Reproducible randomness for the keypair/sign in the FORGE path.
	srand(hdr.random_seed);
	OQS_randombytes_custom_algorithm(&fuzz_rand);

	const char *alg = enabled_alg(hdr.algorithm_index);
	if (alg == NULL) {
		return;
	}
	OQS_SIG *sig = OQS_SIG_new(alg);
	if (sig == NULL) {
		return;
	}

	uint8_t *pk = malloc(sig->length_public_key);
	uint8_t *sk = malloc(sig->length_secret_key);
	uint8_t *sm = malloc(sig->length_signature);
	uint8_t *pk0 = malloc(sig->length_public_key);
	uint8_t *sm0 = malloc(sig->length_signature);
	uint8_t *msg = malloc(body_len); // worst case the whole body is the message
	if (!pk || !sk || !sm || !pk0 || !sm0 || !msg) {
		goto done;
	}

	size_t msg_len = 0;
	size_t sig_len = sig->length_signature; // length handed to verify
	size_t genuine_sig_len = 0;             // length sign() produced (FORGE only)
	const uint8_t strategy = (uint8_t)(hdr.strategy & 1u);

	if (strategy == STRATEGY_FORGE) {
		if (OQS_SIG_keypair(sig, pk, sk) != OQS_SUCCESS) {
			goto done;
		}
		if (OQS_SIG_sign(sig, sm, &genuine_sig_len, body, body_len, sk) != OQS_SUCCESS) {
			goto done;
		}
		memcpy(msg, body, body_len);
		msg_len = body_len;
		memcpy(pk0, pk, sig->length_public_key);
		memcpy(sm0, sm, sig->length_signature);
		sig_len = genuine_sig_len;

		// Flip bits at positions read from the input. Each flip writes the
		// complement of the *original* bit, so repeated positions cannot undo
		// one another (idempotent) and any non-empty set of flips changes at
		// least one bit - no anti-cancellation RNG or fallback needed. Only the
		// genuine signature bytes are eligible for a signature flip, so a flip
		// in a variable-length scheme's unused tail can't masquerade as a
		// forgery that verify never actually saw.
		const unsigned nflips = (hdr.flips % 16u) + 1u;
		for (unsigned f = 0; f < nflips; f++) {
			const size_t base = (size_t)f * 3u;
			const uint8_t b0 = body[base % body_len];
			const uint8_t b1 = body[(base + 1u) % body_len];
			const uint8_t b2 = body[(base + 2u) % body_len];
			const bool target_pk = (b0 & 1u) != 0u;
			uint8_t *buf = target_pk ? pk : sm;
			const uint8_t *buf0 = target_pk ? pk0 : sm0;
			const size_t buf_len = target_pk ? sig->length_public_key : genuine_sig_len;
			if (buf_len == 0) {
				continue;
			}
			const size_t bitpos = (((size_t)b1 << 8) | (size_t)b2) % (buf_len * 8u);
			const size_t byte = bitpos / 8u;
			const uint8_t mask = (uint8_t)(1u << (bitpos % 8u));
			buf[byte] = (uint8_t)((buf[byte] & (uint8_t)~mask) | (uint8_t)(~buf0[byte] & mask));
		}
	} else {
		// WIRE: public key, then signature, straight from the input; the rest is
		// the message, zero-padding whatever the input does not cover.
		const uint8_t *cur = body;
		size_t rem = body_len;
		take(pk, sig->length_public_key, &cur, &rem);
		take(sm, sig->length_signature, &cur, &rem);
		if (rem > 0) {
			memcpy(msg, cur, rem);
		}
		msg_len = rem;

		// signature_len is caller-supplied, so a wrong one must be rejected
		// rather than trusted. Exercise the whole permitted range, including 0.
		sig_len = (size_t)hdr.siglen_sel % (sig->length_signature + 1u);
	}

	// The contract under test: for any bytes, verify returns a status and does
	// not read out of bounds, double free or crash. ASan is the oracle.
	const OQS_STATUS rc = OQS_SIG_verify(sig, msg, msg_len, sm, sig_len, pk);

	// In FORGE, verify succeeding at the genuine signature length after we
	// changed the signature or public key is a real forgery, not a crash, so
	// assert it. Compare against genuine_sig_len (not length_signature) so
	// variable-length schemes such as unpadded Falcon are handled correctly.
	if (rc == OQS_SUCCESS && strategy == STRATEGY_FORGE && sig_len == genuine_sig_len) {
		const bool changed =
		    (memcmp(sm0, sm, genuine_sig_len) != 0) ||
		    (memcmp(pk0, pk, sig->length_public_key) != 0);
		if (changed) {
			fprintf(stderr, "FORGERY: %s accepted a mutated signature/public key\n", alg);
			abort();
		}
	}

done:
	if (sig != NULL) {
		OQS_MEM_secure_free(sk, sig->length_secret_key);
	} else {
		OQS_MEM_insecure_free(sk);
	}
	OQS_MEM_insecure_free(pk);
	OQS_MEM_insecure_free(sm);
	OQS_MEM_insecure_free(msg);
	OQS_MEM_insecure_free(pk0);
	OQS_MEM_insecure_free(sm0);
	OQS_SIG_free(sig);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	OQS_init();
	fuzz_verify(data, size);
	OQS_destroy();
	return 0;
}
