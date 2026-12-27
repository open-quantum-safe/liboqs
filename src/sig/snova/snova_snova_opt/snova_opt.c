// SPDX-License-Identifier: MIT

/**
 * Optimized q=16 implementation for 64-bit platforms. Does not use vector instructions.
 *
 * This implementation is based on code written by the authors, which was then optimized with the assistance of Claude Code.
 *
 * Copyright (c) 2026 SNOVA TEAM
 */

#include <stdint.h>
#include <string.h>

#include "snova.h"
#include "symmetric.h"

#define gf16_expand(a) (((a) | ((a) << 3) | ((a) << 6) | ((a) << 9)) & 0x1111)
#define gf16_compress(a) (((a) & 0xf) ^ (((a) >> 3) & 0xe) ^ (((a) >> 6) & 0xe) ^ (((a) >> 7) & 0x1) ^ (((a) >> 9) & 0xe) ^ (((a) >> 10) & 0x3) ^ (((a) >> 12) & 0xe) ^ (((a) >> 13) & 0x7))

#define ct_is_not_zero(val) ((val) != 0)

/**
 * Clear the stack that was used by a function that handles secrets. Clearing the variables is not sufficient, as the compiler
 * also stores copies of secrets in the stack frame, e.g. when it runs out of registers.
 * Do not align the array: GCC for AArch64 can then leave unused bytes above it, which are not cleared.
 * The function must not be inlined and must be called from a small wrapper, right after the noinline function that handles the
 * secrets, such that the function that is defined here uses the same part of the stack. Here size is the total size of all
 * arrays of the function and of the functions it calls, and STACK_MARGIN is for everything else: scalar variables, spilled
 * registers, saved registers, return addresses, and the functions in symmetric.c.
 */
#ifndef STACK_MARGIN
#define STACK_MARGIN 8192
#endif

DEFINE_CLEAR_REGS(clear_regs)

#define SNOVA_NOINLINE static SNOVA_ATTR_NOINLINE
#define DEFINE_CLEAR_STACK(name, size)                                         \
	SNOVA_NOINLINE NO_STACK_PROTECTOR void name(void) {                        \
		uint8_t stack[CLEAR_STACK_SIZE((size) + STACK_MARGIN)];                \
		clear_regs();                                                          \
		snova_secure_clear(stack, sizeof(stack));                              \
	}

/**
 * Fixed tables: A, B, q1, q2 and the powers of S gf_S and gf_Sx come from abq_snova.h. The products q1[a] * q2[b] are
 * precomputed by gen_abq.c.
 */
#include "abq_snova.h"

#ifdef SNOVA_GEN_TABLES
static uint8_t fixedq12[SNOVA_o * SNOVA_alpha * SNOVA_l2];
#else
#include "abq_opt.h"
#endif

/**
 * Utilities
 */

static inline void convert_bytes_to_GF(uint8_t *gf_array, const uint8_t *byte_array, size_t num) {
	const size_t num_words = num / 8;

	// Eight elements at a time. Little-endian only
	for (size_t idx = 0; idx < num_words; idx++) {
		uint32_t bytes;
		memcpy(&bytes, &byte_array[4 * idx], sizeof(bytes));
		uint64_t val = bytes;
		val = (val | (val << 16)) & 0x0000ffff0000ffffull;
		val = (val | (val << 8)) & 0x00ff00ff00ff00ffull;
		val = (val | (val << 4)) & 0x0f0f0f0f0f0f0f0full;
		memcpy(&gf_array[8 * idx], &val, sizeof(val));
	}
	for (size_t idx = 4 * num_words; idx < 4 * num_words + (num % 8) / 2; idx++) {
		gf_array[2 * idx] = byte_array[idx] & 0xf;
		gf_array[2 * idx + 1] = byte_array[idx] >> 4;
	}
	if (num & 1) {
		gf_array[num - 1] = byte_array[num / 2] & 0xf;
	}
}

// Used to compress PK (genkey) and SIG(sign)
static inline void compress_gf(uint8_t *byte_array, const uint8_t *gf_array, size_t num) {
	for (size_t idx = 0; idx < num / 2; idx++) {
		byte_array[idx] = gf_array[2 * idx] ^ (gf_array[2 * idx + 1] << 4);
	}
	if (num & 1) {
		byte_array[num / 2] = gf_array[num - 1];
	}
}

/**
 * Expand the public key from a seed.
 */
static inline void expand_public(uint8_t *P_matrix, const uint8_t *seed) {
	uint8_t pk_bytes[NUM_GEN_PUB_BYTES];

	snova_pk_expand(pk_bytes, NUM_GEN_PUB_BYTES, seed, SEED_LENGTH_PUBLIC);

	convert_bytes_to_GF(P_matrix, (uint8_t *)pk_bytes, NUM_GEN_PUB_GF);
}

static inline void hash_combined(uint8_t *hash_out, const uint8_t *digest, const size_t len_digest, const uint8_t *pk_seed,
                                 const uint8_t *salt) {
	shake_t state;
	shake256_init(&state);
	shake_absorb(&state, pk_seed, BYTES_PK_HASH);
	shake_absorb(&state, digest, len_digest);
	shake_absorb(&state, salt, BYTES_SALT);
	shake_finalize(&state);
	shake_squeeze(hash_out, BYTES_HASH, &state);
}

/**
 * Improve q and calculate Q matrix
 */
static inline void gen_a_FqS_sec(uint8_t *Qm, uint8_t *q) {
	uint16_t sum;
	for (int i1 = 0; i1 < SNOVA_l2; i1++) {
		sum = 0;
		for (int j1 = 0; j1 < SNOVA_l; j1++) {
			sum ^= q[j1] * gf_Sx[j1 * SNOVA_l2 + i1];
		}
		Qm[i1] = gf16_compress(sum);
	}
}

/**
 * Expand T12 matrix and coefficients. Shared by genkey and sign
 */
#define SK_BLOCK_SIZE ((SNOVA_o * SNOVA_v * SNOVA_l + 1) / 2)
static inline void expand_T12(uint8_t *T12, const uint8_t *seed) {
	uint8_t T12coef[SNOVA_o * SNOVA_v * SNOVA_l];
	uint8_t sk_data[(SNOVA_o * SNOVA_v * SNOVA_l + 1) / 2];

	shake256(sk_data, (SNOVA_o * SNOVA_v * SNOVA_l + 1) / 2, seed, SEED_LENGTH_PRIVATE);
	convert_bytes_to_GF(T12coef, sk_data, SNOVA_o * SNOVA_v * SNOVA_l);

	for (size_t i1 = 0; i1 < SNOVA_o * SNOVA_v; i1++) {
		gen_a_FqS_sec(&T12[i1 * SNOVA_l2], &T12coef[i1 * SNOVA_l]);
	}
}

/**
 * Packed arithmetic
 *
 * All vectors over GF(16) are stored with 16 elements in an uint64_t, the first element in the low nibble. There are
 * two ways to multiply, neither of which needs a vector unit.
 *
 * - Public scalar times vector. Uses a table with the 16 multiples of the vector. The table index is always a public
 *   value (P matrix, A, B, q1, q2, S). Tables must never be indexed by a secret.
 *
 * - Secret scalar times secret vector. Bitsliced, see bs_matmul. Uses only AND, XOR and shifts by public amounts.
 */
#define SNOVA_vl (SNOVA_v * SNOVA_l)
#define SNOVA_nl (SNOVA_n * SNOVA_l)
#define SNOVA_ol (SNOVA_o * SNOVA_l)
#define SNOVA_olr (SNOVA_o * SNOVA_lr)
#define SNOVA_oa (SNOVA_o * SNOVA_alpha)

// Vectors of l * r elements, dense
#define LR_W ((SNOVA_lr + 15) / 16)

// Vectors of o * l elements. A block of l elements never crosses a word boundary
#define OL_BLK (16 / SNOVA_l)
#define OL_W ((SNOVA_o + OL_BLK - 1) / OL_BLK)
#define OL_LANES(w) ((w) < OL_W - 1 ? OL_BLK * SNOVA_l : SNOVA_ol - (OL_W - 1) * OL_BLK * SNOVA_l)

// r x r matrices. A row never crosses a word boundary
#define R2_ROWS (16 / SNOVA_r)
#define R2_W ((SNOVA_r + R2_ROWS - 1) / R2_ROWS)

