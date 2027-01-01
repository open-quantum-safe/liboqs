// SPDX-License-Identifier: MIT

/**
 * Reduced memory implementation.
 *
 * Note that `sig` is used as scratch space by sign and must not overlap with any of the inputs.
 *
 * This implementation is based on code written by the authors, which was then optimized with the assistance of Claude Code.
 *
 * Copyright (c) 2026 SNOVA TEAM
 */

#include <stdalign.h>
#include <stdint.h>
#include <string.h>

#include "snova.h"
#include "symmetric.h"
#include "abq_snova.h"

#if defined(__GNUC__) || defined(__clang__)
#define SNOVA_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define SNOVA_NOINLINE __declspec(noinline)
#else
#define SNOVA_NOINLINE
#endif

/**
 * Clear the stack that was used by a function that handles secrets. Clearing the variables is not sufficient, as the compiler
 * also stores copies of secrets in the stack frame, e.g. when it runs out of registers.
 *
 * The function must not be inlined and must be called from a small wrapper, right after the noinline function that handles the
 * secrets, such that the function that is defined here uses the same part of the stack. The size is established statically: it
 * is the largest total size of the arrays of the functions on any call path, and STACK_MARGIN is for everything else: scalar
 * variables, spilled registers, saved registers, return addresses, and the functions in symmetric.c.
 */
#ifndef STACK_MARGIN
#define STACK_MARGIN 4096
#endif

#define STACK_MAX(a, b) ((a) > (b) ? (a) : (b))

/**
 * Make clearing stack optional as this implementation is designed to minimize the stack usage.
 */
#if SNOVA_NO_CLEAR_STACK
#define DEFINE_CLEAR_STACK(name, size) static inline void name(void) {}
#else
DEFINE_CLEAR_REGS(clear_regs)

#define DEFINE_CLEAR_STACK(name, size)                                         \
	static SNOVA_NOINLINE NO_STACK_PROTECTOR void name(void) {                 \
		alignas(32) uint8_t stack[CLEAR_STACK_SIZE((size) + STACK_MARGIN)];    \
		clear_regs();                                                          \
		snova_secure_clear(stack, sizeof(stack));                              \
	}
#endif

/**
 * Number of values of ti1 for which the rows of the linear system are generated at the same time, from 1 to SNOVA_r.
 * Larger is faster, but can use more stack. The default is such that sign is about as fast as with unpacked matrices.
 */
#ifndef SNOVA_ROW_GROUP
#if SNOVA_l > 4
#define SNOVA_ROW_GROUP ((SNOVA_r + 1) / 2)
#else
#define SNOVA_ROW_GROUP SNOVA_r
#endif
#endif

/**
 * GCC completely unrolls short loops before trying to vectorize these, which can be much slower. Use before loops over words.
 */
#if defined(__GNUC__) && !defined(__clang__)
#define SNOVA_VECTORIZE _Pragma("GCC unroll 1")
#else
#define SNOVA_VECTORIZE
#endif

/**
 * Use 128-bit vectors for the functions that create and solve the linear system. These are only active for a short time. On an
 * Intel Core Ultra 7 155H the first calls of these functions are much slower when using 256-bit vectors.
 */
#if defined(__GNUC__) && __GNUC__ >= 8 && !defined(__clang__) && defined(__x86_64__)
#define SNOVA_SHORT_VECTORS __attribute__((target("prefer-vector-width=128")))
#else
#define SNOVA_SHORT_VECTORS
#endif

/**
 * Fix for compiler-induced constant time issues when using clang.
 *
 * Clang can replace masks that are derived from a single secret bit by a conditional jump. Hide the origin of the mask.
 */
#if defined(__clang__)
#define CT_BARRIER(x) __asm__("" : "+r"(x))
#elif !defined(__GNUC__)
#define CT_BARRIER(x) ((x) ^= SNOVA_CT_ZERO)
#else
#define CT_BARRIER(x)
#endif

/**
 * GF(16) utilities
 */
#define gf16_expand(a) (((a) | ((a) << 3) | ((a) << 6) | ((a) << 9)) & 0x1111)
#define gf16_compress(a) (((a) & 0xf) ^ (((a) >> 3) & 0xe) ^ (((a) >> 6) & 0xe) ^ (((a) >> 7) & 0x1) ^ (((a) >> 9) & 0xe) ^ (((a) >> 10) & 0x3) ^ (((a) >> 12) & 0xe) ^ (((a) >> 13) & 0x7))

static inline uint16_t gf16_mul(uint16_t a, uint16_t b) {
	uint16_t prod = a * gf16_expand(b);
	return gf16_compress(prod);
}

// Access to packed byte arrays
static inline uint8_t get_gf(const uint8_t *packed, size_t idx) {
	return (packed[idx / 2] >> (4 * (idx & 1))) & 0xf;
}

static inline void add_gf(uint8_t *packed, size_t idx, uint8_t val) {
	packed[idx / 2] ^= val << (4 * (idx & 1));
}

/**
 * Packed rows, four elements per word
 */
typedef uint16_t gfw_t;

#define GFW_WORDS(n) (((n) + 3) / 4)

static inline uint8_t get_gfw(const gfw_t *row, size_t idx) {
	return (row[idx / 4] >> (4 * (idx & 3))) & 0xf;
}

static inline void add_gfw(gfw_t *row, size_t idx, uint8_t val) {
	row[idx / 4] ^= (gfw_t)(val << (4 * (idx & 3)));
}

// Multiply all elements of a packed word by x
#define GF_MULX(a, ones) ((((a) & ((ones) * 7)) << 1) ^ ((((a) >> 3) & (ones)) * 3))
#define gfw_mulx(a) ((gfw_t)GF_MULX((gfw_t)(a), 0x1111))
#define gf32_mulx(a) GF_MULX((uint32_t)(a), 0x11111111u)

// Rows of l * r elements. This is the size of a row of the whipped signature ( S^0 * X | S^1 * X | .. )
#define LRW GFW_WORDS(SNOVA_lr)

// Rows of o * l elements. This is the size of a row of T12
#define SNOVA_ol (SNOVA_o * SNOVA_l)
#define OLW GFW_WORDS(SNOVA_ol)

// Combined rows ( whipped signature | T12 ) as used by sign, with a multiple of four words
#define CRW ((LRW + OLW + 3) / 4 * 4)

/**
 * Operations on sets of l rows. All of these are inlined with a constant number of words per row. The stride is the distance
 * between consecutive rows, if different from the number of words that is used.
 *
 * Here each word of a packed row is extended to 64 bits, with one 16-bit field for each of the four bits of the multiplier c.
 *
 *  - As accumulator. Field b contains the sum of the words for which bit b of c is set, which postpones the reduction.
 *  - As multiples. Field b contains x^b * word. The product with c is the sum of the fields for which bit b of c is set.
 *
 * In both cases the multiplication by c consists of a single AND with gf_mask(c), and does not depend on c for the timing.
 */
#define FIELD_ONES 0x0001000100010001ULL

static inline uint64_t gf_mask(uint64_t c) {
	// Move bit b to the start of field b. Uses shifts as compilers can vectorize these more easily than 64-bit multiplications
	c |= c << 15;
	c |= c << 30;
	c &= FIELD_ONES;
	CT_BARRIER(c);
	return (c << 16) - c;
}

/**
 * Table of gf_mask(c), can only be used for public elements
 */
#define FIELD_MASK(c)                                                              ((((c) & 1) * 0xffffULL) | ((((c) >> 1) & 1) * 0xffff0000ULL) |                 (((c) >> 2 & 1) * 0xffff00000000ULL) | (((c) >> 3 & 1) * 0xffff000000000000ULL))

static const uint64_t public_mask[16] = {
	FIELD_MASK(0), FIELD_MASK(1), FIELD_MASK(2), FIELD_MASK(3), FIELD_MASK(4), FIELD_MASK(5), FIELD_MASK(6), FIELD_MASK(7),
	FIELD_MASK(8), FIELD_MASK(9), FIELD_MASK(10), FIELD_MASK(11), FIELD_MASK(12), FIELD_MASK(13), FIELD_MASK(14), FIELD_MASK(15)
};

