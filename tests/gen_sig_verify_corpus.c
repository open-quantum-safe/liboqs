// SPDX-License-Identifier: MIT

// Deterministically generate a libFuzzer seed corpus for fuzz_test_sig_verify.
//
// Rationale (addresses the review suggestion on PR #2616): the verify harness
// mutates an attacker-controlled public key and signature. Random fuzz input
// almost never forms a valid (pk, signature) pair, so without seeds libFuzzer
// spends most of its budget in the early length/format rejection paths. Seeding
// the corpus with genuine, verifying (pk, signature, message) triples in the
// harness's WIRE layout gives libFuzzer near-valid starting points, so its
// mutations reach the arithmetic deep in OQS_SIG_verify.
//
// One seed per enabled signature algorithm is written, each self-checked with
// OQS_SIG_verify before being emitted (a seed that does not verify would defeat
// the purpose). Generation is deterministic: OQS randomness is driven by a
// fixed srand() seed, exactly as the harness does, so re-running produces
// byte-identical seeds.
//
// Usage: gen_sig_verify_corpus <output_dir>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <oqs/oqs.h>

// Must match the header in tests/fuzz_test_sig_verify.c byte-for-byte.
typedef struct {
	uint32_t random_seed;
	uint32_t algorithm_index;
	uint32_t siglen_sel;
	uint8_t strategy;
	uint8_t flips;
	uint8_t pad[2];
} fuzz_hdr_t;

#define STRATEGY_WIRE 0

static void det_rand(uint8_t *out, size_t len) {
	for (size_t i = 0; i < len; i++) {
		out[i] = (uint8_t)rand();
	}
}

int main(int argc, char **argv) {
	if (argc != 2) {
		fprintf(stderr, "usage: %s <output_dir>\n", argv[0]);
		return 2;
	}
	const char *outdir = argv[1];
	static const char message[] = "liboqs sig-verify fuzz seed corpus";

	// Enumerate enabled algorithms in the same order the harness does, so the
	// WIRE header's algorithm_index (taken mod enabled_count there) selects the
	// matching algorithm for each seed.
	size_t enabled_index = 0;
	int rc = 0;

	for (size_t i = 0; i < OQS_SIG_algs_length; i++) {
		const char *alg = OQS_SIG_alg_identifier(i);
		if (alg == NULL || !OQS_SIG_alg_is_enabled(alg)) {
			continue;
		}
		const size_t j = enabled_index++;

		OQS_SIG *sig = OQS_SIG_new(alg);
		if (sig == NULL) {
			continue;
		}

		// Deterministic keypair + signature (fixed seed, like the harness).
		srand((unsigned)(0x5EED0000u + (unsigned)j));
		OQS_randombytes_custom_algorithm(&det_rand);

		uint8_t *pk = malloc(sig->length_public_key);
		uint8_t *sk = malloc(sig->length_secret_key);
		uint8_t *sm = calloc(1, sig->length_signature); // zero-padded tail
		if (pk == NULL || sk == NULL || sm == NULL) {
			rc = 1;
			goto next;
		}

		size_t real_sig_len = 0;
		if (OQS_SIG_keypair(sig, pk, sk) != OQS_SUCCESS ||
		    OQS_SIG_sign(sig, sm, &real_sig_len, (const uint8_t *)message,
		                 sizeof(message) - 1, sk) != OQS_SUCCESS) {
			rc = 1;
			goto next;
		}

		// Oracle: the seed must actually verify, or it is useless as a seed.
		if (OQS_SIG_verify(sig, (const uint8_t *)message, sizeof(message) - 1,
		                   sm, real_sig_len, pk) != OQS_SUCCESS) {
			fprintf(stderr, "seed for %s does not verify; skipping\n", alg);
			goto next;
		}

		// Build the WIRE-layout seed: hdr || pk || sig(padded) || message.
		fuzz_hdr_t hdr;
		memset(&hdr, 0, sizeof(hdr));
		hdr.random_seed = 1u;
		hdr.algorithm_index = (uint32_t)j;
		hdr.siglen_sel = (uint32_t)real_sig_len; // < length_signature+1, so taken verbatim
		hdr.strategy = STRATEGY_WIRE;

		char path[512];
		(void)snprintf(path, sizeof(path), "%s/sigverify_seed_%02zu.bin", outdir, j);
		FILE *f = fopen(path, "wb");
		if (f == NULL) {
			fprintf(stderr, "cannot open %s\n", path);
			rc = 1;
			goto next;
		}
		fwrite(&hdr, 1, sizeof(hdr), f);
		fwrite(pk, 1, sig->length_public_key, f);
		fwrite(sm, 1, sig->length_signature, f);
		fwrite(message, 1, sizeof(message) - 1, f);
		fclose(f);
		printf("wrote %s (%s, sig_len=%zu)\n", path, alg, real_sig_len);

	next:
		if (sk != NULL) {
			OQS_MEM_secure_free(sk, sig->length_secret_key);
		}
		OQS_MEM_insecure_free(pk);
		OQS_MEM_insecure_free(sm);
		OQS_SIG_free(sig);
	}

	return rc;
}