// Number of words in a bitplane
#define VL_B ((SNOVA_vl + 63) / 64)
#define OL_B ((SNOVA_ol + 63) / 64)
#define MOL_B ((SNOVA_m1 * SNOVA_ol + 63) / 64)
// Row with l * r elements of P11 * sig, o * l elements of F12 and o * l elements of F21
#define SF_B ((SNOVA_lr + 2 * SNOVA_ol + 63) / 64)

// Augmented matrix for the Gaussian elimination
#define GAUSS_W ((SNOVA_olr + 1 + 15) / 16)

_Static_assert(SNOVA_r <= 16 && SNOVA_lr <= 64, "Unsupported rank");
// The expanded secret key is stored bitsliced in the arrays of expanded_SK
_Static_assert(8 * SF_B <= SNOVA_ol, "F12 and F21 do not fit in expanded_SK");
_Static_assert(16 * VL_B <= SNOVA_vl, "T12 does not fit in expanded_SK");

// The arrays in expanded_SK are declared as uint16_t. Other compilers must not use type-based alias analysis (MSVC does not).
#if defined(__GNUC__)
typedef uint64_t __attribute__((__may_alias__, __aligned__(1))) sk_word;
#else
typedef uint64_t sk_word;
#endif

#define GET_ELEM(row, col) (((row)[(col) / 16] >> (4 * ((col) % 16))) & 0xf)

/**
 * All ones if the bit is set, otherwise zero.
 *
 * The asm statement hides the value from the compiler. Without it clang replaces the masks by conditional branches, so
 * do not remove it.
 */
static inline uint64_t ct_bit_mask(uint64_t bit) {
	uint64_t mask = -(bit & 1);
#if defined(__GNUC__)
	__asm__("" : "+r"(mask));
#else
	mask ^= SNOVA_CT_ZERO;
#endif
	return mask;
}

// Multiply 16 elements by x
static inline uint64_t mul_x(uint64_t a) {
	uint64_t hi = (a >> 3) & 0x1111111111111111ull;
	return ((a & 0x7777777777777777ull) << 1) ^ hi ^ (hi << 1);
}

// All 16 multiples of a
static inline void make_multiples(uint64_t *tab, uint64_t a) {
	uint64_t a2 = mul_x(a);
	uint64_t a4 = mul_x(a2);
	uint64_t a8 = mul_x(a4);
	uint64_t a3 = a ^ a2;
	uint64_t a12 = a4 ^ a8;

	tab[0] = 0;
	tab[1] = a;
	tab[2] = a2;
	tab[3] = a3;
	tab[4] = a4;
	tab[5] = a4 ^ a;
	tab[6] = a4 ^ a2;
	tab[7] = a4 ^ a3;
	tab[8] = a8;
	tab[9] = a8 ^ a;
	tab[10] = a8 ^ a2;
	tab[11] = a8 ^ a3;
	tab[12] = a12;
	tab[13] = a12 ^ a;
	tab[14] = a12 ^ a2;
	tab[15] = a12 ^ a3;
}

/**
 * acc += sum_x coef[x] * row[x], where tab holds the multiples of each of the words of the rows. The coef are public.
 */
static inline void lookup_row(uint64_t *acc, const uint64_t *tab, const uint8_t *coef, const int num, const int words) {
	int w = 0;

	for (; w + 1 < words; w += 2) {
		const uint64_t *t = tab + w * 16;
		uint64_t a0 = acc[w];
		uint64_t a1 = acc[w + 1];
		int x = 0;
		for (; x + 3 < num; x += 4) {
			const uint64_t *t0 = t + coef[x];
			const uint64_t *t1 = t + words * 16 + coef[x + 1];
			const uint64_t *t2 = t + 2 * words * 16 + coef[x + 2];
			const uint64_t *t3 = t + 3 * words * 16 + coef[x + 3];
			a0 ^= t0[0];
			a1 ^= t0[16];
			a0 ^= t1[0];
			a1 ^= t1[16];
			a0 ^= t2[0];
			a1 ^= t2[16];
			a0 ^= t3[0];
			a1 ^= t3[16];
			t += 4 * words * 16;
		}
		for (; x < num; x++) {
			a0 ^= t[coef[x]];
			a1 ^= t[16 + coef[x]];
			t += words * 16;
		}
		acc[w] = a0;
		acc[w + 1] = a1;
	}

	if (w < words) {
		const uint64_t *t = tab + w * 16;
		uint64_t a0 = acc[w];
		uint64_t a1 = 0;
		int x = 0;
		for (; x + 3 < num; x += 4) {
			a0 ^= t[coef[x]];
			a1 ^= t[words * 16 + coef[x + 1]];
			a0 ^= t[2 * words * 16 + coef[x + 2]];
			a1 ^= t[3 * words * 16 + coef[x + 3]];
			t += 4 * words * 16;
		}
		for (; x < num; x++) {
			a0 ^= t[coef[x]];
			t += words * 16;
		}
		acc[w] = a0 ^ a1;
	}
}

// XOR up to 16 elements into a dense vector. May access one word past the end of the data
static inline void put_elems(uint64_t *dst, int pos, uint64_t val) {
	int shift = 4 * (pos % 16);
	dst[pos / 16] ^= val << shift;
	if (shift) {
		dst[pos / 16 + 1] ^= val >> (64 - shift);
	}
}

/**
 * Transpose between 16 elements of 4 bits, and 4 bitplanes of 16 bits
 */
static inline uint64_t delta_swap(uint64_t x, int shift, uint64_t mask) {
	uint64_t t = ((x >> shift) ^ x) & mask;
	return x ^ t ^ (t << shift);
}

static inline uint64_t to_planes(uint64_t x) {
	x = delta_swap(x, 6, 0x00cc00cc00cc00ccull);
	x = delta_swap(x, 3, 0x0a0a0a0a0a0a0a0aull);
	x = delta_swap(x, 24, 0x00000000ff00ff00ull);
	return delta_swap(x, 12, 0x0000f0f00000f0f0ull);
}

static inline uint64_t from_planes(uint64_t x) {
	x = delta_swap(x, 12, 0x0000f0f00000f0f0ull);
	x = delta_swap(x, 24, 0x00000000ff00ff00ull);
	x = delta_swap(x, 3, 0x0a0a0a0a0a0a0a0aull);
	return delta_swap(x, 6, 0x00cc00cc00cc00ccull);
}

// XOR a word of packed elements into planes[4][width], starting at element pos
static inline void put_planes(uint64_t *planes, const int width, int pos, uint64_t val) {
	uint64_t pl = to_planes(val);
	int shift = pos % 64;

	for (int k = 0; k < 4; k++) {
		uint64_t bits = (pl >> (16 * k)) & 0xffff;
		planes[k * width + pos / 64] ^= bits << shift;
		if (shift > 48 && pos / 64 + 1 < width) {
			planes[k * width + pos / 64 + 1] ^= bits >> (64 - shift);
		}
	}
}

// Get num <= 16 packed elements from planes[4][width], starting at element pos
static inline uint64_t get_planes(const uint64_t *planes, const int width, int pos, int num) {
	uint64_t pl = 0;
	int shift = pos % 64;

	for (int k = 0; k < 4; k++) {
		uint64_t bits = planes[k * width + pos / 64] >> shift;
		if (shift + num > 64 && pos / 64 + 1 < width) {
			bits |= planes[k * width + pos / 64 + 1] << (64 - shift);
		}
		pl |= (bits & ((1ull << num) - 1)) << (16 * k);
	}
	return from_planes(pl);
}

/**
 * Bitsliced multiplication using two levels of Karatsuba, i.e. nine binary products per GF(16) product.
 */
#define KAR 9

// Evaluate four bitplanes at the Karatsuba points
static inline void kar_expand(uint64_t *dst, const size_t stride, uint64_t p0, uint64_t p1, uint64_t p2, uint64_t p3) {
	dst[0 * stride] = p0;
	dst[1 * stride] = p1;
	dst[2 * stride] = p0 ^ p1;
	dst[3 * stride] = p2;
	dst[4 * stride] = p3;
	dst[5 * stride] = p2 ^ p3;
	dst[6 * stride] = p0 ^ p2;
	dst[7 * stride] = p1 ^ p3;
	dst[8 * stride] = p0 ^ p1 ^ p2 ^ p3;
}