/**
 * acc += P * rows, for a single l x l block P of the public matrix. The scratch space extended has l * words elements.
 */
static inline void mul_right(uint64_t *restrict acc, uint64_t *restrict extended, const uint8_t *restrict P,
                             const gfw_t *restrict rows, int words) {
	SNOVA_VECTORIZE
	for (int w = 0; w < SNOVA_l * words; w++) {
		uint64_t val = rows[w];
		val |= val << 16;
		extended[w] = val | (val << 32);
	}
	for (int i1 = 0; i1 < SNOVA_l; i1++) {
		uint64_t masks[SNOVA_l];
		for (int k1 = 0; k1 < SNOVA_l; k1++) {
			masks[k1] = public_mask[P[i1 * SNOVA_l + k1]];
		}
		SNOVA_VECTORIZE
		for (int w = 0; w < words; w++) {
			uint64_t sum = acc[i1 * words + w];
			for (int k1 = 0; k1 < SNOVA_l; k1++) {
				sum ^= extended[k1 * words + w] & masks[k1];
			}
			acc[i1 * words + w] = sum;
		}
	}
}

/**
 * Reduce the l accumulators to packed rows and add these to res
 */
static inline void add_reduced(gfw_t *restrict res, const uint64_t *restrict acc, int words) {
	SNOVA_VECTORIZE
	for (int w = 0; w < SNOVA_l * words; w++) {
		gfw_t val = gfw_mulx(acc[w] >> 48) ^ (gfw_t)(acc[w] >> 32);
		val = gfw_mulx(val) ^ (gfw_t)(acc[w] >> 16);
		res[w] ^= gfw_mulx(val) ^ (gfw_t)acc[w];
	}
}

static inline uint64_t word_multiples(uint64_t val0) {
	uint64_t val1 = GF_MULX(val0, 0x1111);
	uint64_t val2 = GF_MULX(val1, 0x1111);
	uint64_t val3 = GF_MULX(val2, 0x1111);
	return val0 | (val1 << 16) | (val2 << 32) | (val3 << 48);
}

static inline gfw_t fold_fields(uint64_t sum) {
	sum ^= sum >> 32;
	sum ^= sum >> 16;
	return (gfw_t)sum;
}

static inline void rows_to_multiples(uint64_t *restrict multiples, const gfw_t *restrict rows, int words) {
	SNOVA_VECTORIZE
	for (int w = 0; w < SNOVA_l * words; w++) {
		multiples[w] = word_multiples(rows[w]);
	}
}

/**
 * res += sum_k1 c[k1] * rows[k1], with masks[k1] = gf_mask(c[k1])
 */
static inline void add_product(gfw_t *restrict res, const uint64_t *restrict masks, const uint64_t *restrict multiples, int stride,
                               int words) {
	SNOVA_VECTORIZE
	for (int w = 0; w < words; w++) {
		uint64_t sum = 0;
		for (int k1 = 0; k1 < SNOVA_l; k1++) {
			sum ^= multiples[k1 * stride + w] & masks[k1];
		}
		res[w] ^= fold_fields(sum);
	}
}

/**
 * res += C^t * rows, where C consists of l packed rows with num_cols elements
 */
static inline void mul_left(gfw_t *restrict res, const gfw_t *restrict C, int c_stride, int num_cols,
                            const uint64_t *restrict multiples, int stride, int words) {
	uint64_t masks[SNOVA_l];
	uint64_t elements[SNOVA_l] = {0};

	for (int col = 0; col < num_cols; ++col) {
		if (col % 4 == 0) {
			for (int k1 = 0; k1 < SNOVA_l; k1++) {
				elements[k1] = C[k1 * c_stride + col / 4];
			}
		}
		for (int k1 = 0; k1 < SNOVA_l; k1++) {
			masks[k1] = gf_mask(elements[k1] & 0xf);
			elements[k1] >>= 4;
		}
		add_product(&res[col * words], masks, multiples, stride, words);
	}
}

/**
 * res += M^t * rows, for a single l x l block M of the public matrix
 */
static inline void mul_left_block(gfw_t *restrict res, const uint8_t *restrict M, const uint64_t *restrict multiples, int stride,
                                  int words) {
	uint64_t masks[SNOVA_l];

	for (int i1 = 0; i1 < SNOVA_l; i1++) {
		for (int k1 = 0; k1 < SNOVA_l; k1++) {
			masks[k1] = public_mask[M[k1 * SNOVA_l + i1]];
		}
		add_product(&res[i1 * words], masks, multiples, stride, words);
	}
}

/**
 * Calculate the l x (l * r) matrix ( S^0 * X | S^1 * X | .. ) with X block idx of the packed signature.
 */
static SNOVA_NOINLINE void whip_sig(gfw_t *whipped, int stride, const uint8_t *sig, int idx) {
	uint8_t X[SNOVA_lr];
	uint16_t sum[SNOVA_r];

	for (int i1 = 0; i1 < SNOVA_lr; i1++) {
		X[i1] = get_gf(sig, idx * SNOVA_lr + i1);
	}

	for (int i1 = 0; i1 < SNOVA_l; i1++) {
		memset(&whipped[i1 * stride], 0, LRW * sizeof(gfw_t));
	}
	for (int ab = 0; ab < SNOVA_l; ab++)
		for (int i1 = 0; i1 < SNOVA_l; i1++) {
			memset(sum, 0, sizeof(sum));
			for (int k1 = 0; k1 < SNOVA_l; k1++)
				for (int j1 = 0; j1 < SNOVA_r; j1++) {
					sum[j1] ^= gf_Sx[ab * SNOVA_l2 + i1 * SNOVA_l + k1] * X[k1 * SNOVA_r + j1];
				}
			for (int j1 = 0; j1 < SNOVA_r; j1++) {
				add_gfw(&whipped[i1 * stride], ab * SNOVA_r + j1, gf16_compress(sum[j1]));
			}
		}
}

/**
 * Position the expander at the start of the P11, P12 or P21 data for index mi.
 */
#define goto_P11(instance, mi) snova_pk_expander_goto(instance, (mi) * SNOVA_v * SNOVA_v * SNOVA_l2)
#define goto_P12(instance, mi) snova_pk_expander_goto(instance, (SNOVA_m1 * SNOVA_v + (mi) * SNOVA_o) * SNOVA_v * SNOVA_l2)
#define goto_P21(instance, mi) snova_pk_expander_goto(instance, (SNOVA_m1 * SNOVA_n + (mi) * SNOVA_o) * SNOVA_v * SNOVA_l2)

/**
 * Expand T12 to packed rows. Uses that the blocks of T12 are symmetric.
 */
static SNOVA_NOINLINE void expand_T12(gfw_t *T12, int stride, const uint8_t *seed) {
	uint8_t coef[(SNOVA_o * SNOVA_v * SNOVA_l + 1) / 2];
	uint16_t sum;

	shake256(coef, sizeof(coef), seed, SEED_LENGTH_PRIVATE);
	for (int i1 = 0; i1 < SNOVA_v * SNOVA_l; i1++) {
		memset(&T12[i1 * stride], 0, OLW * sizeof(gfw_t));
	}

	for (int nv = 0; nv < SNOVA_v; nv++)
		for (int no = 0; no < SNOVA_o; no++)
			for (int i1 = 0; i1 < SNOVA_l; i1++)
				for (int j1 = 0; j1 < SNOVA_l; j1++) {
					sum = 0;
					for (int k1 = 0; k1 < SNOVA_l; k1++) {
						sum ^= get_gf(coef, (nv * SNOVA_o + no) * SNOVA_l + k1) * gf_Sx[(k1 * SNOVA_l + i1) * SNOVA_l + j1];
					}
					add_gfw(&T12[(nv * SNOVA_l + i1) * stride], no * SNOVA_l + j1, gf16_compress(sum));
				}
}

static SNOVA_NOINLINE void hash_combined(uint8_t *hash_out, const uint8_t *digest, const size_t len_digest,
        const uint8_t *pk_id, const uint8_t *salt) {
	shake_t state;
	shake256_init(&state);
	shake_absorb(&state, pk_id, BYTES_PK_HASH);
	shake_absorb(&state, digest, len_digest);
	shake_absorb(&state, salt, BYTES_SALT);
	shake_finalize(&state);
	shake_squeeze(hash_out, BYTES_HASH, &state);
}

/**
 * Genkey
 */

// Rows of T12 as used by genkey, with a multiple of four words
#define GRW ((OLW + 3) / 4 * 4)

/**
 * res += P * T12 for a single row of blocks of P11 or P21
 */
static SNOVA_NOINLINE void add_P_T12(gfw_t *res, const gfw_t *T12, snova_pk_expander_t *instance) {
	uint64_t acc[SNOVA_l * GRW] = {0};
	uint64_t extended[SNOVA_l * GRW];
	uint8_t P[SNOVA_l2];

	for (int nk = 0; nk < SNOVA_v; nk++) {
		snova_pk_expander_squeeze(P, SNOVA_l2, instance);
		mul_right(acc, extended, P, &T12[nk * SNOVA_l * GRW], GRW);
	}
	add_reduced(res, acc, GRW);
}

/**
 * P22 += T12^t * F12 for a single row of blocks
 */
static SNOVA_NOINLINE void add_T12_F12(gfw_t *P22, const gfw_t *T12, const gfw_t *F12) {
	uint64_t multiples[SNOVA_l * GRW];

	rows_to_multiples(multiples, F12, GRW);
	mul_left(P22, T12, GRW, SNOVA_ol, multiples, GRW, GRW);
}

/**
 * P22 += T12^t * P12, calculated as the transpose of P12^t * T12
 */
static SNOVA_NOINLINE void add_T12_P12(gfw_t *P22, const gfw_t *T12, snova_pk_expander_t *instance) {
	uint64_t multiples[SNOVA_l * GRW];
	gfw_t sum[SNOVA_ol * GRW] = {0};
	uint8_t P[SNOVA_l2];

	for (int nj = 0; nj < SNOVA_v; nj++) {
		rows_to_multiples(multiples, &T12[nj * SNOVA_l * GRW], GRW);
		for (int ni = 0; ni < SNOVA_o; ni++) {
			snova_pk_expander_squeeze(P, SNOVA_l2, instance);
			mul_left_block(&sum[ni * SNOVA_l * GRW], P, multiples, GRW, GRW);
		}
	}

	for (int i1 = 0; i1 < SNOVA_ol; i1++)
		for (int j1 = 0; j1 < SNOVA_ol; j1++) {
			add_gfw(&P22[j1 * GRW], i1, get_gfw(&sum[i1 * GRW], j1));
		}
}

/**
 * Calculate P22 = T12^t * (P11 * T12 + P12) + P21 * T12
 */
static SNOVA_NOINLINE void calc_P22(uint8_t *pk_P22, const gfw_t *T12, const uint8_t *pk_seed) {
	gfw_t P22[SNOVA_ol * GRW];
	gfw_t F12[SNOVA_l * GRW];
	snova_pk_expander_t instance;
	size_t idx = 0;

	snova_pk_expander_init(&instance, pk_seed, SEED_LENGTH_PUBLIC);

	for (int mi = 0; mi < SNOVA_m1; mi++) {
		memset(P22, 0, sizeof(P22));

		// T12^t * P11 * T12
		goto_P11(&instance, mi);
		for (int nj = 0; nj < SNOVA_v; nj++) {
			memset(F12, 0, sizeof(F12));
			add_P_T12(F12, T12, &instance);
			add_T12_F12(P22, &T12[nj * SNOVA_l * GRW], F12);
		}

		// T12^t * P12
		goto_P12(&instance, mi);
		add_T12_P12(P22, T12, &instance);

		// P21 * T12
		goto_P21(&instance, mi);
		for (int nk = 0; nk < SNOVA_o; nk++) {
			add_P_T12(&P22[nk * SNOVA_l * GRW], T12, &instance);
		}

		// Output
		for (int nk = 0; nk < SNOVA_o; nk++)
			for (int ni = 0; ni < SNOVA_o; ni++)
				for (int i1 = 0; i1 < SNOVA_l2; i1++) {
					uint8_t val = get_gfw(&P22[(nk * SNOVA_l + i1 / SNOVA_l) * GRW], ni * SNOVA_l + i1 % SNOVA_l);
					if (idx & 1) {
						pk_P22[idx / 2] ^= val << 4;
					} else {
						pk_P22[idx / 2] = val;
					}
					idx++;
				}
	}

	snova_pk_expander_free(&instance);
}

/**
 * Reduced memory version of genkey.
 */
static SNOVA_NOINLINE int genkeys_impl(uint8_t *pk, uint8_t *sk, const uint8_t *seed) {
	gfw_t T12[SNOVA_v * SNOVA_l * GRW];

	expand_T12(T12, GRW, seed + SEED_LENGTH_PUBLIC);
	calc_P22(pk + SEED_LENGTH_PUBLIC, T12, seed);

	/**
	 * Output public and secret keys
	 */
	memcpy(pk, seed, SEED_LENGTH_PUBLIC);
	memcpy(sk, seed, SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE);

	shake256(sk + SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE, BYTES_PK_HASH, pk, BYTES_PK);

#if !SNOVA_NO_CLEAR_STACK
	// T12 may lie at the top of the frame, above the part that clear_stack_genkeys clears
	snova_secure_clear(T12, sizeof(T12));
#endif

	return 0;
}

/**
 * Stack sizes, in bytes, of the arrays of the functions that handle secrets, including those of the functions they call
 */
#define STACK_EXPAND_T12 ((SNOVA_o * SNOVA_v * SNOVA_l + 1) / 2)
#define STACK_MUL_LEFT (2 * sizeof(uint64_t[SNOVA_l]))

#define STACK_ADD_P_T12 (2 * sizeof(uint64_t[SNOVA_l * GRW]) + SNOVA_l2)
#define STACK_ADD_T12_F12 (sizeof(uint64_t[SNOVA_l * GRW]) + STACK_MUL_LEFT)
#define STACK_ADD_T12_P12 (sizeof(uint64_t[SNOVA_l * GRW]) + sizeof(gfw_t[SNOVA_ol * GRW]) + SNOVA_l2 + sizeof(uint64_t[SNOVA_l]))
#define STACK_CALC_P22                                                                           \
	(sizeof(gfw_t[SNOVA_ol * GRW]) + sizeof(gfw_t[SNOVA_l * GRW]) + sizeof(snova_pk_expander_t) + \
	 STACK_MAX(STACK_ADD_P_T12, STACK_MAX(STACK_ADD_T12_F12, STACK_ADD_T12_P12)))
#define STACK_GENKEYS \
	(sizeof(gfw_t[SNOVA_v * SNOVA_l * GRW]) + STACK_MAX(STACK_EXPAND_T12, STACK_MAX(STACK_CALC_P22, sizeof(shake_t))))

DEFINE_CLEAR_STACK(clear_stack_genkeys, STACK_GENKEYS)

int SNOVA_NAMESPACE(genkeys)(uint8_t *pk, uint8_t *sk, const uint8_t *seed) {
	int res = genkeys_impl(pk, sk, seed);
	clear_stack_genkeys();

	return res;
}

/**
 * Evaluation of the public map. Shared by sign and verify
 */

/**
 * Units of r consecutive elements, packed in 32 bits
 */
_Static_assert(SNOVA_r <= 8, "Unsupported SNOVA_r");

/**
 * Split a packed row of l * r elements in l units and add these
 */