// Interpolate, and reduce modulo x^4 + x + 1
static inline void kar_reduce(uint64_t *planes, const size_t width, const uint64_t *src, const size_t stride) {
	uint64_t l0 = src[0 * stride];
	uint64_t l2 = src[1 * stride];
	uint64_t l1 = src[2 * stride] ^ l0 ^ l2;
	uint64_t h0 = src[3 * stride];
	uint64_t h2 = src[4 * stride];
	uint64_t h1 = src[5 * stride] ^ h0 ^ h2;
	uint64_t m0 = src[6 * stride];
	uint64_t m2 = src[7 * stride];
	uint64_t m1 = src[8 * stride] ^ m0 ^ m2;

	uint64_t r2 = l2 ^ m0 ^ l0 ^ h0;
	uint64_t r3 = m1 ^ l1 ^ h1;
	uint64_t r4 = h0 ^ m2 ^ l2 ^ h2;

	planes[0 * width] = l0 ^ r4;
	planes[1 * width] = l1 ^ r4 ^ h1;
	planes[2 * width] = r2 ^ h1 ^ h2;
	planes[3 * width] = r3 ^ h2;
}

/**
 * Calculate out[s] = sum_x S[x][s] * D[x] for all s. Constant time.
 *
 * out[KAR][num_s][width], S[KAR][(num_s + 63) / 64][num_x], D[KAR][width][num_x]
 */
static void bs_matmul(uint64_t *out, const uint64_t *S, const int num_s, const uint64_t *D, const int width, const int num_x) {
	uint64_t mask[SNOVA_vl];
	const int s_words = (num_s + 63) / 64;

	for (int p = 0; p < KAR; p++)
		for (int s = 0; s < num_s; s++) {
			const uint64_t *Sp = S + (p * s_words + s / 64) * num_x;
			const uint64_t *Dp = D + p * width * num_x;

			for (int x = 0; x < num_x; x++) {
				mask[x] = ct_bit_mask(Sp[x] >> (s % 64));
			}

			for (int d = 0; d < width; d++) {
				uint64_t a0 = 0;
				uint64_t a1 = 0;
				int x = 0;
				for (; x + 3 < num_x; x += 4) {
					a0 ^= Dp[x] & mask[x];
					a1 ^= Dp[x + 1] & mask[x + 1];
					a0 ^= Dp[x + 2] & mask[x + 2];
					a1 ^= Dp[x + 3] & mask[x + 3];
				}
				for (; x < num_x; x++) {
					a0 ^= Dp[x] & mask[x];
				}
				*out++ = a0 ^ a1;
				Dp += num_x;
			}
		}
}

// Pack the rows of a matrix of v x o blocks
static inline void pack_vo(uint64_t *dst, const uint8_t *src) {
	for (int ni = 0; ni < SNOVA_v; ni++)
		for (int i1 = 0; i1 < SNOVA_l; i1++)
			for (int w = 0; w < OL_W; w++) {
				uint64_t val = 0;
				for (int nj = w * OL_BLK; nj < SNOVA_o && nj < (w + 1) * OL_BLK; nj++)
					for (int j1 = 0; j1 < SNOVA_l; j1++) {
						val |= (uint64_t)src[(ni * SNOVA_o + nj) * SNOVA_l2 + i1 * SNOVA_l + j1]
						       << (4 * ((nj - w * OL_BLK) * SNOVA_l + j1));
					}
				dst[(ni * SNOVA_l + i1) * OL_W + w] = val;
			}
}

// Pack the columns of a matrix of o x v blocks
static inline void pack_ov_transposed(uint64_t *dst, const uint8_t *src) {
	for (int ni = 0; ni < SNOVA_v; ni++)
		for (int i1 = 0; i1 < SNOVA_l; i1++)
			for (int w = 0; w < OL_W; w++) {
				uint64_t val = 0;
				for (int nj = w * OL_BLK; nj < SNOVA_o && nj < (w + 1) * OL_BLK; nj++)
					for (int j1 = 0; j1 < SNOVA_l; j1++) {
						val |= (uint64_t)src[(nj * SNOVA_v + ni) * SNOVA_l2 + j1 * SNOVA_l + i1]
						       << (4 * ((nj - w * OL_BLK) * SNOVA_l + j1));
					}
				dst[(ni * SNOVA_l + i1) * OL_W + w] = val;
			}
}

// Copy row i1 of a row of num blocks to consecutive elements
static inline void gather_row(uint8_t *dst, const uint8_t *blocks, int i1, int num) {
	for (int nj = 0; nj < num; nj++) {
		memcpy(&dst[nj * SNOVA_l], &blocks[nj * SNOVA_l2 + i1 * SNOVA_l], SNOVA_l);
	}
}

/**
 * Whip the signature. Row (ni, i1) of the output has the l matrices S^ab * sig side by side.
 */
static inline void whip_signature(uint64_t *whipped, const uint8_t *sig, int num) {
	uint64_t tab[SNOVA_l][16];
	uint64_t row[LR_W + 1];

	for (int ni = 0; ni < num; ni++) {
		for (int k1 = 0; k1 < SNOVA_l; k1++) {
			uint64_t val = 0;
			for (int j1 = 0; j1 < SNOVA_r; j1++) {
				val |= (uint64_t)sig[ni * SNOVA_lr + k1 * SNOVA_r + j1] << (4 * j1);
			}
			make_multiples(tab[k1], val);
		}

		for (int i1 = 0; i1 < SNOVA_l; i1++) {
			memset(row, 0, sizeof(row));
			for (int ab = 0; ab < SNOVA_l; ab++) {
				uint64_t val = 0;
				for (int k1 = 0; k1 < SNOVA_l; k1++) {
					val ^= tab[k1][gf_S[ab * SNOVA_l2 + i1 * SNOVA_l + k1]];
				}
				put_elems(row, ab * SNOVA_r, val);
			}
			memcpy(&whipped[(ni * SNOVA_l + i1) * LR_W], row, LR_W * sizeof(uint64_t));
		}
	}
}

/**
 * Multiply 4 elements, i.e. 16 bits, by a single element using one integer multiplication. The four partial products
 * end up in separate parts of the result, so they can be summed using XOR and reduced later.
 */
#define L_CHUNKS ((SNOVA_l + 3) / 4)

static inline uint64_t spread(uint64_t a) {
	return (a * 0x0000200040008001ull) & 0x0001000100010001ull;
}

static inline uint64_t chunk_reduce(uint64_t a) {
	uint64_t res = a >> 48;
	res = mul_x(res) ^ ((a >> 32) & 0xffff);
	res = mul_x(res) ^ ((a >> 16) & 0xffff);
	return mul_x(res) ^ (a & 0xffff);
}

/**
 * Apply A, B, q1 and q2, aka E matrix. Constant time with respect to sum_t1.
 *
 * sum_t1[m1][l * r][LR_W]
 */
static void apply_E(uint8_t *res, const uint64_t *sum_t1, const uint8_t *A, const uint8_t *B, const uint8_t *q12) {
	uint64_t tab[SNOVA_m1][SNOVA_l2 * R2_W * 16];
	uint64_t mat[R2_W];
	uint64_t zmat[SNOVA_r][L_CHUNKS];

	for (int mi = 0; mi < SNOVA_m1; mi++)
		for (int a1 = 0; a1 < SNOVA_l; a1++)
			for (int b1 = 0; b1 < SNOVA_l; b1++) {
				int pos = b1 * SNOVA_r;

				memset(mat, 0, sizeof(mat));
				for (int i1 = 0; i1 < SNOVA_r; i1++) {
					const uint64_t *row = &sum_t1[((mi * SNOVA_l + a1) * SNOVA_r + i1) * LR_W];
					uint64_t val = row[pos / 16] >> (4 * (pos % 16));
					if (pos % 16 + SNOVA_r > 16) {
						val |= row[pos / 16 + 1] << (64 - 4 * (pos % 16));
					}
					val &= ~0ull >> (64 - 4 * SNOVA_r);
					mat[i1 / R2_ROWS] |= val << (4 * SNOVA_r * (i1 % R2_ROWS));
				}
				for (int w = 0; w < R2_W; w++) {
					make_multiples(&tab[mi][((a1 * SNOVA_l + b1) * R2_W + w) * 16], mat[w]);
				}
			}

	for (int mi = 0; mi < SNOVA_o; mi++) {
		uint64_t sum[SNOVA_r][L_CHUNKS] = {0};

		for (int alpha = 0; alpha < SNOVA_alpha; alpha++) {
			int idx = mi * SNOVA_alpha + alpha;
			uint64_t Bc[SNOVA_r][L_CHUNKS] = {0};

			// q1 and q2
			memset(mat, 0, sizeof(mat));
			lookup_row(mat, tab[i_prime(mi, alpha)], &q12[idx * SNOVA_l2], SNOVA_l2, R2_W);

			// B
			for (int k1 = 0; k1 < SNOVA_r; k1++)
				for (int j1 = 0; j1 < SNOVA_l; j1++) {
					Bc[k1][j1 / 4] |= (uint64_t)B[idx * SNOVA_lr + k1 * SNOVA_l + j1] << (4 * (j1 % 4));
				}

			for (int i1 = 0; i1 < SNOVA_r; i1++) {
				uint64_t row = mat[i1 / R2_ROWS] >> (4 * SNOVA_r * (i1 % R2_ROWS));
				uint64_t acc[L_CHUNKS] = {0};
				for (int k1 = 0; k1 < SNOVA_r; k1++) {
					uint64_t val = spread((row >> (4 * k1)) & 0xf);
					for (int c1 = 0; c1 < L_CHUNKS; c1++) {
						acc[c1] ^= val * Bc[k1][c1];
					}
				}
				for (int c1 = 0; c1 < L_CHUNKS; c1++) {
					zmat[i1][c1] = chunk_reduce(acc[c1]);
				}
			}

			// A
			for (int i1 = 0; i1 < SNOVA_r; i1++)
				for (int k1 = 0; k1 < SNOVA_r; k1++) {
					uint64_t val = spread(A[idx * SNOVA_r2 + i1 * SNOVA_r + k1]);
					for (int c1 = 0; c1 < L_CHUNKS; c1++) {
						sum[i1][c1] ^= val * zmat[k1][c1];
					}
				}
		}

		for (int i1 = 0; i1 < SNOVA_r; i1++)
			for (int j1 = 0; j1 < SNOVA_l; j1++) {
				res[mi * SNOVA_lr + i1 * SNOVA_l + j1] = (chunk_reduce(sum[i1][j1 / 4]) >> (4 * (j1 % 4))) & 0xf;
			}
	}
}