static inline uint32_t fold_row(const gfw_t *row) {
	uint32_t sum = 0;

	for (int b1 = 0; b1 < SNOVA_l; b1++) {
		int first = b1 * SNOVA_r;
		uint64_t val = 0;
		for (int w = 0; w < (first % 4 + SNOVA_r + 3) / 4; w++) {
			val |= (uint64_t)row[first / 4 + w] << (16 * w);
		}
		sum ^= (uint32_t)((val >> (4 * (first % 4))) & ((1ULL << (4 * SNOVA_r)) - 1));
	}
	return sum;
}

/**
 * Apply q to packed rows of l * r elements: res[i1] = sum_b1 q[b1] * rows[i1][b1], with the result in units of r elements.
 * The l public elements q are in expanded form.
 */
static inline void apply_q(uint32_t *restrict res, const gfw_t *restrict rows, int num_rows, const uint8_t *restrict q) {
	gfw_t masks[4][LRW] = {0};
	gfw_t prod[LRW];

	for (int b1 = 0; b1 < SNOVA_l; b1++)
		for (int b = 0; b < 4; b++) {
			// Mask for the elements b1 * r .. b1 * r + r - 1
			uint64_t mask = ((1ULL << (4 * SNOVA_r)) - 1) * ((q[b1] >> b) & 1) << (4 * (b1 * SNOVA_r % 4));
			for (int w = 0; w < (b1 * SNOVA_r % 4 + SNOVA_r + 3) / 4; w++) {
				masks[b][b1 * SNOVA_r / 4 + w] |= (gfw_t)(mask >> (16 * w));
			}
		}

	for (int i1 = 0; i1 < num_rows; i1++) {
		for (int w = 0; w < LRW; w++) {
			gfw_t val = rows[i1 * LRW + w];
			gfw_t sum = gfw_mulx(val & masks[3][w]) ^ (val & masks[2][w]);
			sum = gfw_mulx(sum) ^ (val & masks[1][w]);
			prod[w] = gfw_mulx(sum) ^ (val & masks[0][w]);
		}
		res[i1] = fold_row(prod);
	}
}

/**
 * Masks of r public elements, which are in expanded form. Element i1 of masks[b] is 15 if bit b of elements[i1] is set.
 */
static inline void public_masks(uint32_t *masks, const uint8_t *elements, int stride) {
	uint32_t sum[4] = {0};

	for (int i1 = 0; i1 < SNOVA_r; i1++)
		for (int b = 0; b < 4; b++) {
			sum[b] |= (((uint32_t)elements[i1 * stride] >> b) & 1) << (4 * i1);
		}
	for (int b = 0; b < 4; b++) {
		masks[b] = sum[b] * 15;
	}
}

/**
 * Inner products of units with r public elements: res[i1] = sum_k1 units[i1][k1] * element[k1]
 */
static inline void inner_products(uint16_t *restrict res, const uint32_t *restrict units, int num, const uint32_t *restrict masks) {
	for (int i1 = 0; i1 < num; i1++) {
		uint32_t val = units[i1];
		uint32_t sum = gf32_mulx(val & masks[3]) ^ (val & masks[2]);
		sum = gf32_mulx(sum) ^ (val & masks[1]);
		sum = gf32_mulx(sum) ^ (val & masks[0]);
		sum ^= sum >> 16;
		sum ^= sum >> 8;
		sum ^= sum >> 4;
		res[i1] = sum & 0xf;
	}
}

/**
 * Apply A, B, q1 and q2, aka E matrix. Adds the contribution of mi_prime to the packed hash.
 */
static SNOVA_NOINLINE void apply_E(uint8_t *hash, const gfw_t *whipped_F, int mi_prime) {
	gfw_t rows[SNOVA_r * LRW];
	uint32_t units[SNOVA_r];
	uint32_t masks_B[4];
	uint16_t temp[SNOVA_r];
	uint16_t sum[SNOVA_r];

	for (int alpha = 0; alpha < SNOVA_alpha; ++alpha) {
		int mi = (mi_prime + SNOVA_m1 * SNOVA_alpha - alpha) % SNOVA_m1;
		int mi_alpha = mi * SNOVA_alpha + alpha;

		if (mi >= SNOVA_o) {
			continue;
		}

		// Apply q1 using Horner's method. The elements of q1 are public
		memset(rows, 0, sizeof(rows));
		for (int b = 3; b >= 0; b--) {
			for (int w = 0; w < SNOVA_r * LRW; w++) {
				rows[w] = gfw_mulx(rows[w]);
			}
			for (int a1 = 0; a1 < SNOVA_l; ++a1) {
				if ((fixedq1[mi_alpha * SNOVA_l + a1] >> b) & 1) {
					for (int w = 0; w < SNOVA_r * LRW; w++) {
						rows[w] ^= whipped_F[a1 * SNOVA_r * LRW + w];
					}
				}
			}
		}

		apply_q(units, rows, SNOVA_r, &fixedq2[mi_alpha * SNOVA_l]);

		// A and B
		for (int j1 = 0; j1 < SNOVA_l; j1++) {
			public_masks(masks_B, &fixedBm[mi_alpha * SNOVA_lr + j1], SNOVA_l);
			inner_products(temp, units, SNOVA_r, masks_B);

			for (int i1 = 0; i1 < SNOVA_r; i1++) {
				uint16_t val = 0;
				for (int k1 = 0; k1 < SNOVA_r; k1++) {
					val ^= gf16_expand(fixedAm[mi_alpha * SNOVA_r2 + i1 * SNOVA_r + k1]) * temp[k1];
				}
				sum[i1] = val;
			}
			for (int i1 = 0; i1 < SNOVA_r; i1++) {
				add_gf(hash, mi * SNOVA_lr + i1 * SNOVA_l + j1, gf16_compress(sum[i1]));
			}
		}
	}
}

/**
 * Sign
 */

// Whipped F12 and F21 for a single mi_prime. Contains o * l rows
#define WHIPPED_FO_WORDS (SNOVA_ol * LRW)

/**
 * Process P11 for a single mi_prime
 */
static SNOVA_NOINLINE void sign_P11(gfw_t *whipped_F11, gfw_t *whipped_F12, gfw_t *whipped_F21, const gfw_t *combined,
                                    snova_pk_expander_t *instance) {
	// Contains either the accumulators or the multiples
	uint64_t work[SNOVA_l * CRW];
	uint64_t extended[SNOVA_l * CRW];
	gfw_t rows[SNOVA_l * CRW];
	uint8_t P[SNOVA_l2];

	for (int ni = 0; ni < SNOVA_v; ++ni) {
		const gfw_t *whipped_ni = &combined[ni * SNOVA_l * CRW];
		const gfw_t *T12_ni = whipped_ni + LRW;

		// rows = P11 * ( whipped | T12 )
		memset(work, 0, sizeof(work));
		for (int nj = 0; nj < SNOVA_v; ++nj) {
			snova_pk_expander_squeeze(P, SNOVA_l2, instance);
			mul_right(work, extended, P, &combined[nj * SNOVA_l * CRW], CRW);
		}
		memset(rows, 0, sizeof(rows));
		add_reduced(rows, work, CRW);

		// whipped^t * P11 * whipped and T12^t * P11 * whipped
		rows_to_multiples(work, rows, CRW);
		mul_left(whipped_F11, whipped_ni, CRW, SNOVA_lr, work, CRW, LRW);
		mul_left(whipped_F21, T12_ni, CRW, SNOVA_ol, work, CRW, LRW);

		// (P11 * T12)^t * whipped
		rows_to_multiples(work, whipped_ni, CRW);
		mul_left(whipped_F12, rows + LRW, CRW, SNOVA_ol, work, CRW, LRW);
	}
}

/**
 * Process P12 for a single mi_prime
 */
static SNOVA_NOINLINE void sign_P12(gfw_t *whipped_F12, const gfw_t *combined, snova_pk_expander_t *instance) {
	uint64_t multiples[SNOVA_l * CRW];
	uint8_t P[SNOVA_l2];

	for (int nj = 0; nj < SNOVA_v; ++nj) {
		rows_to_multiples(multiples, &combined[nj * SNOVA_l * CRW], CRW);
		for (int no = 0; no < SNOVA_o; no++) {
			snova_pk_expander_squeeze(P, SNOVA_l2, instance);
			mul_left_block(&whipped_F12[no * SNOVA_l * LRW], P, multiples, CRW, LRW);
		}
	}
}

/**
 * Process P21 for a single mi_prime
 */
static SNOVA_NOINLINE void sign_P21(gfw_t *whipped_F21, const gfw_t *combined, snova_pk_expander_t *instance) {
	uint64_t acc[SNOVA_l * CRW];
	uint64_t extended[SNOVA_l * CRW];
	gfw_t rows[SNOVA_l * CRW];
	uint8_t P[SNOVA_l2];

	for (int no = 0; no < SNOVA_o; no++) {
		// Only the first part of P21 * ( whipped | T12 ) is used
		memset(acc, 0, sizeof(acc));
		for (int nj = 0; nj < SNOVA_v; ++nj) {
			snova_pk_expander_squeeze(P, SNOVA_l2, instance);
			mul_right(acc, extended, P, &combined[nj * SNOVA_l * CRW], CRW);
		}
		memset(rows, 0, sizeof(rows));
		add_reduced(rows, acc, CRW);
		for (int i1 = 0; i1 < SNOVA_l; i1++)
			for (int w = 0; w < LRW; w++) {
				whipped_F21[(no * SNOVA_l + i1) * LRW + w] ^= rows[i1 * CRW + w];
			}
	}
}

/**
 * Calculate the vinegar dependent data: The constant terms of the equations are added to rhs.
 * The data needed to create the matrix is written to whipped_F12 and whipped_F21.
 */
static SNOVA_NOINLINE void sign_calc_F(uint8_t *rhs, gfw_t *whipped_F12, gfw_t *whipped_F21, const uint8_t *sig,
                                       const uint8_t *sk) {
	gfw_t combined[SNOVA_v * SNOVA_l * CRW] = {0};
	gfw_t whipped_F11[SNOVA_lr * LRW];
	snova_pk_expander_t instance;

	expand_T12(combined + LRW, CRW, sk + SEED_LENGTH_PUBLIC);
	for (int ni = 0; ni < SNOVA_v; ++ni) {
		whip_sig(&combined[ni * SNOVA_l * CRW], CRW, sig, ni);
	}

	memset(whipped_F12, 0, SNOVA_m1 * WHIPPED_FO_WORDS * sizeof(gfw_t));
	memset(whipped_F21, 0, SNOVA_m1 * WHIPPED_FO_WORDS * sizeof(gfw_t));
	snova_pk_expander_init(&instance, sk, SEED_LENGTH_PUBLIC);

	for (int mi_prime = 0; mi_prime < SNOVA_m1; ++mi_prime) {
		gfw_t *whipped_F12_mi = &whipped_F12[mi_prime * WHIPPED_FO_WORDS];
		gfw_t *whipped_F21_mi = &whipped_F21[mi_prime * WHIPPED_FO_WORDS];

		memset(whipped_F11, 0, sizeof(whipped_F11));

		goto_P11(&instance, mi_prime);
		sign_P11(whipped_F11, whipped_F12_mi, whipped_F21_mi, combined, &instance);
		goto_P12(&instance, mi_prime);
		sign_P12(whipped_F12_mi, combined, &instance);
		goto_P21(&instance, mi_prime);
		sign_P21(whipped_F21_mi, combined, &instance);

		apply_E(rhs, whipped_F11, mi_prime);
	}

	snova_pk_expander_free(&instance);
}

// Number of equations and variables of the linear system
#define SNOVA_olr (SNOVA_o * SNOVA_lr)

// Packed rows of the linear system. Operations on rows use a multiple of 8 words
#define OLRW GFW_WORDS(SNOVA_olr)
#define OLRW_PAD ((OLRW + 7) / 8 * 8)

/**
 * Row of the linear system. This is created in units of r elements and then converted to a packed row in place.
 * Element (no, tj1, tj2) of a row is element tj2 of unit no * l + tj1.
 */
typedef union {
	uint32_t units[SNOVA_ol];
	gfw_t words[OLRW_PAD];
} system_row_t;

#define NUM_ROWS (SNOVA_ROW_GROUP * SNOVA_l)

/**
 * Q = sum_j q[j] * S^j in expanded form
 */
static inline void public_Q(uint16_t *restrict Q, const uint8_t *restrict q) {
	memset(Q, 0, SNOVA_l2 * sizeof(uint16_t));
	for (int j1 = 0; j1 < SNOVA_l; j1++)
		for (int i1 = 0; i1 < SNOVA_l2; i1++) {
			Q[i1] ^= gf16_expand(q[j1]) * gf_S[j1 * SNOVA_l2 + i1];
		}
	for (int i1 = 0; i1 < SNOVA_l2; i1++) {
		Q[i1] = gf16_compress(Q[i1]);
		Q[i1] = gf16_expand(Q[i1]);
	}
}

/**
 * Multiply the blocks of l elements of val by the symmetric matrix Q. Each element of the result is repeated 8 times.
 */
static inline void apply_Q(uint32_t *restrict res, const uint16_t *restrict val, const uint16_t *restrict Q) {
	for (int no = 0; no < SNOVA_o; no++) {
		uint16_t prod[SNOVA_l] = {0};

		for (int k1 = 0; k1 < SNOVA_l; k1++)
			for (int j1 = 0; j1 < SNOVA_l; j1++) {
				prod[j1] ^= val[no * SNOVA_l + k1] * Q[k1 * SNOVA_l + j1];
			}
		for (int j1 = 0; j1 < SNOVA_l; j1++) {
			uint32_t sum = gf16_compress(prod[j1]);
			sum |= sum << 4;
			sum |= sum << 8;
			res[no * SNOVA_l + j1] = sum | (sum << 16);
		}
	}
}

/**
 * row[i1] += val12[i1] * B + val21[i1] * A, where A and B are r public elements given as masks
 */
static inline void add_outer(uint32_t *restrict row, const uint32_t *restrict val12, const uint32_t *restrict B,
                             const uint32_t *restrict val21, const uint32_t *restrict A) {
	for (int i1 = 0; i1 < SNOVA_ol; i1++) {
		uint32_t sum = (val12[i1] & B[3]) ^ (val21[i1] & A[3]);
		sum = gf32_mulx(sum) ^ (val12[i1] & B[2]) ^ (val21[i1] & A[2]);
		sum = gf32_mulx(sum) ^ (val12[i1] & B[1]) ^ (val21[i1] & A[1]);
		row[i1] ^= gf32_mulx(sum) ^ (val12[i1] & B[0]) ^ (val21[i1] & A[0]);
	}
}

/**
 * Create the rows (mi, ti1, ti2) of the linear system for ti1 = first .. last - 1 and all ti2, without the constant term.
 */