/**
 * Optimized version of genkey.
 */
SNOVA_NOINLINE int genkeys_impl(uint8_t *pk, uint8_t *sk, const uint8_t *seed) {
	uint64_t T12p[SNOVA_vl * OL_W];
	uint64_t T12tab[SNOVA_vl * OL_W * 16];
	uint64_t T12b[KAR * OL_B * SNOVA_vl];
	{
		uint8_t T12[SNOVA_o * SNOVA_v * SNOVA_l2];

		expand_T12(T12, seed + SEED_LENGTH_PUBLIC);
		pack_vo(T12p, T12);
	}

	uint64_t planes[4 * MOL_B];

	for (int x = 0; x < SNOVA_vl; x++) {
		memset(planes, 0, sizeof(planes));
		for (int w = 0; w < OL_W; w++) {
			make_multiples(&T12tab[(x * OL_W + w) * 16], T12p[x * OL_W + w]);
			put_planes(planes, OL_B, w * OL_BLK * SNOVA_l, T12p[x * OL_W + w]);
		}
		for (int d = 0; d < OL_B; d++) {
			kar_expand(&T12b[d * SNOVA_vl + x], OL_B * SNOVA_vl, planes[d], planes[OL_B + d], planes[2 * OL_B + d],
			           planes[3 * OL_B + d]);
		}
	}

	/**
	 * Gen Public matrix but not ABQ
	 */
	uint8_t P_matrix[NUM_PUB_GF];

	expand_public(P_matrix, seed);

	/**
	 * Calculate F12 = P11 * T12 + P12
	 */
	uint8_t *P11 = P_matrix;
	uint8_t *P12 = P_matrix + SNOVA_m1 * SNOVA_v * SNOVA_v * SNOVA_l2;
	uint8_t *P21 = P_matrix + SNOVA_m1 * SNOVA_v * SNOVA_n * SNOVA_l2;
	uint64_t F12[SNOVA_m1 * SNOVA_vl * OL_W];
	uint8_t coef[SNOVA_vl];

	for (int mi = 0; mi < SNOVA_m1; mi++) {
		uint64_t *F12m = &F12[mi * SNOVA_vl * OL_W];
		pack_vo(F12m, &P12[mi * SNOVA_v * SNOVA_o * SNOVA_l2]);

		for (int nj = 0; nj < SNOVA_v; nj++)
			for (int i1 = 0; i1 < SNOVA_l; i1++) {
				gather_row(coef, &P11[(mi * SNOVA_v + nj) * SNOVA_v * SNOVA_l2], i1, SNOVA_v);
				lookup_row(&F12m[(nj * SNOVA_l + i1) * OL_W], T12tab, coef, SNOVA_vl, OL_W);
			}
	}

	/**
	 * Calculate T12^t * F12. Note that the blocks of T12 are symmetric
	 */
	uint64_t F12b[KAR * MOL_B * SNOVA_vl];
	uint64_t P22b[KAR * SNOVA_ol * MOL_B];

	for (int x = 0; x < SNOVA_vl; x++) {
		memset(planes, 0, sizeof(planes));
		for (int mi = 0; mi < SNOVA_m1; mi++)
			for (int w = 0; w < OL_W; w++) {
				put_planes(planes, MOL_B, mi * SNOVA_ol + w * OL_BLK * SNOVA_l, F12[(mi * SNOVA_vl + x) * OL_W + w]);
			}
		for (int d = 0; d < MOL_B; d++) {
			kar_expand(&F12b[d * SNOVA_vl + x], MOL_B * SNOVA_vl, planes[d], planes[MOL_B + d], planes[2 * MOL_B + d],
			           planes[3 * MOL_B + d]);
		}
	}
	bs_matmul(P22b, T12b, SNOVA_ol, F12b, MOL_B, SNOVA_vl);

	/**
	 * Calculate P22. Uses P21
	 */
	uint8_t P22[SNOVA_m1 * SNOVA_o * SNOVA_o * SNOVA_l2];

	for (int nk = 0; nk < SNOVA_o; nk++)
		for (int i1 = 0; i1 < SNOVA_l; i1++) {
			for (int d = 0; d < MOL_B; d++) {
				kar_reduce(&planes[d], MOL_B, &P22b[(nk * SNOVA_l + i1) * MOL_B + d], SNOVA_ol * MOL_B);
			}

			for (int mi = 0; mi < SNOVA_m1; mi++) {
				uint64_t row[OL_W];
				for (int w = 0; w < OL_W; w++) {
					row[w] = get_planes(planes, MOL_B, mi * SNOVA_ol + w * OL_BLK * SNOVA_l, OL_LANES(w));
				}

				gather_row(coef, &P21[(mi * SNOVA_o + nk) * SNOVA_v * SNOVA_l2], i1, SNOVA_v);
				lookup_row(row, T12tab, coef, SNOVA_vl, OL_W);

				for (int ni = 0; ni < SNOVA_o; ni++)
					for (int j1 = 0; j1 < SNOVA_l; j1++) {
						P22[((mi * SNOVA_o + nk) * SNOVA_o + ni) * SNOVA_l2 + i1 * SNOVA_l + j1] =
						    (row[ni / OL_BLK] >> (4 * ((ni % OL_BLK) * SNOVA_l + j1))) & 0xf;
					}
			}
		}

	/**
	 * Output public and secret keys
	 */
	memcpy(pk, seed, SEED_LENGTH_PUBLIC);
	compress_gf(pk + SEED_LENGTH_PUBLIC, P22, NUMGF_PK);
	memcpy(sk, seed, SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE);

	shake256(sk + SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE, BYTES_PK_HASH, pk, BYTES_PK);

	return 0;
}

/**
 * Stack sizes, in bytes, of the arrays of the functions that are called by the functions that handle secrets
 */
#define STACK_EXPAND_PUBLIC (NUM_GEN_PUB_BYTES)
#define STACK_EXPAND_T12 (SNOVA_o * SNOVA_v * SNOVA_l + SK_BLOCK_SIZE)
#define STACK_BS_MATMUL (8 * SNOVA_vl)

#define STACK_GENKEYS                                                                                                      \
	(8 * (SNOVA_vl * OL_W + SNOVA_vl * OL_W * 16 + KAR * OL_B * SNOVA_vl + 4 * MOL_B + SNOVA_m1 * SNOVA_vl * OL_W +       \
	      KAR * MOL_B * SNOVA_vl + KAR * SNOVA_ol * MOL_B + OL_W) +                                                       \
	 SNOVA_o * SNOVA_v * SNOVA_l2 + NUM_PUB_GF + SNOVA_vl + SNOVA_m1 * SNOVA_o * SNOVA_o * SNOVA_l2 + STACK_EXPAND_T12 + \
	 STACK_EXPAND_PUBLIC + STACK_BS_MATMUL)