static SNOVA_NOINLINE SNOVA_SHORT_VECTORS void sign_create_rows(system_row_t *rows, const gfw_t *whipped_F12,
        const gfw_t *whipped_F21, int mi, int first, int last) {
	uint32_t units[SNOVA_ol];
	uint16_t temp[SNOVA_ol];
	uint32_t val12[SNOVA_ROW_GROUP][SNOVA_ol];
	uint32_t val21[SNOVA_ol];
	uint32_t masks_A[SNOVA_ROW_GROUP][4];
	uint32_t masks_B[4];
	uint16_t Q1[SNOVA_l2];
	uint16_t Q2[SNOVA_l2];

	memset(rows, 0, NUM_ROWS * sizeof(system_row_t));

	for (int alpha = 0; alpha < SNOVA_alpha; ++alpha) {
		int mi_prime = i_prime(mi, alpha);
		int mi_alpha = mi * SNOVA_alpha + alpha;
		const uint8_t *q1 = &fixedq1[mi_alpha * SNOVA_l];
		const uint8_t *q2 = &fixedq2[mi_alpha * SNOVA_l];

		public_Q(Q1, q1);
		public_Q(Q2, q2);

		// F12
		apply_q(units, &whipped_F12[mi_prime * WHIPPED_FO_WORDS], SNOVA_ol, q1);
		for (int ti1 = first; ti1 < last; ti1++) {
			public_masks(masks_A[ti1 - first], &fixedAm[mi_alpha * SNOVA_r2 + ti1 * SNOVA_r], 1);
			inner_products(temp, units, SNOVA_ol, masks_A[ti1 - first]);
			apply_Q(val12[ti1 - first], temp, Q2);
		}

		// F21
		apply_q(units, &whipped_F21[mi_prime * WHIPPED_FO_WORDS], SNOVA_ol, q2);
		for (int ti2 = 0; ti2 < SNOVA_l; ti2++) {
			public_masks(masks_B, &fixedBm[mi_alpha * SNOVA_lr + ti2], SNOVA_l);
			inner_products(temp, units, SNOVA_ol, masks_B);
			apply_Q(val21, temp, Q1);

			for (int ti1 = first; ti1 < last; ti1++) {
				add_outer(rows[(ti1 - first) * SNOVA_l + ti2].units, val12[ti1 - first], masks_B, val21, masks_A[ti1 - first]);
			}
		}
	}

	// Convert to packed rows. The output never overtakes the input
	for (int row = 0; row < (last - first) * SNOVA_l; row++) {
		uint64_t buffer = 0;
		int num_bits = 0;
		int w = 0;

		for (int i1 = 0; i1 < SNOVA_ol; i1++) {
			buffer |= (uint64_t)rows[row].units[i1] << num_bits;
			num_bits += 4 * SNOVA_r;
			while (num_bits >= 16) {
				rows[row].words[w++] = (gfw_t)buffer;
				buffer >>= 16;
				num_bits -= 16;
			}
		}
		if (num_bits) {
			rows[row].words[w++] = (gfw_t)buffer;
		}
		while (w < OLRW_PAD) {
			rows[row].words[w++] = 0;
		}
	}
}

/**
 * Upper triangular matrix. Row i starts at the word that contains column i.
 *
 * As operations on rows use a multiple of 8 words these also access words before and after row i. These words are always inside
 * the matrix, for this purpose words have been added after the last row.
 */
#define TRI_OFFSET(i) ((i) * OLRW - 2 * ((i) / 4) * ((i) / 4 - 1) - ((i) % 4) * ((i) / 4))
#define TRI_WORDS (TRI_OFFSET(SNOVA_olr) + OLRW_PAD - OLRW)

// Offset of column zero of row i
#define TRI_COL0(i) (TRI_OFFSET(i) - (i) / 4)

/**
 * Constant time GF(16) inverse, maps 0 to 0.
 *
 * Use that x^q = x and therefore x^(q-2) = x^-1
 */
static inline uint16_t ct_gf_inverse(uint16_t val) {
	uint16_t fact = val;
	uint16_t res = 1;

	for (int i = 0; i < 3; i++) {
		fact = gf16_mul(fact, fact);
		res = gf16_mul(res, fact);
	}
	return res;
}

// Constant time, returns 1 if the 4-bit val is not zero and 0 otherwise
static inline uint32_t ct_is_not_zero(uint32_t val) {
	val = (val + 15) >> 4;
	CT_BARRIER(val);
	return val;
}

// Constant time, returns 1 if a == b and 0 otherwise, for a, b < 2^31
static inline uint32_t ct_is_equal(uint32_t a, uint32_t b) {
	uint32_t val = ((a ^ b) - 1) >> 31;
	CT_BARRIER(val);
	return val;
}

/**
 * Get element idx of a row, for a secret idx. Returns zero if idx is out of range.
 */
static inline uint8_t ct_get_gfw(const gfw_t *row, uint32_t idx) {
	gfw_t val = 0;
	uint8_t res = 0;

	for (uint32_t w = 0; w < OLRW; w++) {
		val ^= (gfw_t)(row[w] * ct_is_equal(w, idx / 4));
	}
	for (uint32_t i = 0; i < 4; i++) {
		res ^= ((val >> (4 * i)) & 0xf) * ct_is_equal(i, idx % 4);
	}
	return res;
}

/**
 * The multiples x^b * row for b = 0..3, for all blocks of 8 words starting with the block that contains column i.
 * Words that are not in the range start .. OLRW - 1 are replaced by zero.
 */
static inline void system_multiples(gfw_t multiples[4][OLRW_PAD], const gfw_t *restrict row, int i, int start) {
	for (int first = i / 32 * 8; first < OLRW_PAD; first += 8)
		SNOVA_VECTORIZE
		for (int w = first; w < first + 8; w++) {
			gfw_t val0 = (w >= start && w < OLRW) ? row[w] : 0;
			gfw_t val1 = gfw_mulx(val0);
			gfw_t val2 = gfw_mulx(val1);
			multiples[0][w] = val0;
			multiples[1][w] = val1;
			multiples[2][w] = val2;
			multiples[3][w] = gfw_mulx(val2);
		}
}

/**
 * row += c * multiples, for all blocks of 8 words starting with the block that contains column i, with mask = gf_mask(c)
 */
static inline void system_muladd(gfw_t *restrict row, gfw_t multiples[4][OLRW_PAD], uint64_t mask, int i) {
	gfw_t mask0 = (gfw_t)mask;
	gfw_t mask1 = (gfw_t)(mask >> 16);
	gfw_t mask2 = (gfw_t)(mask >> 32);
	gfw_t mask3 = (gfw_t)(mask >> 48);

	for (int first = i / 32 * 8; first < OLRW_PAD; first += 8)
		SNOVA_VECTORIZE
		for (int w = first; w < first + 8; w++) {
			row[w] ^= (multiples[0][w] & mask0) ^ (multiples[1][w] & mask1) ^
			          (multiples[2][w] & mask2) ^ (multiples[3][w] & mask3);
		}
}

/**
 * Gaussian elimination in constant time, adds num_rows rows to the triangular matrix. Overwrites the rows.
 *
 * Row i of the matrix is either zero, or has a one in column i and zeros in the columns before that.
 *
 *  - Eliminate elements of the new rows, in order of the columns, using the nonzero rows of the matrix.
 *  - Normalize each new row such that the first nonzero element is one. Eliminate the elements in the column of this element
 *    from the remaining new rows. Store the row as row i, where i is the column of the element. Row i of the matrix must have
 *    been zero, otherwise element i of the new row would have been eliminated.
 *
 * Returns nonzero if the new rows are linearly dependent. The linear system then has no unique solution.
 */