DEFINE_CLEAR_STACK(clear_stack_genkeys, STACK_GENKEYS)

int SNOVA_NAMESPACE(genkeys)(uint8_t *pk, uint8_t *sk, const uint8_t *seed) {
	int res = genkeys_impl(pk, sk, seed);
	clear_stack_genkeys();

	return res;
}

/**
 * Layout of the arrays in expanded_SK
 *
 * P11  uint8_t [m1][v * l][v * l], the rows of P11
 * T12  sk_word [4][VL_B][o * l], bitplanes of the columns of T12
 * F12  sk_word [2][m1][SF_B][v * l], bitplanes 0 and 1 of F12 and F21, starting at element l * r
 * F21  same, for bitplanes 2 and 3
 */

/**
 * SK expansion.
 */
SNOVA_NOINLINE int sk_expand_impl(expanded_SK *skx, const uint8_t *sk) {
	memcpy(skx->pk_seed, sk, SEED_LENGTH_PUBLIC);
	memcpy(skx->sk_seed, sk + SEED_LENGTH_PUBLIC, SEED_LENGTH_PRIVATE);
	memcpy(skx->pk_hash, sk + SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE, BYTES_PK_HASH);

	uint64_t T12tab[SNOVA_vl * OL_W * 16];
	{
		uint8_t T12[SNOVA_o * SNOVA_v * SNOVA_l2];
		uint64_t T12p[SNOVA_vl * OL_W];
		uint64_t T12b[4 * VL_B * SNOVA_ol] = {0};

		expand_T12(T12, skx->sk_seed);
		pack_vo(T12p, T12);

		for (int idx = 0; idx < SNOVA_vl * OL_W; idx++) {
			make_multiples(&T12tab[idx * 16], T12p[idx]);
		}

		for (int x = 0; x < SNOVA_vl; x++)
			for (int y = 0; y < SNOVA_ol; y++) {
				uint64_t val = T12p[x * OL_W + y / (OL_BLK * SNOVA_l)] >> (4 * (y % (OL_BLK * SNOVA_l)));
				for (int k = 0; k < 4; k++) {
					T12b[(k * VL_B + x / 64) * SNOVA_ol + y] |= ((val >> k) & 1) << (x % 64);
				}
			}
		memcpy(skx->T12, T12b, sizeof(T12b));
	}

	uint8_t P_matrix[NUM_PUB_GF];

	expand_public(P_matrix, skx->pk_seed);

	/**
	 * Calculate F12, F21
	 */
	uint8_t *P11 = P_matrix;
	uint8_t *P12 = P_matrix + SNOVA_m1 * SNOVA_v * SNOVA_v * SNOVA_l2;
	uint8_t *P21 = P_matrix + SNOVA_m1 * SNOVA_v * SNOVA_n * SNOVA_l2;
	uint8_t *P11x = (uint8_t *)skx->P11;
	sk_word *F01 = (sk_word *)skx->F12;
	sk_word *F23 = (sk_word *)skx->F21;

	uint64_t F12[SNOVA_vl * OL_W];
	uint64_t F21[SNOVA_vl * OL_W];
	uint64_t planes[4 * SF_B];

	for (int mi = 0; mi < SNOVA_m1; mi++) {
		uint8_t *P11m = &P11x[mi * SNOVA_vl * SNOVA_vl];
		uint8_t P11t[SNOVA_vl * SNOVA_vl];

		for (int ni = 0; ni < SNOVA_v; ni++)
			for (int i1 = 0; i1 < SNOVA_l; i1++) {
				gather_row(&P11m[(ni * SNOVA_l + i1) * SNOVA_vl], &P11[(mi * SNOVA_v + ni) * SNOVA_v * SNOVA_l2], i1,
				           SNOVA_v);
			}
		for (int x = 0; x < SNOVA_vl; x++)
			for (int y = 0; y < SNOVA_vl; y++) {
				P11t[y * SNOVA_vl + x] = P11m[x * SNOVA_vl + y];
			}

		pack_vo(F12, &P12[mi * SNOVA_v * SNOVA_o * SNOVA_l2]);
		pack_ov_transposed(F21, &P21[mi * SNOVA_v * SNOVA_o * SNOVA_l2]);

		for (int x = 0; x < SNOVA_vl; x++) {
			lookup_row(&F12[x * OL_W], T12tab, &P11m[x * SNOVA_vl], SNOVA_vl, OL_W);
			lookup_row(&F21[x * OL_W], T12tab, &P11t[x * SNOVA_vl], SNOVA_vl, OL_W);

			memset(planes, 0, sizeof(planes));
			for (int w = 0; w < OL_W; w++) {
				put_planes(planes, SF_B, SNOVA_lr + w * OL_BLK * SNOVA_l, F12[x * OL_W + w]);
				put_planes(planes, SF_B, SNOVA_lr + SNOVA_ol + w * OL_BLK * SNOVA_l, F21[x * OL_W + w]);
			}
			for (int d = 0; d < SF_B; d++) {
				size_t pos = (mi * SF_B + d) * SNOVA_vl + x;
				F01[pos] = planes[d];
				F01[SNOVA_m1 * SF_B * SNOVA_vl + pos] = planes[SF_B + d];
				F23[pos] = planes[2 * SF_B + d];
				F23[SNOVA_m1 * SF_B * SNOVA_vl + pos] = planes[3 * SF_B + d];
			}
		}
	}

	return 0;
}

#define STACK_SK_EXPAND                                                                                                  \
	(8 * (SNOVA_vl * OL_W * 16 + SNOVA_vl * OL_W + 4 * VL_B * SNOVA_ol + 2 * SNOVA_vl * OL_W + 4 * SF_B) +              \
	 SNOVA_o * SNOVA_v * SNOVA_l2 + NUM_PUB_GF + SNOVA_vl * SNOVA_vl + STACK_EXPAND_T12 + STACK_EXPAND_PUBLIC)

DEFINE_CLEAR_STACK(clear_stack_sk_expand, STACK_SK_EXPAND)

int SNOVA_NAMESPACE(sk_expand)(expanded_SK *skx, const uint8_t *sk) {
	int res = sk_expand_impl(skx, sk);
	clear_stack_sk_expand();

	return res;
}

/**
 * Multiply the blocks of l elements by S^ab. Input are the multiples of the vector.
 */
#if SNOVA_l == 2
#define BLOCK_MASK 0x0f0f0f0f0f0f0f0full
#elif SNOVA_l == 3
#define BLOCK_MASK 0x000f00f00f00f00full
#elif SNOVA_l == 4
#define BLOCK_MASK 0x000f000f000f000full
#elif SNOVA_l == 5
#define BLOCK_MASK 0x00000f0000f0000full
#endif

static inline uint64_t mul_S(const uint64_t *tab, int ab) {
	uint64_t res = 0;
	for (int i1 = 0; i1 < SNOVA_l; i1++) {
		uint64_t val = 0;
		for (int k1 = 0; k1 < SNOVA_l; k1++) {
			val ^= tab[gf_S[ab * SNOVA_l2 + i1 * SNOVA_l + k1]] >> (4 * k1);
		}
		res ^= (val & BLOCK_MASK) << (4 * i1);
	}
	return res;
}

/**
 * Multiply r vectors by the public matrix M[num][r], or M[r][num] if transposed. The output are the multiples of the
 * num resulting vectors.
 */
static inline void mul_AB(uint64_t *res, const size_t res_stride, const uint64_t *vec, const uint8_t *M, const int num,
                          const int num_stride, const int r_stride) {
	// Multiples by 0, 1, x and x + 1
	uint64_t tab[SNOVA_r][4];

	for (int k1 = 0; k1 < SNOVA_r; k1++) {
		tab[k1][0] = 0;
		tab[k1][1] = vec[k1];
		tab[k1][2] = mul_x(vec[k1]);
		tab[k1][3] = tab[k1][1] ^ tab[k1][2];
	}

	for (int i1 = 0; i1 < num; i1++) {
		uint64_t lo = 0;
		uint64_t hi = 0;
		for (int k1 = 0; k1 < SNOVA_r; k1++) {
			uint8_t val = M[i1 * num_stride + k1 * r_stride];
			lo ^= tab[k1][val & 3];
			hi ^= tab[k1][val >> 2];
		}
		make_multiples(&res[i1 * res_stride], lo ^ mul_x(mul_x(hi)));
	}
}

/**
 * Coefficients of the oil variables
 *
 * The columns of the gauss matrix are ordered as (tj2, idx, tj1). This permutes the variables with respect to the
 * specification, but does not change whether the matrix is invertible nor the solution itself.
 *
 * G12, G21 are the whipped F12 and F21, [m1][l * r][OL_W]
 */