static SNOVA_NOINLINE SNOVA_SHORT_VECTORS int sign_add_rows(gfw_t *restrict tri, uint8_t *restrict tri_rhs,
        system_row_t *restrict rows, uint8_t *restrict rhs, int num_rows) {
	gfw_t multiples[4][OLRW_PAD];
	uint64_t rhs_multiples;
	uint64_t mask;
	uint32_t pivot;
	uint8_t val;
	int flag_redo = 0;

	// Use the rows of the matrix
	for (int i = 0; i < SNOVA_olr; ++i) {
		const gfw_t *tri_i = &tri[TRI_COL0(i)];

		system_multiples(multiples, tri_i, i, i / 4);
		rhs_multiples = word_multiples(tri_rhs[i]);
		for (int j = 0; j < num_rows; j++) {
			mask = gf_mask(get_gfw(rows[j].words, i));
			system_muladd(rows[j].words, multiples, mask, i);
			rhs[j] ^= (uint8_t)fold_fields(rhs_multiples & mask);
		}
	}

	for (int j = 0; j < num_rows; j++) {
		gfw_t *row = rows[j].words;
		uint32_t found = 0;
		uint8_t first_val = 0;

		// Find the first nonzero element
		pivot = 0;
		for (int i = 0; i < SNOVA_olr; ++i) {
			val = get_gfw(row, i);
			first_val ^= (1 ^ found) * val;
			found |= ct_is_not_zero(val);
			pivot += 1 ^ found;
		}
		flag_redo |= 1 ^ found;

		// Normalize
		val = (uint8_t)ct_gf_inverse(first_val);
		system_multiples(multiples, row, 0, 0);
		memset(row, 0, OLRW_PAD * sizeof(gfw_t));
		mask = gf_mask(val);
		system_muladd(row, multiples, mask, 0);
		rhs[j] = (uint8_t)fold_fields(word_multiples(rhs[j]) & mask);

		// Eliminate this element from the next rows
		system_multiples(multiples, row, 0, 0);
		rhs_multiples = word_multiples(rhs[j]);
		for (int k = j + 1; k < num_rows; k++) {
			mask = gf_mask(ct_get_gfw(rows[k].words, pivot));
			system_muladd(rows[k].words, multiples, mask, 0);
			rhs[k] ^= (uint8_t)fold_fields(rhs_multiples & mask);
		}

		// Store. The elements before the pivot are zero, so other rows do not change.
		// Adjacent rows overlap. Use a different order as immediately loading data that was just stored is slow.
		for (int start = 0; start < 4; start++)
			for (int i = start; i < SNOVA_olr; i += 4) {
				gfw_t *restrict tri_i = &tri[TRI_COL0(i)];
				gfw_t set = (gfw_t)(0 - ct_is_equal((uint32_t)i, pivot));

				for (int block = i / 32 * 8; block < OLRW_PAD; block += 8)
					SNOVA_VECTORIZE
					for (int w = block; w < block + 8; w++) {
						tri_i[w] ^= set & row[w];
					}
				tri_rhs[i] ^= set & rhs[j];
			}
	}

	return flag_redo;
}

/**
 * Create and solve the linear system. Adds the solution to the oil part of the signature, which must be zero on input.
 *
 * Returns nonzero if there is no unique solution.
 */
static SNOVA_NOINLINE int sign_solve(uint8_t *sig, const uint8_t *rhs, const gfw_t *whipped_F12, const gfw_t *whipped_F21) {
	gfw_t tri[TRI_WORDS];
	uint8_t tri_rhs[SNOVA_olr];
	system_row_t rows[NUM_ROWS];
	uint8_t rows_rhs[NUM_ROWS];
	int flag_redo = 0;

	memset(tri, 0, sizeof(tri));
	memset(tri_rhs, 0, sizeof(tri_rhs));

	for (int mi = 0; mi < SNOVA_o; ++mi)
		for (int first = 0; first < SNOVA_r; first += SNOVA_ROW_GROUP) {
			int last = first + SNOVA_ROW_GROUP < SNOVA_r ? first + SNOVA_ROW_GROUP : SNOVA_r;
			int num_rows = (last - first) * SNOVA_l;

			sign_create_rows(rows, whipped_F12, whipped_F21, mi, first, last);
			for (int i1 = 0; i1 < num_rows; i1++) {
				rows_rhs[i1] = get_gf(rhs, mi * SNOVA_lr + first * SNOVA_l + i1);
			}
			flag_redo |= sign_add_rows(tri, tri_rhs, rows, rows_rhs, num_rows);
		}

	// Back substitution. The result is not used if flag_redo is set.
	for (int i = SNOVA_olr - 1; i >= 0; --i) {
		const gfw_t *tri_i = &tri[TRI_COL0(i)];
		uint16_t sum = tri_rhs[i];

		for (int k = i + 1; k < SNOVA_olr; ++k) {
			uint16_t val = get_gf(sig, SNOVA_v * SNOVA_lr + k);
			sum ^= get_gfw(tri_i, k) * gf16_expand(val);
		}
		add_gf(sig, SNOVA_v * SNOVA_lr + i, gf16_compress(sum));
	}

	return flag_redo;
}

/**
 * Generate the vinegar values and set the oil values to zero
 */
static SNOVA_NOINLINE void sign_vinegar(uint8_t *sig, const uint8_t *sk_seed, const uint8_t *digest, size_t len_digest,
                                        const uint8_t *salt, uint8_t num_sign) {
	shake_t v_instance;

	memset(sig, 0, BYTES_GF(NUMGF_SIGNATURE));
	shake256_init(&v_instance);
	shake_absorb(&v_instance, sk_seed, SEED_LENGTH_PRIVATE);
	shake_absorb(&v_instance, digest, len_digest);
	shake_absorb(&v_instance, salt, BYTES_SALT);
	shake_absorb(&v_instance, &num_sign, 1);
	shake_finalize(&v_instance);
	shake_squeeze(sig, NUM_GEN_SEC_BYTES, &v_instance);
#if (SNOVA_v * SNOVA_lr) & 1
	sig[NUM_GEN_SEC_BYTES - 1] &= 0xf;
#endif
}

/**
 * Create the linear system for the current vinegar values and solve it
 */
static SNOVA_NOINLINE int sign_attempt(uint8_t *sig, const uint8_t *sk, const uint8_t *digest, size_t len_digest,
                                       const uint8_t *salt) {
	gfw_t whipped_F12[SNOVA_m1 * WHIPPED_FO_WORDS];
	gfw_t whipped_F21[SNOVA_m1 * WHIPPED_FO_WORDS];
	uint8_t rhs[BYTES_HASH];
	int flag_redo;

	hash_combined(rhs, digest, len_digest, sk + SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE, salt);

	sign_calc_F(rhs, whipped_F12, whipped_F21, sig, sk);
	flag_redo = sign_solve(sig, rhs, whipped_F12, whipped_F21);

	return flag_redo;
}

/**
 * Establish the signature using T12
 */
static SNOVA_NOINLINE void sign_apply_T12(uint8_t *sig, const uint8_t *sk_seed) {
	gfw_t T12[SNOVA_v * SNOVA_l * OLW];
	uint16_t sum;

	expand_T12(T12, OLW, sk_seed);

	for (int nv = 0; nv < SNOVA_v; ++nv)
		for (int i1 = 0; i1 < SNOVA_l; i1++)
			for (int j1 = 0; j1 < SNOVA_r; j1++) {
				sum = 0;
				for (int k1 = 0; k1 < SNOVA_ol; k1++) {
					uint16_t val = get_gf(sig, SNOVA_v * SNOVA_lr + k1 * SNOVA_r + j1);
					sum ^= get_gfw(&T12[(nv * SNOVA_l + i1) * OLW], k1) * gf16_expand(val);
				}
				add_gf(sig, nv * SNOVA_lr + i1 * SNOVA_r + j1, gf16_compress(sum));
			}
}

/**
 * Reduced memory version of Sign. Deterministic using the salt provided
 */
static SNOVA_NOINLINE int sign_impl(const expanded_SK *skx_arg, uint8_t *sig, const uint8_t *digest, const size_t len_digest,
                                    const uint8_t *salt) {
	const uint8_t *sk = (const uint8_t *)skx_arg;
	const uint8_t *sk_seed = sk + SEED_LENGTH_PUBLIC;
	uint8_t num_sign = 0;

	do {
		num_sign++;
		if (num_sign == 255) {
			// Probability of getting here is about q^{-254}
			memset(sig, 0, BYTES_SIGNATURE);
			return -1;
		}
		sign_vinegar(sig, sk_seed, digest, len_digest, salt, num_sign);
	} while (sign_attempt(sig, sk, digest, len_digest, salt));

	sign_apply_T12(sig, sk_seed);
	memcpy(sig + BYTES_SIGNATURE - BYTES_SALT, salt, BYTES_SALT);

	return 0;
}

#define STACK_APPLY_Q (sizeof(gfw_t[4][LRW]) + sizeof(gfw_t[LRW]))
#define STACK_APPLY_E                                                                                                   \
	(sizeof(gfw_t[SNOVA_r * LRW]) + sizeof(uint32_t[SNOVA_r]) + sizeof(uint32_t[4]) + 2 * sizeof(uint16_t[SNOVA_r]) + \
	 STACK_APPLY_Q)
#define STACK_WHIP_SIG (SNOVA_lr + sizeof(uint16_t[SNOVA_r]))
#define STACK_SIGN_P11 (2 * sizeof(uint64_t[SNOVA_l * CRW]) + sizeof(gfw_t[SNOVA_l * CRW]) + SNOVA_l2 + STACK_MUL_LEFT)
#define STACK_SIGN_P12 (sizeof(uint64_t[SNOVA_l * CRW]) + SNOVA_l2 + sizeof(uint64_t[SNOVA_l]))
#define STACK_SIGN_P21 (2 * sizeof(uint64_t[SNOVA_l * CRW]) + sizeof(gfw_t[SNOVA_l * CRW]) + SNOVA_l2)
#define STACK_SIGN_CALC_F                                                                                \
	(sizeof(gfw_t[SNOVA_v * SNOVA_l * CRW]) + sizeof(gfw_t[SNOVA_lr * LRW]) + sizeof(snova_pk_expander_t) + \
	 STACK_MAX(STACK_MAX(STACK_EXPAND_T12, STACK_WHIP_SIG),                                              \
	           STACK_MAX(STACK_MAX(STACK_SIGN_P11, STACK_SIGN_P12), STACK_MAX(STACK_SIGN_P21, STACK_APPLY_E))))
#define STACK_SIGN_CREATE_ROWS                                                                               \
	(2 * sizeof(uint32_t[SNOVA_ol]) + sizeof(uint16_t[SNOVA_ol]) + sizeof(uint32_t[SNOVA_ROW_GROUP][SNOVA_ol]) + \
	 sizeof(uint32_t[SNOVA_ROW_GROUP][4]) + sizeof(uint32_t[4]) + 2 * sizeof(uint16_t[SNOVA_l2]) +            \
	 STACK_MAX(STACK_APPLY_Q, sizeof(uint16_t[SNOVA_l])))
#define STACK_SIGN_ADD_ROWS (sizeof(gfw_t[4][OLRW_PAD]))
#define STACK_SIGN_SOLVE                                                                 \
	(sizeof(gfw_t[TRI_WORDS]) + SNOVA_olr + sizeof(system_row_t[NUM_ROWS]) + NUM_ROWS + \
	 STACK_MAX(STACK_SIGN_CREATE_ROWS, STACK_SIGN_ADD_ROWS))
#define STACK_SIGN_ATTEMPT                                 \
	(2 * sizeof(gfw_t[SNOVA_m1 * WHIPPED_FO_WORDS]) + BYTES_HASH + \
	 STACK_MAX(sizeof(shake_t), STACK_MAX(STACK_SIGN_CALC_F, STACK_SIGN_SOLVE)))
#define STACK_SIGN_APPLY_T12 (sizeof(gfw_t[SNOVA_v * SNOVA_l * OLW]) + STACK_EXPAND_T12)
#define STACK_SIGN STACK_MAX(sizeof(shake_t), STACK_MAX(STACK_SIGN_ATTEMPT, STACK_SIGN_APPLY_T12))

DEFINE_CLEAR_STACK(clear_stack_sign, STACK_SIGN)

int SNOVA_NAMESPACE(sign)(const expanded_SK *skx_arg, uint8_t *sig, const uint8_t *digest, const size_t len_digest,
                          const uint8_t *salt) {
	int res = sign_impl(skx_arg, sig, digest, len_digest, salt);
	clear_stack_sign();

	return res;
}

/**
 * Verify
 */

/**
 * Add the contribution of rows row_start .. row_end - 1 and columns col_start .. col_end - 1 of the public matrix to whipped_F.
 * If P22 is not NULL then the contribution of the oil columns is also added, using packed P22 starting at idx_p22.
 */
static SNOVA_NOINLINE void verify_rows(gfw_t *whipped_F, const gfw_t *whipped, snova_pk_expander_t *instance,
                                       const uint8_t *P22, size_t idx_p22, int row_start,
                                       int row_end, int col_start, int col_end) {
	// Contains either the accumulators or the multiples
	uint64_t work[SNOVA_l * LRW];
	uint64_t extended[SNOVA_l * LRW];
	gfw_t rows[SNOVA_l * LRW];
	uint8_t P[SNOVA_l2];

	for (int ni = row_start; ni < row_end; ++ni) {
		memset(work, 0, sizeof(work));

		// Right
		for (int nj = col_start; nj < col_end; ++nj) {
			snova_pk_expander_squeeze(P, SNOVA_l2, instance);
			mul_right(work, extended, P, &whipped[nj * SNOVA_l * LRW], LRW);
		}

		if (P22) {
			for (int nj = SNOVA_v; nj < SNOVA_n; ++nj) {
				for (int i1 = 0; i1 < SNOVA_l2; i1++) {
					P[i1] = get_gf(P22, idx_p22++);
				}
				mul_right(work, extended, P, &whipped[nj * SNOVA_l * LRW], LRW);
			}
		}

		// Left, transposed whipped
		memset(rows, 0, sizeof(rows));
		add_reduced(rows, work, LRW);
		rows_to_multiples(work, rows, LRW);
		mul_left(whipped_F, &whipped[ni * SNOVA_l * LRW], LRW, SNOVA_lr, work, LRW, LRW);
	}
}

/**
 * Evaluate the public map and add the result to hash
 */
static SNOVA_NOINLINE void verify_eval(uint8_t *hash, const uint8_t *pk, const uint8_t *sig) {
	gfw_t whipped[SNOVA_n * SNOVA_l * LRW];
	gfw_t whipped_F[SNOVA_lr * LRW];
	snova_pk_expander_t instance;

	for (int ni = 0; ni < SNOVA_n; ++ni) {
		whip_sig(&whipped[ni * SNOVA_l * LRW], LRW, sig, ni);
	}

	snova_pk_expander_init(&instance, pk, SEED_LENGTH_PUBLIC);

	for (int mi_prime = 0; mi_prime < SNOVA_m1; ++mi_prime) {
		memset(whipped_F, 0, sizeof(whipped_F));

		goto_P11(&instance, mi_prime);
		verify_rows(whipped_F, whipped, &instance, NULL, 0, 0, SNOVA_v, 0, SNOVA_v);
		goto_P12(&instance, mi_prime);
		verify_rows(whipped_F, whipped, &instance, NULL, 0, 0, SNOVA_v, SNOVA_v, SNOVA_n);
		goto_P21(&instance, mi_prime);
		verify_rows(whipped_F, whipped, &instance, pk + SEED_LENGTH_PUBLIC,
		            (size_t)mi_prime * SNOVA_o * SNOVA_o * SNOVA_l2, SNOVA_v, SNOVA_n, 0, SNOVA_v);

		apply_E(hash, whipped_F, mi_prime);
	}

	snova_pk_expander_free(&instance);
}

/**
 * Reduced memory version of verify.
 */
int SNOVA_NAMESPACE(verify)(const expanded_PK *pkx, const uint8_t *sig, const uint8_t *digest, const size_t len_digest) {
	const uint8_t *pk = (const uint8_t *)pkx;
	const uint8_t *salt = sig + BYTES_SIGNATURE - BYTES_SALT;
	uint8_t hash[BYTES_HASH];

	// Start with the expected value. Adding the evaluated public map gives zero if and only if the signature is valid.
	uint8_t pk_hash[BYTES_PK_HASH];
	shake256(pk_hash, BYTES_PK_HASH, pk, BYTES_PK);
	hash_combined(hash, digest, len_digest, pk_hash, salt);

	verify_eval(hash, pk, sig);

	for (int i = 0; i < GF16_HASH; ++i) {
		if (get_gf(hash, i)) {
			return -1;
		}
	}

	return 0;
}