static void gen_gauss(uint64_t (*gauss)[GAUSS_W + 1], const uint64_t *G12, const uint64_t *G21, const uint8_t *A,
                      const uint8_t *B, const uint8_t *q12) {
	// Multiples of S^b * G12 and S^a * G21
	uint64_t tabS12[SNOVA_l2][16];
	uint64_t tabS21[SNOVA_l2][16];
	// After applying q1, q2, Q1 and Q2
	uint64_t K12[SNOVA_oa][OL_W][SNOVA_r];
	uint64_t K21[SNOVA_oa][OL_W][SNOVA_r];
	// Multiples of the above after applying A or B
	uint64_t tabA[SNOVA_r][OL_W][SNOVA_alpha * 16];
	uint64_t tabB[SNOVA_l][OL_W][SNOVA_alpha * 16];

	for (int mp = 0; mp < SNOVA_m1; mp++)
		for (int k1 = 0; k1 < SNOVA_r; k1++)
			for (int w = 0; w < OL_W; w++) {
				for (int c1 = 0; c1 < SNOVA_l; c1++) {
					uint64_t *tab12 = tabS12[c1 * SNOVA_l];
					uint64_t *tab21 = tabS21[c1];

					make_multiples(tab12, G12[((mp * SNOVA_l + c1) * SNOVA_r + k1) * OL_W + w]);
					make_multiples(tab21, G21[((mp * SNOVA_l + c1) * SNOVA_r + k1) * OL_W + w]);
					for (int ab = 1; ab < SNOVA_l; ab++) {
						make_multiples(tabS12[c1 * SNOVA_l + ab], mul_S(tab12, ab));
						make_multiples(tabS21[ab * SNOVA_l + c1], mul_S(tab21, ab));
					}
				}

				for (int mi = 0; mi < SNOVA_o; mi++)
					for (int alpha = 0; alpha < SNOVA_alpha; alpha++) {
						if (i_prime(mi, alpha) != mp) {
							continue;
						}
						int idx = mi * SNOVA_alpha + alpha;
						uint64_t s12 = 0;
						uint64_t s21 = 0;
						for (int ab = 0; ab < SNOVA_l2; ab++) {
							int val = q12[idx * SNOVA_l2 + ab];
							s12 ^= tabS12[ab][val];
							s21 ^= tabS21[ab][val];
						}
						K12[idx][w][k1] = s12;
						K21[idx][w][k1] = s21;
					}
			}

	for (int mi = 0; mi < SNOVA_o; mi++) {
		uint8_t At[SNOVA_r2][SNOVA_alpha];
		uint8_t Bt[SNOVA_lr][SNOVA_alpha];

		for (int alpha = 0; alpha < SNOVA_alpha; alpha++) {
			int idx = mi * SNOVA_alpha + alpha;
			const uint8_t *Ai = &A[idx * SNOVA_r2];
			const uint8_t *Bi = &B[idx * SNOVA_lr];

			for (int i1 = 0; i1 < SNOVA_r2; i1++) {
				At[i1][alpha] = Ai[i1];
			}
			for (int i1 = 0; i1 < SNOVA_lr; i1++) {
				Bt[i1][alpha] = Bi[i1];
			}

			for (int w = 0; w < OL_W; w++) {
				mul_AB(&tabA[0][w][alpha * 16], OL_W * SNOVA_alpha * 16, K12[idx][w], Ai, SNOVA_r, SNOVA_r, 1);
				mul_AB(&tabB[0][w][alpha * 16], OL_W * SNOVA_alpha * 16, K21[idx][w], Bi, SNOVA_l, 1, SNOVA_l);
			}
		}

		for (int ti1 = 0; ti1 < SNOVA_r; ti1++)
			for (int ti2 = 0; ti2 < SNOVA_l; ti2++)
				for (int tj2 = 0; tj2 < SNOVA_r; tj2++)
					for (int w = 0; w < OL_W; w++) {
						uint64_t val = 0;
						lookup_row(&val, tabB[ti2][w], At[ti1 * SNOVA_r + tj2], SNOVA_alpha, 1);
						lookup_row(&val, tabA[ti1][w], Bt[tj2 * SNOVA_l + ti2], SNOVA_alpha, 1);
						put_elems(gauss[mi * SNOVA_lr + ti1 * SNOVA_l + ti2], tj2 * SNOVA_ol + w * OL_BLK * SNOVA_l, val);
					}
	}
}

// Multiply two elements in constant time
static inline uint64_t ct_gf_mult(uint64_t a, uint64_t b) {
	uint64_t val = a * gf16_expand(b);
	return gf16_compress(val);
}

// All ones if the element is zero, otherwise zero
static inline uint64_t ct_zero_mask(uint64_t a) {
	return ~ct_bit_mask(a | (a >> 1) | (a >> 2) | (a >> 3));
}

/**
 * Gaussian elimination in constant time. Returns non-zero if the matrix is singular
 */
static int solve_gauss(uint8_t *solution, uint64_t (*gauss)[GAUSS_W + 1]) {
	uint64_t mult[GAUSS_W][4];
	uint64_t sol[GAUSS_W][4];
	uint64_t flag_redo = 0;

	for (int i = 0; i < SNOVA_olr; ++i) {
		uint64_t *gi = gauss[i];
		const int w0 = i / 16;

		// Add rows until the pivot is not zero
		for (int j = i + 1; j < SNOVA_olr; ++j) {
			uint64_t mask = ct_zero_mask(GET_ELEM(gi, i));
			for (int w = w0; w < GAUSS_W; ++w) {
				gi[w] ^= mask & gauss[j][w];
			}
		}

		uint64_t pivot = GET_ELEM(gi, i);
		flag_redo |= ct_zero_mask(pivot);

		/**
		 * Constant time GF(16) inverse
		 *
		 * Use that x^q = x and therefore x^(q-2) = x^-1
		 */
		uint64_t fact = ct_gf_mult(pivot, pivot);
		uint64_t inv = fact;
		fact = ct_gf_mult(fact, fact);
		inv = ct_gf_mult(inv, fact);
		fact = ct_gf_mult(fact, fact);
		inv = ct_gf_mult(inv, fact);

		uint64_t m0 = ct_bit_mask(inv);
		uint64_t m1 = ct_bit_mask(inv >> 1);
		uint64_t m2 = ct_bit_mask(inv >> 2);
		uint64_t m3 = ct_bit_mask(inv >> 3);

		for (int w = w0; w < GAUSS_W; ++w) {
			uint64_t val = gi[w] & m3;
			val = mul_x(val) ^ (gi[w] & m2);
			val = mul_x(val) ^ (gi[w] & m1);
			val = mul_x(val) ^ (gi[w] & m0);
			gi[w] = val;

			mult[w][0] = val;
			mult[w][1] = mul_x(mult[w][0]);
			mult[w][2] = mul_x(mult[w][1]);
			mult[w][3] = mul_x(mult[w][2]);
		}

		for (int j = i + 1; j < SNOVA_olr; ++j) {
			uint64_t *gj = gauss[j];
			uint64_t val = GET_ELEM(gj, i);
			m0 = ct_bit_mask(val);
			m1 = ct_bit_mask(val >> 1);
			m2 = ct_bit_mask(val >> 2);
			m3 = ct_bit_mask(val >> 3);

			for (int w = w0; w < GAUSS_W; ++w) {
				gj[w] ^= (mult[w][0] & m0) ^ (mult[w][1] & m1) ^ (mult[w][2] & m2) ^ (mult[w][3] & m3);
			}
		}
	}

	// Last step of Gaussian elimination. sol has the multiples of the solution by 1, x, x^2 and x^3
	memset(sol, 0, sizeof(sol));
	for (int i = SNOVA_olr - 1; i >= 0; --i) {
		uint64_t sum = 0;
		for (int w = i / 16; w < GAUSS_W; ++w)
			for (int k = 0; k < 4; k++) {
				uint64_t bits = (gauss[i][w] >> k) & 0x1111111111111111ull;
				sum ^= sol[w][k] & ((bits << 4) - bits);
			}
		// Sum of the elements
		sum ^= sum >> 32;
		sum ^= sum >> 16;
		sum ^= sum >> 8;
		sum ^= sum >> 4;

		uint64_t val = (sum ^ GET_ELEM(gauss[i], SNOVA_olr)) & 0xf;
		solution[i] = val;
		for (int k = 0; k < 4; k++) {
			sol[i / 16][k] |= val << (4 * (i % 16));
			val = mul_x(val);
		}
	}

	return flag_redo & 1;
}

/**
 * Optimized version of Sign. Deterministic using the salt provided
 */
SNOVA_NOINLINE int sign_impl(const expanded_SK *skx, uint8_t *sig, const uint8_t *digest, const size_t len_digest,
                             const uint8_t *salt) {
	const uint8_t *Am = fixedAm;
	const uint8_t *Bm = fixedBm;
	const uint8_t *q12 = fixedq12;

	const uint8_t *P11 = (const uint8_t *)skx->P11;
	const sk_word *T12b = (const sk_word *)skx->T12;
	const sk_word *F01 = (const sk_word *)skx->F12;
	const sk_word *F23 = (const sk_word *)skx->F21;

	// Calculate message hash of size o * l * r
	uint8_t hash_in_GF16[GF16_HASH];

	uint8_t sign_hashb[BYTES_HASH];
	hash_combined(sign_hashb, digest, len_digest, skx->pk_hash, salt);
	convert_bytes_to_GF(hash_in_GF16, sign_hashb, GF16_HASH);

	uint8_t signature_in_GF[SNOVA_n * SNOVA_lr];
	uint8_t num_sign = 0;
	int res = -1;

	/**
	 * All variables that may contain secrets
	 */
	uint8_t vinegar_in_byte[NUM_GEN_SEC_BYTES];
	uint8_t solution[SNOVA_olr];
	uint8_t Fvv[SNOVA_olr];

	uint64_t whipped_sig[SNOVA_vl * LR_W];
	uint64_t whipped_tab[SNOVA_vl * LR_W * 16];
	uint64_t whipped_b[KAR * SNOVA_vl];

	uint64_t sum_t0[LR_W];
	uint64_t sf[KAR * SNOVA_m1 * SF_B * SNOVA_vl];
	uint64_t whipped_sf[KAR * SNOVA_lr * SNOVA_m1 * SF_B];
	uint64_t sum_t1[SNOVA_m1 * SNOVA_lr * LR_W];
	uint64_t G12[SNOVA_m1 * SNOVA_lr * OL_W];
	uint64_t G21[SNOVA_m1 * SNOVA_lr * OL_W];
	uint64_t gauss[SNOVA_olr][GAUSS_W + 1];

	uint64_t planes[4 * SF_B];
	uint64_t solution_b[KAR * SNOVA_ol];
	uint64_t T12k[KAR * VL_B * SNOVA_ol];
	uint64_t delta_b[KAR * SNOVA_r * VL_B];
	uint64_t delta[4 * VL_B];

	shake_t v_instance;

	// Probability of reaching num_sign == 255 is about q^{-254}
	while (++num_sign < 255) {
		// generate the vinegar value
		shake256_init(&v_instance);
		shake_absorb(&v_instance, skx->sk_seed, SEED_LENGTH_PRIVATE);
		shake_absorb(&v_instance, digest, len_digest);
		shake_absorb(&v_instance, salt, BYTES_SALT);
		shake_absorb(&v_instance, &num_sign, 1);
		shake_finalize(&v_instance);
		shake_squeeze(vinegar_in_byte, NUM_GEN_SEC_BYTES, &v_instance);

		convert_bytes_to_GF(signature_in_GF, vinegar_in_byte, SNOVA_v * SNOVA_lr);

		whip_signature(whipped_sig, signature_in_GF, SNOVA_v);

		for (int x = 0; x < SNOVA_vl; x++) {
			memset(planes, 0, sizeof(planes));
			for (int w = 0; w < LR_W; w++) {
				make_multiples(&whipped_tab[(x * LR_W + w) * 16], whipped_sig[x * LR_W + w]);
				put_planes(planes, 1, 16 * w, whipped_sig[x * LR_W + w]);
			}
			kar_expand(&whipped_b[x], SNOVA_vl, planes[0], planes[1], planes[2], planes[3]);
		}

		/**
		 * Evaluate whipped central map
		 */
		// Right. P11 is public
		for (int mi = 0; mi < SNOVA_m1; ++mi)
			for (int x = 0; x < SNOVA_vl; x++) {
				memset(sum_t0, 0, sizeof(sum_t0));
				lookup_row(sum_t0, whipped_tab, &P11[(mi * SNOVA_vl + x) * SNOVA_vl], SNOVA_vl, LR_W);

				// Combine with F12 and F21
				for (int d = 0; d < SF_B; d++) {
					size_t pos = (mi * SF_B + d) * SNOVA_vl + x;
					planes[d] = F01[pos];
					planes[SF_B + d] = F01[SNOVA_m1 * SF_B * SNOVA_vl + pos];
					planes[2 * SF_B + d] = F23[pos];
					planes[3 * SF_B + d] = F23[SNOVA_m1 * SF_B * SNOVA_vl + pos];
				}
				for (int w = 0; w < LR_W; w++) {
					put_planes(planes, SF_B, 16 * w, sum_t0[w]);
				}
				for (int d = 0; d < SF_B; d++) {
					kar_expand(&sf[(mi * SF_B + d) * SNOVA_vl + x], SNOVA_m1 * SF_B * SNOVA_vl, planes[d],
					           planes[SF_B + d], planes[2 * SF_B + d], planes[3 * SF_B + d]);
				}
			}

		// Left, transposed whipped_sig. Also whips F12 and F21
		bs_matmul(whipped_sf, whipped_b, SNOVA_lr, sf, SNOVA_m1 * SF_B, SNOVA_vl);

		for (int mi = 0; mi < SNOVA_m1; ++mi)
			for (int s = 0; s < SNOVA_lr; s++) {
				for (int d = 0; d < SF_B; d++) {
					kar_reduce(&planes[d], SF_B, &whipped_sf[(s * SNOVA_m1 + mi) * SF_B + d], SNOVA_lr * SNOVA_m1 * SF_B);
				}
				for (int w = 0; w < LR_W; w++) {
					sum_t1[(mi * SNOVA_lr + s) * LR_W + w] =
					    get_planes(planes, SF_B, 16 * w, w < LR_W - 1 ? 16 : SNOVA_lr - 16 * (LR_W - 1));
				}
				for (int w = 0; w < OL_W; w++) {
					int pos = SNOVA_lr + w * OL_BLK * SNOVA_l;
					G12[(mi * SNOVA_lr + s) * OL_W + w] = get_planes(planes, SF_B, pos, OL_LANES(w));
					G21[(mi * SNOVA_lr + s) * OL_W + w] = get_planes(planes, SF_B, pos + SNOVA_ol, OL_LANES(w));
				}
			}

		// Apply A, B, q1 and q2, aka E matrix
		apply_E(Fvv, sum_t1, Am, Bm, q12);

		/**
		 * Solve for the oil variables
		 */
		memset(gauss, 0, sizeof(gauss));
		gen_gauss(gauss, G12, G21, Am, Bm, q12);
		for (int i1 = 0; i1 < SNOVA_olr; i1++) {
			put_elems(gauss[i1], SNOVA_olr, hash_in_GF16[i1] ^ Fvv[i1]);
		}

		if (solve_gauss(solution, gauss)) {
			continue;
		}

		// Establish signature using T12. Undo the permutation of the variables
		for (int y = 0; y < SNOVA_ol; y++) {
			memset(planes, 0, sizeof(planes));
			for (int j1 = 0; j1 < SNOVA_r; j1++) {
				uint64_t val = solution[j1 * SNOVA_ol + y];
				signature_in_GF[SNOVA_v * SNOVA_lr + y * SNOVA_r + j1] = val;
				for (int k = 0; k < 4; k++) {
					planes[k] |= ((val >> k) & 1) << j1;
				}
			}
			kar_expand(&solution_b[y], SNOVA_ol, planes[0], planes[1], planes[2], planes[3]);

			for (int d = 0; d < VL_B; d++) {
				const sk_word *T12d = &T12b[d * SNOVA_ol + y];
				kar_expand(&T12k[d * SNOVA_ol + y], VL_B * SNOVA_ol, T12d[0], T12d[VL_B * SNOVA_ol],
				           T12d[2 * VL_B * SNOVA_ol], T12d[3 * VL_B * SNOVA_ol]);
			}
		}

		bs_matmul(delta_b, solution_b, SNOVA_r, T12k, VL_B, SNOVA_ol);

		for (int j1 = 0; j1 < SNOVA_r; j1++) {
			for (int d = 0; d < VL_B; d++) {
				kar_reduce(&delta[d], VL_B, &delta_b[j1 * VL_B + d], SNOVA_r * VL_B);
			}
			for (int x = 0; x < SNOVA_vl; x += 16) {
				int num = SNOVA_vl - x < 16 ? SNOVA_vl - x : 16;
				uint64_t val = get_planes(delta, VL_B, x, num);
				for (int i1 = 0; i1 < num; i1++) {
					signature_in_GF[(x + i1) * SNOVA_r + j1] ^= (val >> (4 * i1)) & 0xf;
				}
			}
		}

		res = 0;
		break;
	}

	if (res) {
		memset(sig, 0, BYTES_SIGNATURE);
		return res;
	}

	compress_gf(sig, signature_in_GF, SNOVA_n * SNOVA_lr);
	memcpy(sig + BYTES_SIGNATURE - BYTES_SALT, salt, BYTES_SALT);

	return 0;
}

#define STACK_WHIP_SIGNATURE (8 * (SNOVA_l * 16 + LR_W + 1))
#define STACK_APPLY_E (8 * (SNOVA_m1 * SNOVA_l2 * R2_W * 16 + R2_W + 3 * SNOVA_r * L_CHUNKS + L_CHUNKS))
#define STACK_GEN_GAUSS                                                                                                      \
	(8 * (2 * SNOVA_l2 * 16 + 2 * SNOVA_oa * OL_W * SNOVA_r + (SNOVA_r + SNOVA_l) * OL_W * SNOVA_alpha * 16 + 4 * SNOVA_r) + \
	 (SNOVA_r2 + SNOVA_lr) * SNOVA_alpha)
#define STACK_SOLVE_GAUSS (8 * 8 * GAUSS_W)

#define STACK_SIGN                                                                                                         \
	(GF16_HASH + BYTES_HASH + SNOVA_n * SNOVA_lr + NUM_GEN_SEC_BYTES + 2 * SNOVA_olr + 2 * sizeof(shake_t) +              \
	 8 * (SNOVA_vl * LR_W + SNOVA_vl * LR_W * 16 + KAR * SNOVA_vl + LR_W + KAR * SNOVA_m1 * SF_B * SNOVA_vl +             \
	      KAR * SNOVA_lr * SNOVA_m1 * SF_B + SNOVA_m1 * SNOVA_lr * LR_W + 2 * SNOVA_m1 * SNOVA_lr * OL_W +                 \
	      SNOVA_olr * (GAUSS_W + 1) + 4 * SF_B + KAR * SNOVA_ol + KAR * VL_B * SNOVA_ol + KAR * SNOVA_r * VL_B + 4 * VL_B) + \
	 STACK_WHIP_SIGNATURE + STACK_BS_MATMUL + STACK_APPLY_E + STACK_GEN_GAUSS + STACK_SOLVE_GAUSS)

DEFINE_CLEAR_STACK(clear_stack_sign, STACK_SIGN)

int SNOVA_NAMESPACE(sign)(const expanded_SK *skx, uint8_t *sig, const uint8_t *digest, const size_t len_digest,
                          const uint8_t *salt) {
	int res = sign_impl(skx, sig, digest, len_digest, salt);
	clear_stack_sign();

	return res;
}

/**
 * PK expansion. The array P is used as uint8_t [m1][n * l][n * l], the rows of P
 */
int SNOVA_NAMESPACE(pk_expand)(expanded_PK *pkx, const uint8_t *pk) {
	memcpy(pkx->pk_seed, pk, SEED_LENGTH_PUBLIC);
	shake256(pkx->pk_hash, BYTES_PK_HASH, pk, BYTES_PK);

	/**
	 * Create P matrix
	 */
	uint8_t P_matrix[NUM_PUB_GF];
	uint8_t P22[SNOVA_m1 * SNOVA_o * SNOVA_o * SNOVA_l2];

	uint8_t *P11 = P_matrix;
	uint8_t *P12 = P_matrix + SNOVA_m1 * SNOVA_v * SNOVA_v * SNOVA_l2;
	uint8_t *P21 = P_matrix + SNOVA_m1 * SNOVA_v * SNOVA_n * SNOVA_l2;

	convert_bytes_to_GF(P22, pk + SEED_LENGTH_PUBLIC, NUMGF_PK);
	expand_public(P_matrix, pk);

	uint8_t *row = (uint8_t *)pkx->P;

	for (int mi = 0; mi < SNOVA_m1; ++mi) {
		for (int ni = 0; ni < SNOVA_v; ++ni)
			for (int i1 = 0; i1 < SNOVA_l; i1++) {
				gather_row(row, &P11[(mi * SNOVA_v + ni) * SNOVA_v * SNOVA_l2], i1, SNOVA_v);
				gather_row(row + SNOVA_vl, &P12[(mi * SNOVA_v + ni) * SNOVA_o * SNOVA_l2], i1, SNOVA_o);
				row += SNOVA_nl;
			}
		for (int ni = 0; ni < SNOVA_o; ++ni)
			for (int i1 = 0; i1 < SNOVA_l; i1++) {
				gather_row(row, &P21[(mi * SNOVA_o + ni) * SNOVA_v * SNOVA_l2], i1, SNOVA_v);
				gather_row(row + SNOVA_vl, &P22[(mi * SNOVA_o + ni) * SNOVA_o * SNOVA_l2], i1, SNOVA_o);
				row += SNOVA_nl;
			}
	}

	return 0;
}

/**
 * Optimized version of verify. All data is public
 */
int SNOVA_NAMESPACE(verify)(const expanded_PK *pkx, const uint8_t *sig, const uint8_t *digest, const size_t len_digest) {
	const uint8_t *Am = fixedAm;
	const uint8_t *Bm = fixedBm;
	const uint8_t *q12 = fixedq12;

	uint8_t signature_in_GF[NUMGF_SIGNATURE];
	convert_bytes_to_GF(signature_in_GF, sig, NUMGF_SIGNATURE);

	/**
	 * Whip signature
	 */
	uint64_t whipped_sig[SNOVA_nl * LR_W];
	uint64_t whipped_tab[SNOVA_nl * LR_W * 16];
	uint8_t whipped_col[SNOVA_lr][SNOVA_nl];

	whip_signature(whipped_sig, signature_in_GF, SNOVA_n);

	for (int x = 0; x < SNOVA_nl; x++) {
		for (int w = 0; w < LR_W; w++) {
			make_multiples(&whipped_tab[(x * LR_W + w) * 16], whipped_sig[x * LR_W + w]);
		}
		for (int s = 0; s < SNOVA_lr; s++) {
			whipped_col[s][x] = GET_ELEM(&whipped_sig[x * LR_W], s);
		}
	}

	/**
	 * Evaluate whipped central map
	 */
	const uint8_t *P = (const uint8_t *)pkx->P;
	uint64_t sum_t0_tab[SNOVA_nl * LR_W * 16];
	uint64_t sum_t1[SNOVA_m1 * SNOVA_lr * LR_W] = {0};

	for (int mi = 0; mi < SNOVA_m1; ++mi) {
		// Right
		for (int x = 0; x < SNOVA_nl; x++) {
			uint64_t sum_t0[LR_W] = {0};
			lookup_row(sum_t0, whipped_tab, &P[(mi * SNOVA_nl + x) * SNOVA_nl], SNOVA_nl, LR_W);
			for (int w = 0; w < LR_W; w++) {
				make_multiples(&sum_t0_tab[(x * LR_W + w) * 16], sum_t0[w]);
			}
		}

		// Left, transposed whipped_sig
		for (int s = 0; s < SNOVA_lr; s++) {
			lookup_row(&sum_t1[(mi * SNOVA_lr + s) * LR_W], sum_t0_tab, whipped_col[s], SNOVA_nl, LR_W);
		}
	}

	// Apply A, B, q1 and q2, aka E matrix
	uint8_t hash_in_GF[SNOVA_olr];
	apply_E(hash_in_GF, sum_t1, Am, Bm, q12);

	/**
	 * Check hashes
	 */
	uint8_t signed_bytes[BYTES_HASH];
	uint8_t signed_gf[GF16_HASH] = {0};
	const uint8_t *salt = sig + BYTES_SIGNATURE - BYTES_SALT;

	hash_combined(signed_bytes, digest, len_digest, pkx->pk_hash, salt);
	convert_bytes_to_GF(signed_gf, signed_bytes, GF16_HASH);

	for (int i = 0; i < GF16_HASH; ++i) {
		if (hash_in_GF[i] != signed_gf[i]) {
			return -1;
		}
	}

	return 0;
}
