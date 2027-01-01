// SPDX-License-Identifier: MIT

/**
 * Optimized q=16 implementation for ARM NEON (AArch64). Target is the Cortex-A76, but any AArch64 processor
 * can be used.
 *
 * This is a port of snova_avx2.c. Every 256-bit AVX2 vector is represented by two 128-bit NEON registers that are handled as
 * the two 128-bit lanes of the AVX2 vector. As a result, the data layout is the same as that of snova_avx2.c, including the
 * precomputed tables, which are shared with snova_avx2.c (abq/abq_avx2_*.h). The table lookup vpshufb becomes tbl.
 *
 * This implementation is based on code written by the authors, which was then optimized with the assistance of Claude Code.
 *
 * Copyright (c) 2026 SNOVA TEAM
 */

#if !defined(__aarch64__) || !defined(__ARM_NEON)
#error "snova_neon.c requires AArch64 with NEON"
#endif

#include <arm_neon.h>
#include <stdalign.h>
#include <stdint.h>
#include <string.h>

#include "snova.h"
#include "symmetric.h"


// The implementation based on tbl supports r <= 8
_Static_assert((SNOVA_r <= 8), "(SNOVA_r <= 8)");

// The conversion of the public key to row pairs is implemented for l = 4 and l = 5, the parameters of abq_avx2.h
_Static_assert((SNOVA_l == 4 || SNOVA_l == 5), "(SNOVA_l == 4 || SNOVA_l == 5)");

// expand_T12_pairs generates the tables for a row of cells of T12 in one vector
_Static_assert((SNOVA_o * SNOVA_l <= 32), "(SNOVA_o * SNOVA_l <= 32)");

#define gf16_expand(a) (((a) | ((a) << 3) | ((a) << 6) | ((a) << 9)) & 0x1111)
#define gf16_compress(a) (((a) & 0xf) ^ (((a) >> 3) & 0xe) ^ (((a) >> 6) & 0xe) ^ (((a) >> 7) & 0x1) ^ (((a) >> 9) & 0xe) ^ (((a) >> 10) & 0x3) ^ (((a) >> 12) & 0xe) ^ (((a) >> 13) & 0x7))

/**
 * Utilities
 */

static inline void convert_bytes_to_GF(uint8_t *gf_array, const uint8_t *byte_array, size_t num) {
	for (size_t idx = 0; idx < num / 2; idx++) {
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
 * NEON implementation
 *
 * All bulk arithmetic is done on matrices in "row pair" format: rows 2 * p and 2 * p + 1 of a GF(16) matrix share a
 * byte vector, with the even row in the low nibbles and the odd row in the high nibbles.
 *
 * Multiplication uses tbl. A table of 16 bytes contains the products of two elements a and b with all elements of GF(16),
 *
 *     table[x] = a * x | (b * x) << 4
 *
 * such that one tbl performs 32 multiplications and directly produces a row pair. No further reduction is needed.
 *
 * - For secret a and b the tables are generated in constant time, see gen_tables. These tables are used for many vectors.
 * - For public a and b (A, B, q1, q2 and S) the tables are taken from mult_tab using a precalculated offset.
 *
 * There are no memory accesses that depend on secret data.
 *
 * In this format SNOVA can be evaluated using ordinary matrix products. With V = v * l, O = o * l, N = n * l and LR = l * r:
 *
 * - The whipped signature W is an (N x LR) matrix. Element [ni * l + i1][ab * r + j1] is (S^ab * sig[ni])[i1][j1].
 * - The whipped central map is W^t * P[mi] * W for all mi. Both products use the tables for W^t, the second one as
 *   W^t * (W^t * P[mi])^t. The m1 matrices are concatenated and handled simultaneously. The same tables are used for F12 and F21.
 * - As Q1 = sum_c q1[c] * S^c, multiplication by Q1 is combined with the sum over q2 using the products q1[c] * q2[b1].
 *   The same holds for Q2 and q1. These sums are evaluated for two values of alpha simultaneously.
 */

#define NEON_INLINE static SNOVA_FORCE_INLINE

#define ROUND_UP(x, n) (((x) + (n) - 1) / (n) * (n))

#define VL (SNOVA_v * SNOVA_l)
#define OL (SNOVA_o * SNOVA_l)
#define NL (SNOVA_n * SNOVA_l)
#define OLR (SNOVA_o * SNOVA_lr)

// Number of row pairs
#define VL_P ((VL + 1) / 2)
#define OL_P ((OL + 1) / 2)
#define NL_P ((NL + 1) / 2)
#define LR_P ((SNOVA_lr + 1) / 2)
#define L_P ((SNOVA_l + 1) / 2)
#define R_P ((SNOVA_r + 1) / 2)
#define L2_P ((SNOVA_l2 + 1) / 2)
#define R2_P ((SNOVA_r2 + 1) / 2)

// The transpose always writes a multiple of 16 row pairs
#define VL_Q ROUND_UP(VL_P, 16)
#define OL_Q ROUND_UP(OL_P, 16)
#define NL_Q ROUND_UP(NL_P, 16)

// Row strides in bytes. The rows of concatenated matrices have room to read or write a full vector at any column.
#define OL_S ROUND_UP(OL, 32)
#define VL_S ROUND_UP(VL, 32)
#define LR_S ROUND_UP(SNOVA_lr + 8 - SNOVA_r, 32)
#define R2_S ROUND_UP(SNOVA_r2, 32)
#define OL2_S ROUND_UP(OL *SNOVA_l, 32)
#define OLR_S ROUND_UP(OLR, 32)
#define MO_S ROUND_UP(SNOVA_m1 *SNOVA_o, 32)
#define MVL_S ROUND_UP(SNOVA_m1 *VL + 32, 32)
#define MOL_S ROUND_UP(SNOVA_m1 *OL + 32, 32)
#define MNL_S ROUND_UP(SNOVA_m1 *NL + 32, 32)
#define MLR_S ROUND_UP(SNOVA_m1 *SNOVA_lr + 32, 32)

/**
 * Vectors of 32 bytes, the equivalent of an AVX2 register. Operations that move data between bytes do so within each half
 * (lane), exactly like the corresponding AVX2 instructions.
 */
typedef struct {
	uint8x16_t lo, hi;
} v256;

#define AS_U16(x) vreinterpretq_u16_u8(x)
#define AS_U32(x) vreinterpretq_u32_u8(x)
#define AS_U64(x) vreinterpretq_u64_u8(x)
#define FROM_U16(x) vreinterpretq_u8_u16(x)
#define FROM_U32(x) vreinterpretq_u8_u32(x)
#define FROM_U64(x) vreinterpretq_u8_u64(x)

NEON_INLINE v256 v_make(uint8x16_t lo, uint8x16_t hi) {
	v256 r;
	r.lo = lo;
	r.hi = hi;
	return r;
}

NEON_INLINE v256 v_zero(void) {
	return v_make(vdupq_n_u8(0), vdupq_n_u8(0));
}

NEON_INLINE v256 v_load(const uint8_t *p) {
	return v_make(vld1q_u8(p), vld1q_u8(p + 16));
}

NEON_INLINE void v_store(uint8_t *p, v256 x) {
	vst1q_u8(p, x.lo);
	vst1q_u8(p + 16, x.hi);
}

NEON_INLINE v256 v_and(v256 a, v256 b) {
	return v_make(vandq_u8(a.lo, b.lo), vandq_u8(a.hi, b.hi));
}

NEON_INLINE v256 v_or(v256 a, v256 b) {
	return v_make(vorrq_u8(a.lo, b.lo), vorrq_u8(a.hi, b.hi));
}

NEON_INLINE v256 v_xor(v256 a, v256 b) {
	return v_make(veorq_u8(a.lo, b.lo), veorq_u8(a.hi, b.hi));
}

// Low and high nibbles: the even and odd rows of a row pair
NEON_INLINE v256 v_even(v256 x) {
	return v_make(vandq_u8(x.lo, vdupq_n_u8(0xf)), vandq_u8(x.hi, vdupq_n_u8(0xf)));
}

NEON_INLINE v256 v_odd(v256 x) {
	return v_make(vshrq_n_u8(x.lo, 4), vshrq_n_u8(x.hi, 4));
}

NEON_INLINE v256 v_shl4(v256 x) {
	return v_make(vshlq_n_u8(x.lo, 4), vshlq_n_u8(x.hi, 4));
}

/**
 * Table lookup with the same table for both halves. Unlike vpshufb, tbl returns 0 for any index of 16 or more. All indices
 * used here are either below 16 or 0x80 or more, for which both give the same result.
 */
NEON_INLINE v256 v_shuffle(uint8x16_t table, v256 x) {
	return v_make(vqtbl1q_u8(table, x.lo), vqtbl1q_u8(table, x.hi));
}

// Table lookup with a separate table for each half
NEON_INLINE v256 v_shuffle2(v256 table, v256 x) {
	return v_make(vqtbl1q_u8(table.lo, x.lo), vqtbl1q_u8(table.hi, x.hi));
}

#define LOAD128(p) vld1q_u8((const uint8_t *)(p))
#define STORE128(p, x) vst1q_u8((uint8_t *)(p), x)
#define LOAD256(p) v_load((const uint8_t *)(p))
#define STORE256(p, x) v_store((uint8_t *)(p), x)
#define LOAD_TABLE(p) vld1q_u8((const uint8_t *)(p))

// Even and odd rows of a row pair
#define ROW_EVEN(x) v_even(x)
#define ROW_ODD(x) v_odd(x)

#define PUB_PAIR(a, b) ((uint16_t)(16 * ((a) | ((b) << 4))))

/**
 * Tables that depend on A, B, q1 and q2 only. These are public.
 *
 * A lane is a combination idx = mi * alpha_max + alpha. Lanes are grouped by mi_prime and handled in pairs. Lane
 * NUM_LANES is zero and used as padding.
 */
#define NUM_LANES (SNOVA_o * SNOVA_alpha)
#define MI_LANES ROUND_UP(SNOVA_o *((SNOVA_alpha + SNOVA_m1 - 1) / SNOVA_m1), 2)

typedef struct {
	uint16_t num_pairs[SNOVA_m1];
	uint16_t lane[SNOVA_m1][MI_LANES];
	// q1[a1] * q2[b1] for a pair of lanes
	uint16_t qq[SNOVA_m1][MI_LANES / 2][SNOVA_l2];
	// Pairs of rows of A and pairs of columns of B, [lane][k1][pair]
	uint16_t A[NUM_LANES + 1][SNOVA_r * R_P];
	uint16_t B[NUM_LANES + 1][SNOVA_r * L_P];
} abq_tab_t;

typedef struct {
	// Pairs of elements of A and B^t
	uint16_t A[NUM_LANES][R2_P];
	uint16_t Bt[NUM_LANES][LR_P];
} abq_sign_tab_t;

#define WHIP_P (SNOVA_l / 2 + 1)

#if SNOVA_l == 5
/**
 * Tables to convert cells to row pairs, see pack_cells. Indices are odd row of cells, start position is odd, and cell.
 */
typedef struct {
	uint8_t even[32];   // Byte that contains the even row
	uint8_t odd[32];    // Byte that contains the odd row
	uint8_t select[32]; // Nibble to use from even
	uint8_t swap[32];   // 0xff if the nibbles are reversed
} pack_tab_t;
#endif

/**
 * Precomputed tables, generated by gen_abq.c. These are the tables of snova_avx2.c, which has the same layout:
 *
 * - mult_tab, the products with two public elements a and b, indexed by 16 * (a | b << 4)
 * - fixed_abq_tab and fixed_abq_sign_tab, see above
 * - The powers of S as elements, S_cell, as pairs of elements, S_pair[k1][pair (c, i1)], and as tables used for whipping the
 *   signature, S_whip[odd][ab / 2][k1][pair][ab & 1]. If l is odd, the first row of a cell can be the odd row of a row pair.
 *   This is the first index of S_whip.
 * - pack_tab if l is 5
 */
#include "abq_avx2.h"

/**
 * Utilities for NEON
 */

NEON_INLINE uint64_t load64(const uint8_t *p) {
	uint64_t x;
	memcpy(&x, p, 8);
	return x;
}

NEON_INLINE void store64(uint8_t *p, uint64_t x) {
	memcpy(p, &x, 8);
}

// Transpose 2 x 2 blocks of nibbles
NEON_INLINE uint8x16_t transpose_nibbles128(uint8x16_t x) {
	const uint16x8_t y = AS_U16(x);
	const uint16x8_t t = vandq_u16(veorq_u16(y, vshrq_n_u16(y, 4)), vdupq_n_u16(0x00f0));
	return FROM_U16(veorq_u16(y, veorq_u16(t, vshlq_n_u16(t, 4))));
}

NEON_INLINE v256 transpose_nibbles(v256 x) {
	return v_make(transpose_nibbles128(x.lo), transpose_nibbles128(x.hi));
}

// Multiply all nibbles by x
NEON_INLINE uint8x16_t mul_x(uint8x16_t a) {
	const uint8x16_t high = vandq_u8(vshrq_n_u8(a, 3), vdupq_n_u8(0x11));
	const uint8x16_t t = veorq_u8(vandq_u8(a, vdupq_n_u8(0x77)), high);
	return veorq_u8(vaddq_u8(t, t), high);
}

/**
 * Generate the multiplication tables of 16 bytes (a | b << 4) in constant time.
 *
 * As table[4 * i + j] = table[4 * i] ^ table[j], only products with 0..3 and 0, 4, 8, 12 need to be transposed.
 */
static const uint8_t gen_tables_idx[4][16] = {
	{0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3},
	{4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 6, 6, 7, 7, 7, 7},
	{8, 8, 8, 8, 9, 9, 9, 9, 10, 10, 10, 10, 11, 11, 11, 11},
	{12, 12, 12, 12, 13, 13, 13, 13, 14, 14, 14, 14, 15, 15, 15, 15},
};

NEON_INLINE void gen_tables16(uint8_t *tab, uint8x16_t ab) {
	const uint8x16_t zero = vdupq_n_u8(0);
	const uint8x16_t ab2 = mul_x(ab);
	const uint8x16_t ab4 = mul_x(ab2);
	const uint8x16_t ab8 = mul_x(ab4);
	const uint8x16_t ab3 = veorq_u8(ab, ab2);
	const uint8x16_t ab12 = veorq_u8(ab4, ab8);

	uint32x4_t low[4];
	uint8x16_t high[4];
	uint16x8_t x, y;

	// low[i] has for element 4 * i + j the products with 0, 1, 2, 3 in 32-bit word j, high[i] the products with 0, 4, 8, 12
	x = AS_U16(vzip1q_u8(zero, ab));
	y = AS_U16(vzip1q_u8(ab2, ab3));
	low[0] = vreinterpretq_u32_u16(vzip1q_u16(x, y));
	low[1] = vreinterpretq_u32_u16(vzip2q_u16(x, y));
	x = AS_U16(vzip2q_u8(zero, ab));
	y = AS_U16(vzip2q_u8(ab2, ab3));
	low[2] = vreinterpretq_u32_u16(vzip1q_u16(x, y));
	low[3] = vreinterpretq_u32_u16(vzip2q_u16(x, y));

	x = AS_U16(vzip1q_u8(zero, ab4));
	y = AS_U16(vzip1q_u8(ab8, ab12));
	high[0] = FROM_U16(vzip1q_u16(x, y));
	high[1] = FROM_U16(vzip2q_u16(x, y));
	x = AS_U16(vzip2q_u8(zero, ab4));
	y = AS_U16(vzip2q_u8(ab8, ab12));
	high[2] = FROM_U16(vzip1q_u16(x, y));
	high[3] = FROM_U16(vzip2q_u16(x, y));

#define STORE_TABLES(i, j)                                                                       \
    vst1q_u8(tab + 16 * (4 * i + j), veorq_u8(FROM_U32(vdupq_laneq_u32(low[i], j)),             \
                                              vqtbl1q_u8(high[i], vld1q_u8(gen_tables_idx[j]))));

#define STORE_TABLES4(i) STORE_TABLES(i, 0) STORE_TABLES(i, 1) STORE_TABLES(i, 2) STORE_TABLES(i, 3)

	STORE_TABLES4(0)
	STORE_TABLES4(1)
	STORE_TABLES4(2)
	STORE_TABLES4(3)

#undef STORE_TABLES4
#undef STORE_TABLES
}

// Tables for 32 bytes
NEON_INLINE void gen_tables(uint8_t *tab, v256 ab) {
	gen_tables16(tab, ab.lo);
	gen_tables16(tab + 256, ab.hi);
}

// Generate a single table
NEON_INLINE uint8x16_t gen_table(uint32_t ab) {
	const uint32_t h1 = (ab >> 3) & 0x11;
	const uint32_t ab2 = (((ab & 0x77) ^ h1) << 1) ^ h1;
	const uint32_t h2 = (ab2 >> 3) & 0x11;
	const uint32_t ab4 = (((ab2 & 0x77) ^ h2) << 1) ^ h2;
	const uint32_t h4 = (ab4 >> 3) & 0x11;
	const uint32_t ab8 = (((ab4 & 0x77) ^ h4) << 1) ^ h4;
	const uint8x16_t low = FROM_U32(vdupq_n_u32((ab << 8) | (ab2 << 16) | ((ab ^ ab2) << 24)));
	const uint8x16_t high = FROM_U32(vdupq_n_u32((ab4 << 8) | (ab8 << 16) | ((ab4 ^ ab8) << 24)));
	return veorq_u8(low, vqtbl1q_u8(high, vld1q_u8(gen_tables_idx[0])));
}

/**
 * Tables for multiplication by A^t, given the row pairs of A. The result is [row pair of A][row pair of A^t][even / odd].
 * Always writes a multiple of 32 tables, the excess is overwritten by the next row pair. TAB_SIZE has room for the last one.
 */
#define TAB_BYTES(num_cols) (32 * (((num_cols) + 1) / 2))
#define TAB_SIZE(num_p, num_cols) ((num_p) * TAB_BYTES(num_cols) + 512)

NEON_INLINE void gen_tables_transposed(uint8_t *tab, const uint8_t *a, size_t a_s, int num_p, int num_cols) {
	for (int i1 = 0; i1 < num_p; i1++)
		for (int j1 = 0; j1 < num_cols; j1 += 32) {
			gen_tables(tab + i1 * TAB_BYTES(num_cols) + 16 * j1, transpose_nibbles(LOAD256(a + i1 * a_s + j1)));
		}
}

// Transpose 8 x 8 pairs of nibbles, given as 16-bit elements
NEON_INLINE void transpose8x8(uint16x8_t x[8]) {
	uint16x8_t y[8];
	for (int k1 = 0; k1 < 4; k1++) {
		y[2 * k1] = vzip1q_u16(x[k1], x[k1 + 4]);
		y[2 * k1 + 1] = vzip2q_u16(x[k1], x[k1 + 4]);
	}
	for (int k1 = 0; k1 < 4; k1++) {
		x[2 * k1] = vzip1q_u16(y[k1], y[k1 + 4]);
		x[2 * k1 + 1] = vzip2q_u16(y[k1], y[k1 + 4]);
	}
	for (int k1 = 0; k1 < 4; k1++) {
		y[2 * k1] = vzip1q_u16(x[k1], x[k1 + 4]);
		y[2 * k1 + 1] = vzip2q_u16(x[k1], x[k1 + 4]);
	}
	for (int k1 = 0; k1 < 8; k1++) {
		x[k1] = y[k1];
	}
}

/**
 * Transpose a matrix of row pairs, using blocks of 8 x 16 elements: 8 row pairs of src become 8 row pairs of dst, as 8 x 8 blocks
 * of 16-bit pairs of nibbles. Here rows_p is the number of row pairs of src and cols_p the number of row pairs of dst. As only
 * full blocks are written, dst must have a multiple of 8 row pairs.
 *
 * Unlike snova_avx2.c, the two halves of a 256-bit vector are transposed separately: both at once need all 32 registers.
 */
NEON_INLINE void transpose_pairs(uint8_t *dst, size_t dst_s, const uint8_t *src, size_t src_s, int rows_p, int cols_p) {
	for (int i1 = 0; i1 < rows_p; i1 += 8)
		for (int j1 = 0; j1 < cols_p; j1 += 8) {
			uint16x8_t x[8];
			for (int k1 = 0; k1 < 8; k1++) {
				x[k1] = vdupq_n_u16(0);
				if (i1 + k1 < rows_p) {
					x[k1] = AS_U16(transpose_nibbles128(LOAD128(src + (i1 + k1) * src_s + 2 * j1)));
				}
			}
			transpose8x8(x);
			for (int k1 = 0; k1 < 8; k1++) {
				STORE128(dst + (j1 + k1) * dst_s + 2 * i1, FROM_U16(x[k1]));
			}
		}
}

/**
 * If the number of columns per matrix is odd, the transpose also uses the column that follows. The result is only multiplied by
 * zero, but the column after the last of the m1 matrices must be initialized to have well defined values only.
 */
NEON_INLINE void clear_odd_column(uint8_t *a, size_t a_s, int num_p, int num_cols) {
	if (num_cols & 1) {
		for (int i1 = 0; i1 < num_p; i1++) {
			a[i1 * a_s + SNOVA_m1 * num_cols] = 0;
		}
	}
}

/**
 * Accumulate the product of table and x. Unlike in snova_avx2.c, there is no barrier against reordering: with the smaller
 * kernels below all accumulators fit in the 32 NEON registers, and the barrier only adds register copies.
 */
NEON_INLINE void mac(v256 *acc, uint8x16_t table, v256 x) {
	acc->lo = veorq_u8(acc->lo, vqtbl1q_u8(table, x.lo));
	acc->hi = veorq_u8(acc->hi, vqtbl1q_u8(table, x.hi));
}

/**
 * Multiply and accumulate for up to 6 row pairs and one vector of 32 bytes, using generated tables.
 *
 * Per row pair and element of vec this takes a tbl and an eor for each half of both rows, and both are executed by the two
 * SIMD pipelines of the Cortex-A76. With 6 row pairs, the 12 accumulators, 12 tables and both rows of vec fit in the 32
 * registers, and the extraction of the even and odd rows of vec is shared by 6 row pairs. Wider kernels, such as the
 * 5 x 2 vectors of snova_avx2.c, make GCC spill to the stack and add register copies.
 */
#define KERNEL_ROWS 6

NEON_INLINE void matmul_kernel(uint8_t *res, size_t res_s, const uint8_t *tab, size_t tab_s, const uint8_t *vec, size_t vec_s,
                               int num_k, int num_p, int add) {
	v256 acc[KERNEL_ROWS];

SNOVA_UNROLL(6)
	for (int p1 = 0; p1 < num_p; p1++) {
		acc[p1] = add ? LOAD256(res + p1 * res_s) : v_zero();
	}

	for (int k1 = 0; k1 < num_k; k1++) {
		const v256 v = LOAD256(vec);
		const v256 even = ROW_EVEN(v);
		const v256 odd = ROW_ODD(v);
SNOVA_UNROLL(6)
		for (int p1 = 0; p1 < num_p; p1++) {
			mac(&acc[p1], LOAD_TABLE(tab + 32 * p1), even);
		}
SNOVA_UNROLL(6)
		for (int p1 = 0; p1 < num_p; p1++) {
			mac(&acc[p1], LOAD_TABLE(tab + 32 * p1 + 16), odd);
		}
		tab += tab_s;
		vec += vec_s;
	}

SNOVA_UNROLL(6)
	for (int p1 = 0; p1 < num_p; p1++) {
		STORE256(res + p1 * res_s, acc[p1]);
	}
}

// Split the row pairs in blocks of equal size of at most KERNEL_ROWS, e.g. 8 = 4 + 4 instead of 6 + 2
NEON_INLINE void matmul_rows(uint8_t *res, size_t res_s, const uint8_t *tab, size_t tab_s, const uint8_t *vec, size_t vec_s,
                             int num_k, int num_p, int add) {
	const int num_blocks = (num_p + KERNEL_ROWS - 1) / KERNEL_ROWS;
	const int step = (num_p + num_blocks - 1) / num_blocks;
	int p1 = 0;
	for (; p1 + step <= num_p; p1 += step) {
		matmul_kernel(res + p1 * res_s, res_s, tab + 32 * p1, tab_s, vec, vec_s, num_k, step, add);
	}
	if (num_p % step) {
		matmul_kernel(res + p1 * res_s, res_s, tab + 32 * p1, tab_s, vec, vec_s, num_k, num_p % step, add);
	}
}

/**
 * Matrix multiplication of row pairs using generated tables
 *
 *     res[p] (+)= sum_k tab[k][p] * vec[k]
 *
 * for k < num_k and p < num_p. Vectors have num_cols columns, rounded up to a multiple of 32. All strides are in bytes.
 * All sizes must be compile time constants.
 */
NEON_INLINE void matmul(uint8_t *res, size_t res_s, const uint8_t *tab, size_t tab_s, const uint8_t *vec, size_t vec_s,
                        int num_k, int num_p, int num_cols, int add) {
	for (int c1 = 0; c1 < num_cols; c1 += 32) {
		matmul_rows(res + c1, res_s, tab, tab_s, vec + c1, vec_s, num_k, num_p, add);
	}
}

/**
 * Same for public multipliers. Here idx[k][p] is the offset in mult_tab and vec has one element per byte. At most PUB_ACC
 * accumulators of 32 bytes, such that the accumulators and the vectors fit in the registers without spills.
 */
#define PUB_ACC 8

NEON_INLINE void matmul_pub_kernel(uint8_t *res, size_t res_s, const uint16_t *idx, size_t idx_s, const uint8_t *vec,
                                   size_t vec_s, int num_k, int num_p, int num_vec) {
	v256 acc[PUB_ACC];

SNOVA_UNROLL(8)
	for (int i1 = 0; i1 < num_p * num_vec; i1++) {
		acc[i1] = v_zero();
	}
	for (int k1 = 0; k1 < num_k; k1++) {
SNOVA_UNROLL(8)
		for (int p1 = 0; p1 < num_p; p1++) {
			const uint8x16_t table = LOAD_TABLE(mult_tab + idx[k1 * idx_s + p1]);
SNOVA_UNROLL(8)
			for (int v1 = 0; v1 < num_vec; v1++) {
				mac(&acc[p1 * num_vec + v1], table, LOAD256(vec + k1 * vec_s + 32 * v1));
			}
		}
	}
SNOVA_UNROLL(8)
	for (int p1 = 0; p1 < num_p; p1++)
SNOVA_UNROLL(8)
		for (int v1 = 0; v1 < num_vec; v1++) {
			STORE256(res + p1 * res_s + 32 * v1, acc[p1 * num_vec + v1]);
		}
}

NEON_INLINE void matmul_pub_rows(uint8_t *res, size_t res_s, const uint16_t *idx, size_t idx_s, const uint8_t *vec,
                                 size_t vec_s, int num_k, int num_p, int num_vec) {
	const int step = PUB_ACC / num_vec;
	int p1 = 0;
	for (; p1 + step <= num_p; p1 += step) {
		matmul_pub_kernel(res + p1 * res_s, res_s, idx + p1, idx_s, vec, vec_s, num_k, step, num_vec);
	}
	if (num_p % step) {
		matmul_pub_kernel(res + p1 * res_s, res_s, idx + p1, idx_s, vec, vec_s, num_k, num_p % step, num_vec);
	}
}

NEON_INLINE void matmul_pub(uint8_t *res, size_t res_s, const uint16_t *idx, size_t idx_s, const uint8_t *vec, size_t vec_s,
                            int num_k, int num_p, int num_cols) {
	const int num_vec = (num_cols + 31) / 32;
	// Number of vectors per block, such that all of the registers are used
	const int step = num_p == 1 ? 8 : (num_vec == 4 ? 4 : 3);
	int c1 = 0;
	for (; c1 + step <= num_vec; c1 += step) {
		matmul_pub_rows(res + 32 * c1, res_s, idx, idx_s, vec + 32 * c1, vec_s, num_k, num_p, step);
	}
	if (num_vec % step) {
		matmul_pub_rows(res + 32 * c1, res_s, idx, idx_s, vec + 32 * c1, vec_s, num_k, num_p, num_vec % step);
	}
}

/**
 * Clear the stack that was used by a function that handles secrets. Clearing the variables is not sufficient, as the compiler
 * also stores copies of secrets in the stack frame, e.g. when it runs out of registers.
 *
 * The function must not be inlined and must be called from a small wrapper, such that the function that is defined here uses
 * the same part of the stack. Here size is the total size of all arrays of the function and of the functions it calls, and
 * STACK_MARGIN is for everything else. The vector registers are cleared first, as these may be saved to the stack too.
 * Do not align the array: GCC for AArch64 can then leave unused bytes above it, which are not cleared.
 * CLEAR_REGS clears the general purpose and SIMD registers that are not preserved by a function call when the function returns.
 * Requires GCC 11 or clang 15. CLEAR_VREGS clears all 32 NEON registers. The lower halves of v8 - v15 are preserved by
 * function calls, so these are restored to the values of the caller, which hold no secrets.
 */
#if defined(__has_attribute)
#if __has_attribute(zero_call_used_regs)
#define CLEAR_REGS __attribute__((zero_call_used_regs("all")))
#endif
#endif
#ifndef CLEAR_REGS
#define CLEAR_REGS
#endif

#if defined(__GNUC__)
#define CLEAR_V(n) __asm__ __volatile__("movi v" #n ".16b, #0" ::: "v" #n);
#define CLEAR_VREGS                                                         \
    CLEAR_V(0) CLEAR_V(1) CLEAR_V(2) CLEAR_V(3) CLEAR_V(4) CLEAR_V(5)       \
    CLEAR_V(6) CLEAR_V(7) CLEAR_V(8) CLEAR_V(9) CLEAR_V(10) CLEAR_V(11)     \
    CLEAR_V(12) CLEAR_V(13) CLEAR_V(14) CLEAR_V(15) CLEAR_V(16) CLEAR_V(17) \
    CLEAR_V(18) CLEAR_V(19) CLEAR_V(20) CLEAR_V(21) CLEAR_V(22) CLEAR_V(23) \
    CLEAR_V(24) CLEAR_V(25) CLEAR_V(26) CLEAR_V(27) CLEAR_V(28) CLEAR_V(29) \
    CLEAR_V(30) CLEAR_V(31)
#else
#define CLEAR_VREGS
#endif

#define STACK_MARGIN 8192
DEFINE_CLEAR_REGS(clear_regs)
#define NEON_NOINLINE static SNOVA_ATTR_NOINLINE
#define DEFINE_CLEAR_STACK(name, size)                                        \
    NEON_NOINLINE CLEAR_REGS NO_STACK_PROTECTOR void name(void)               \
    {                                                                         \
        uint8_t stack[CLEAR_STACK_SIZE((size) + STACK_MARGIN)];               \
        clear_regs();                                                         \
        CLEAR_VREGS                                                           \
        snova_secure_clear(stack, sizeof(stack));                             \
    }

// Keep the buffer x of the caller allocated until here. This prevents a tail call to the function that clears the stack: that
// call would reuse the frame of the caller and clear the part of the stack that holds x instead of the part below it.
#if defined(__GNUC__)
#define KEEP_FRAME(x) __asm__ __volatile__("" : : "r"(x) : "memory")
#else
// The volatile store after the call also prevents the tail call
#define KEEP_FRAME(x)                             \
    do {                                          \
        void *volatile keep_frame_ = (void *)(x); \
        (void)keep_frame_;                        \
    } while (0)
#endif

/**
 * Expanded keys. These are stored in expanded_SK and expanded_PK, which do not guarantee any alignment.
 */
#define BYTES_PK_ID BYTES_PK_HASH

typedef struct {
	uint8_t P11[VL_P * MVL_S]; // [row pair][mi][col]
	uint8_t F12[VL_P * MOL_S]; // [row pair][j1][mi][nj]
	uint8_t F21[VL_P * MOL_S]; // Transposed, [col pair][i1][mi][ni]
	uint8_t T12t[OL_Q * VL_S]; // Transposed, [col pair][row]
	uint8_t sk_seed[SEED_LENGTH_PRIVATE];
	uint8_t pk_id[BYTES_PK_ID]; // pk_hash or pk_seed
} neon_SK;

typedef struct {
	uint8_t P[NL_P * MNL_S]; // [row pair][mi][col]
	uint8_t pk_id[BYTES_PK_ID]; // pk_hash or pk_seed
} neon_PK;

_Static_assert(sizeof(neon_SK) <= sizeof(expanded_SK), "neon_SK size error");
_Static_assert(sizeof(neon_PK) <= sizeof(expanded_PK), "neon_PK size error");

/**
 * Conversion of the public XOF output to row pairs.
 *
 * The pack functions may write past the end of a row. As mi is increasing this is either overwritten or in the padding.
 */

// Offset of P11, P12 and P21, in cells
#define P11_CELL(mi) ((mi) * SNOVA_v * SNOVA_v)
#define P12_CELL(mi) (SNOVA_m1 * SNOVA_v * SNOVA_v + (mi) * SNOVA_v * SNOVA_o)
#define P21_CELL(mi) (SNOVA_m1 * SNOVA_v * SNOVA_n + (mi) * SNOVA_v * SNOVA_o)

// Vectors may be read past the end
#define PUB_PAD 96
#define PUB_BYTES (NUM_GEN_PUB_BYTES + PUB_PAD)

#if SNOVA_l == 4

// Cells are 8 bytes, [i1][j1 / 2]. These are converted to row pairs directly, without unpacking.
#define CELL_BYTES 8

// Two cells to the two row pairs, as 32-bit words [cell][pair]
NEON_INLINE uint8x16_t pack_cell_pair(uint8x16_t cells) {
	static const uint8_t even_idx[16] = {0, 0, 1, 1, 4, 4, 5, 5, 8, 8, 9, 9, 12, 12, 13, 13};
	static const uint8_t odd_idx[16] = {2, 2, 3, 3, 6, 6, 7, 7, 10, 10, 11, 11, 14, 14, 15, 15};
	const uint16x8_t x = AS_U16(vqtbl1q_u8(cells, vld1q_u8(even_idx)));
	const uint16x8_t y = AS_U16(vqtbl1q_u8(cells, vld1q_u8(odd_idx)));

	uint16x8_t res = vandq_u16(x, vdupq_n_u16(0x000f));
	res = vorrq_u16(res, vshlq_n_u16(vandq_u16(y, vdupq_n_u16(0x000f)), 4));
	res = vorrq_u16(res, vandq_u16(vshrq_n_u16(x, 4), vdupq_n_u16(0x0f00)));
	res = vorrq_u16(res, vandq_u16(y, vdupq_n_u16(0xf000)));
	return FROM_U16(res);
}

// Convert one row of cells to 2 row pairs
NEON_INLINE void pack_cell_row(uint8_t *dst, size_t dst_s, const uint8_t *src, int num_cells) {
	for (int nj = 0; nj < num_cells; nj += 4) {
		const uint32x4_t x = AS_U32(pack_cell_pair(LOAD128(src + nj * CELL_BYTES)));
		const uint32x4_t y = AS_U32(pack_cell_pair(LOAD128(src + nj * CELL_BYTES + 16)));
		STORE128(dst + nj * 4, FROM_U32(vuzp1q_u32(x, y)));
		STORE128(dst + dst_s + nj * 4, FROM_U32(vuzp2q_u32(x, y)));
	}
}

// Row pairs of a (rows x cols) matrix of cells
NEON_INLINE void pack_rows(uint8_t *dst, size_t dst_s, const uint8_t *pub, size_t cell, int rows, int cols) {
	for (int ni = 0; ni < rows; ni++) {
		pack_cell_row(dst + 2 * ni * dst_s, dst_s, pub + (cell + ni * cols) * CELL_BYTES, cols);
	}
}

// Inverse of pack_rows for P22, given the transpose. This has two consecutive columns in one byte.
static void compress_P22(uint8_t *pk, const uint8_t *P22t) {
	for (int mi = 0; mi < SNOVA_m1; mi++)
		for (int ni = 0; ni < SNOVA_o; ni++)
			for (int nj = 0; nj < SNOVA_o; nj++) {
				uint32_t x, y;
				memcpy(&x, P22t + 2 * nj * MOL_S + mi * OL + ni * 4, 4);
				memcpy(&y, P22t + (2 * nj + 1) * MOL_S + mi * OL + ni * 4, 4);
				vst1_u8(pk + ((mi * SNOVA_o + ni) * SNOVA_o + nj) * CELL_BYTES,
				        vzip1_u8(vreinterpret_u8_u32(vdup_n_u32(x)), vreinterpret_u8_u32(vdup_n_u32(y))));
			}
}

// Row pairs of P
static void pack_P(uint8_t *P, const uint8_t *pub, const uint8_t *P22) {
	for (int mi = 0; mi < SNOVA_m1; mi++) {
		for (int ni = 0; ni < SNOVA_v; ni++) {
			uint8_t *dst = P + 2 * ni * MNL_S + mi * NL;
			pack_cell_row(dst, MNL_S, pub + (P11_CELL(mi) + ni * SNOVA_v) * CELL_BYTES, SNOVA_v);
			pack_cell_row(dst + VL, MNL_S, pub + (P12_CELL(mi) + ni * SNOVA_o) * CELL_BYTES, SNOVA_o);
		}
		for (int ni = 0; ni < SNOVA_o; ni++) {
			uint8_t *dst = P + 2 * (SNOVA_v + ni) * MNL_S + mi * NL;
			pack_cell_row(dst, MNL_S, pub + (P21_CELL(mi) + ni * SNOVA_v) * CELL_BYTES, SNOVA_v);
			pack_cell_row(dst + VL, MNL_S, P22 + (mi * SNOVA_o + ni) * SNOVA_o * CELL_BYTES, SNOVA_o);
		}
	}
}

#else // SNOVA_l == 5

/**
 * Cells are 25 nibbles and may start halfway a byte. As l is odd, every two rows of cells give 5 row pairs. Each row of cells
 * contributes to 3 row pairs,
 *
 *     even row of cells: (0, 1), (2, 3), (4, -)
 *     odd row of cells:  (-, 0), (1, 2), (3, 4)
 *
 * All 15 bytes of a cell are obtained from a single load. Three consecutive cells use a different order for the row pairs,
 * such that these can be combined using masks. The result is rotated for the second and third row pair. In the upper half are
 * the next three cells.
 */
NEON_INLINE v256 pack_cells(const uint8_t *src, size_t cell, const pack_tab_t *tab) {
	const uint8_t *src0 = src + cell * SNOVA_l2 / 2;
	const uint8_t *src1 = src + (cell + 3) * SNOVA_l2 / 2;
	const v256 cells = v_make(LOAD128(src0), LOAD128(src1));

	// Get the bytes that contain the even and the odd row. The required nibbles are always different.
	v256 x = v_shuffle2(cells, LOAD256(tab->even));
	const v256 y = v_shuffle2(cells, LOAD256(tab->odd));
	x = v_xor(y, v_and(v_xor(x, y), LOAD256(tab->select)));

	// Swap nibbles if the even row is in the high nibble
	const v256 swap = v_and(x, LOAD256(tab->swap));
	x = v_xor(x, swap);
	return v_or(x, v_or(v_odd(swap), v_shl4(swap)));
}

// Select 5 bytes of each
NEON_INLINE uint8x16_t combine_cells(uint8x16_t x, uint8x16_t y, uint8x16_t z) {
	static const uint8_t mask_x[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	static const uint8_t mask_y[16] = {0, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0};
	static const uint8_t mask_z[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
	return vorrq_u8(vandq_u8(x, vld1q_u8(mask_x)), vorrq_u8(vandq_u8(y, vld1q_u8(mask_y)), vandq_u8(z, vld1q_u8(mask_z))));
}

NEON_INLINE v256 combine_cells2(v256 x, v256 y, v256 z) {
	return v_make(combine_cells(x.lo, y.lo, z.lo), combine_cells(x.hi, y.hi, z.hi));
}

// Get the 3 row pairs of 6 cells.
NEON_INLINE void pack_cells6(v256 *res, const uint8_t *src, size_t cell, int odd) {
	static const uint8_t rotate1[16] = {5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 0, 1, 2, 3, 4, 0xff};
	static const uint8_t rotate2[16] = {10, 11, 12, 13, 14, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0xff};
	const pack_tab_t *tab = pack_tab[odd][cell & 1];

	const v256 x = pack_cells(src, cell, &tab[0]);
	const v256 y = pack_cells(src, cell + 1, &tab[1]);
	const v256 z = pack_cells(src, cell + 2, &tab[2]);
	const uint8x16_t r1 = vld1q_u8(rotate1);
	const uint8x16_t r2 = vld1q_u8(rotate2);
	res[0] = combine_cells2(x, y, z);
	// Rotate the bytes of each half: the combined cells are the table, the rotation is the index
	res[1] = v_shuffle2(combine_cells2(z, x, y), v_make(r1, r1));
	res[2] = v_shuffle2(combine_cells2(y, z, x), v_make(r2, r2));
}

/**
 * Convert two rows of cells to 5 row pairs, or a single row to 3 row pairs if src1 is NULL. Up to 26 bytes past the end of the
 * row are written.
 */
NEON_INLINE void pack_cell_rows(uint8_t *dst, size_t dst_s, const uint8_t *src0, size_t cell0, const uint8_t *src1,
                                size_t cell1, int num_cells) {
	for (int nj = 0; nj < num_cells; nj += 6) {
		const int num_p = src1 ? 5 : 3;
		v256 res[5];

		pack_cells6(res, src0, cell0 + nj, 0);
		if (src1) {
			const v256 last = res[2];
			pack_cells6(&res[2], src1, cell1 + nj, 1);
			res[2] = v_or(res[2], last);
		}
		for (int p1 = 0; p1 < num_p; p1++) {
			STORE128(dst + p1 * dst_s + nj * SNOVA_l, res[p1].lo);
			STORE128(dst + p1 * dst_s + (nj + 3) * SNOVA_l, res[p1].hi);
		}
	}
}

// Row pairs of a (rows x cols) matrix of cells
NEON_INLINE void pack_rows(uint8_t *dst, size_t dst_s, const uint8_t *pub, size_t cell, int rows, int cols) {
	for (int ni = 0; ni < rows; ni += 2) {
		pack_cell_rows(dst + (ni / 2) * SNOVA_l * dst_s, dst_s, pub, cell + ni * cols, ni + 1 < rows ? pub : NULL,
		               cell + (ni + 1) * cols, cols);
	}
}

// Inverse of pack_rows for P22, given the transpose
static void compress_P22(uint8_t *pk, const uint8_t *P22t) {
	uint8_t P22_gf[SNOVA_m1 * SNOVA_o * SNOVA_o * SNOVA_l2];

	for (int mi = 0; mi < SNOVA_m1; mi++)
		for (int ni = 0; ni < SNOVA_o; ni++)
			for (int nj = 0; nj < SNOVA_o; nj++)
				for (int i1 = 0; i1 < SNOVA_l; i1++)
					for (int j1 = 0; j1 < SNOVA_l; j1++) {
						const int col = nj * SNOVA_l + j1;
						P22_gf[((mi * SNOVA_o + ni) * SNOVA_o + nj) * SNOVA_l2 + i1 * SNOVA_l + j1] =
						    (P22t[(col / 2) * MOL_S + mi * OL + ni * SNOVA_l + i1] >> (4 * (col & 1))) & 0xf;
					}
	compress_gf(pk, P22_gf, NUMGF_PK);
}

// Row pairs of P. A row pair may contain rows of different cells.
static void pack_P(uint8_t *P, const uint8_t *pub, const uint8_t *P22) {
	for (int mi = 0; mi < SNOVA_m1; mi++)
		for (int ni = 0; ni < SNOVA_n; ni += 2) {
			uint8_t *dst = P + (ni / 2) * SNOVA_l * MNL_S + mi * NL;
			const uint8_t *src[2] = {NULL, NULL};
			size_t cell_v[2] = {0};
			size_t cell_o[2] = {0};

			for (int i1 = 0; i1 < 2 && ni + i1 < SNOVA_n; i1++) {
				const int nk = ni + i1 - SNOVA_v;
				if (nk < 0) {
					src[i1] = pub;
					cell_v[i1] = P11_CELL(mi) + (ni + i1) * SNOVA_v;
					cell_o[i1] = P12_CELL(mi) + (ni + i1) * SNOVA_o;
				} else {
					src[i1] = P22;
					cell_v[i1] = P21_CELL(mi) + nk * SNOVA_v;
					cell_o[i1] = (mi * SNOVA_o + nk) * SNOVA_o;
				}
			}
			pack_cell_rows(dst, MNL_S, pub, cell_v[0], src[1] ? pub : NULL, cell_v[1], SNOVA_v);
			pack_cell_rows(dst + VL, MNL_S, src[0], cell_o[0], src[1], cell_o[1], SNOVA_o);
		}
}

#endif

/**
 * Expand T12 to row pairs. Shared by genkey and sk_expand
 */
#define T12_S ROUND_UP(OL + 8, 32)
static void expand_T12_pairs(uint8_t *T12, const uint8_t *seed) {
	uint8_t sk_data[(SNOVA_o * SNOVA_v * SNOVA_l + 1) / 2];
	// Padded such that the coefficients of the last row of cells can be loaded as a full vector
	alignas(32) uint8_t T12coef[ROUND_UP(SNOVA_o * SNOVA_v * SNOVA_l, 32) + 32] = {0};
	alignas(32) uint8_t T12_tab[16 * 32];
	alignas(32) uint8_t T12_gf[2 * VL_P * T12_S] = {0};
	alignas(32) uint8_t cell[32];

	shake256(sk_data, sizeof(sk_data), seed, SEED_LENGTH_PRIVATE);
	convert_bytes_to_GF(T12coef, sk_data, SNOVA_o * SNOVA_v * SNOVA_l);

	for (int ni = 0; ni < SNOVA_v; ni++) {
		// The tables of a row of cells. A single table for all of T12 makes GCC 13 fail with an internal compiler error.
		gen_tables(T12_tab, LOAD256(T12coef + ni * OL));
		for (int nj = 0; nj < SNOVA_o; nj++) {
			v256 sum = v_zero();
			for (int k1 = 0; k1 < SNOVA_l; k1++) {
				const uint8x16_t table = LOAD_TABLE(&T12_tab[16 * (nj * SNOVA_l + k1)]);
				sum = v_xor(sum, v_shuffle(table, LOAD256(S_cell[k1])));
			}
			STORE256(cell, sum);
			for (int i1 = 0; i1 < SNOVA_l; i1++) {
				store64(&T12_gf[(ni * SNOVA_l + i1) * T12_S + nj * SNOVA_l],
				        load64(cell + i1 * SNOVA_l) & ((1ull << (8 * SNOVA_l)) - 1));
			}
		}
	}

	// All elements are below 16, so the even and odd rows can be combined with a shift per byte
	for (int i1 = 0; i1 < VL_P; i1++)
		for (int j1 = 0; j1 < OL_S; j1 += 32) {
			const v256 even = LOAD256(&T12_gf[2 * i1 * T12_S + j1]);
			const v256 odd = LOAD256(&T12_gf[(2 * i1 + 1) * T12_S + j1]);
			STORE256(&T12[i1 * OL_S + j1], v_or(even, v_shl4(odd)));
		}
}

/**
 * Large buffers that only contain public data. These are allocated by the caller of the function that handles secrets, such
 * that they are outside the part of the stack that is cleared.
 */
typedef struct {
	alignas(32) uint8_t pub[PUB_BYTES];
	alignas(32) uint8_t P11[VL_Q * MVL_S]; // P11 or its transpose
	alignas(32) uint8_t P12[VL_P * MOL_S];
} public_buf_t;

/**
 * Optimized version of genkey.
 *
 * Calculates F21 = T12^t * P11 + P21 and P22^t = T12^t * F21^t + (T12^t * P12)^t.
 */
NEON_NOINLINE int neon_genkeys(uint8_t *pk, uint8_t *sk, const uint8_t *seed, public_buf_t *pb) {
	alignas(32) uint8_t T12[VL_P * OL_S];
	alignas(32) uint8_t T12_tab[TAB_SIZE(VL_P, OL)];

	expand_T12_pairs(T12, seed + SEED_LENGTH_PUBLIC);
	gen_tables_transposed(T12_tab, T12, OL_S, VL_P, OL);

	/**
	 * Gen Public matrix but not ABQ
	 */
	uint8_t *pub = pb->pub;
	uint8_t *P11 = pb->P11;
	uint8_t *P12 = pb->P12;
	alignas(32) uint8_t F21[OL_P * MVL_S];

	snova_pk_expand(pub, NUM_GEN_PUB_BYTES, seed, SEED_LENGTH_PUBLIC);
	for (int mi = 0; mi < SNOVA_m1; mi++) {
		pack_rows(P11 + mi * VL, MVL_S, pub, P11_CELL(mi), SNOVA_v, SNOVA_v);
		pack_rows(P12 + mi * OL, MOL_S, pub, P12_CELL(mi), SNOVA_v, SNOVA_o);
		pack_rows(F21 + mi * VL, MVL_S, pub, P21_CELL(mi), SNOVA_o, SNOVA_v);
	}

	/**
	 * Calculate F21 and P22
	 */
	alignas(32) uint8_t F21t[VL_Q * MOL_S];
	alignas(32) uint8_t T12_P12[OL_P * MOL_S];
	alignas(32) uint8_t P22t[OL_Q * MOL_S];

	matmul(F21, MVL_S, T12_tab, TAB_BYTES(OL), P11, MVL_S, VL_P, OL_P, SNOVA_m1 * VL, 1);
	matmul(T12_P12, MOL_S, T12_tab, TAB_BYTES(OL), P12, MOL_S, VL_P, OL_P, SNOVA_m1 * OL, 0);
	clear_odd_column(F21, MVL_S, OL_P, VL);
	for (int mi = 0; mi < SNOVA_m1; mi++) {
		transpose_pairs(F21t + mi * OL, MOL_S, F21 + mi * VL, MVL_S, OL_P, VL_P);
		transpose_pairs(P22t + mi * OL, MOL_S, T12_P12 + mi * OL, MOL_S, OL_P, OL_P);
	}
	matmul(P22t, MOL_S, T12_tab, TAB_BYTES(OL), F21t, MOL_S, VL_P, OL_P, SNOVA_m1 * OL, 1);

	/**
	 * Output public and secret keys
	 */
	memcpy(pk, seed, SEED_LENGTH_PUBLIC);
	compress_P22(pk + SEED_LENGTH_PUBLIC, P22t);
	memcpy(sk, seed, SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE);

	shake256(sk + SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE, BYTES_PK_HASH, pk, BYTES_PK);

	return 0;
}

#define STACK_EXPAND_T12 (2 * ROUND_UP(SNOVA_o * SNOVA_v * SNOVA_l, 32) + 32 + 16 * 32 + 32 + 2 * VL_P * T12_S)
#define STACK_PACK (8 * (SNOVA_n * SNOVA_l2 + 160))
#define STACK_GENKEYS                                                                                             \
    (STACK_EXPAND_T12 + STACK_PACK + VL_P * OL_S + TAB_SIZE(VL_P, OL) + OL_P * MVL_S + VL_Q * MOL_S + OL_P * MOL_S + \
     OL_Q * MOL_S + NUMGF_PK)

DEFINE_CLEAR_STACK(clear_stack_genkeys, STACK_GENKEYS)

int SNOVA_NAMESPACE(genkeys)(uint8_t *pk, uint8_t *sk, const uint8_t *seed) {
	public_buf_t pb;
	int res = neon_genkeys(pk, sk, seed, &pb);
	clear_stack_genkeys();
	KEEP_FRAME(&pb);
	return res;
}

/**
 * Change the order of the columns from [mi][ni][i1] to [i1][mi][ni]. Blocks are handled in reverse order, such that the excess
 * written past the end of [mi][ni] is overwritten. May read up to 160 bytes past the end of src.
 */
#define REORDER_PAD 160

static void reorder_columns(uint8_t *dst, const uint8_t *src) {
	for (int row = 0; row < VL_P; row++, src += MOL_S, dst += MOL_S) {
#if SNOVA_l == 4
		// Transpose 4 x 4 bytes in each half, then interleave the words of both halves
		static const uint8_t shuffle[16] = {0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15};
		const uint8x16_t idx = vld1q_u8(shuffle);
		for (int b1 = (SNOVA_m1 * SNOVA_o - 1) / 8 * 8; b1 >= 0; b1 -= 8) {
			const uint32x4_t x = AS_U32(vqtbl1q_u8(LOAD128(src + 4 * b1), idx));
			const uint32x4_t y = AS_U32(vqtbl1q_u8(LOAD128(src + 4 * b1 + 16), idx));
			const uint8x16_t low = FROM_U32(vzip1q_u32(x, y));
			const uint8x16_t high = FROM_U32(vzip2q_u32(x, y));
			vst1_u8(dst + b1, vget_low_u8(low));
			vst1_u8(dst + SNOVA_m1 * SNOVA_o + b1, vget_high_u8(low));
			vst1_u8(dst + 2 * SNOVA_m1 * SNOVA_o + b1, vget_low_u8(high));
			vst1_u8(dst + 3 * SNOVA_m1 * SNOVA_o + b1, vget_high_u8(high));
		}
#else // SNOVA_l == 5
		// Column i1 of vector k1 is at the positions (i1 - k1) % 5 modulo 5. These are different for all k1.
		static const uint8_t masks[5][16] = {
			{0xff, 0, 0, 0, 0, 0xff, 0, 0, 0, 0, 0xff, 0, 0, 0, 0, 0xff},
			{0, 0xff, 0, 0, 0, 0, 0xff, 0, 0, 0, 0, 0xff, 0, 0, 0, 0},
			{0, 0, 0xff, 0, 0, 0, 0, 0xff, 0, 0, 0, 0, 0xff, 0, 0, 0},
			{0, 0, 0, 0xff, 0, 0, 0, 0, 0xff, 0, 0, 0, 0, 0xff, 0, 0},
			{0, 0, 0, 0, 0xff, 0, 0, 0, 0, 0xff, 0, 0, 0, 0, 0xff, 0},
		};
		// Position of element j1 is 5 * j1 + i1 (mod 16)
		static const uint8_t shuffle[16] = {0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11};

		for (int b1 = (SNOVA_m1 * SNOVA_o - 1) / 32 * 32; b1 >= 0; b1 -= 32) {
			v256 x[5];
			for (int k1 = 0; k1 < 5; k1++) {
				const uint8_t *src_k = src + 5 * b1 + 16 * k1;
				x[k1] = v_make(LOAD128(src_k), LOAD128(src_k + 80));
			}
			for (int i1 = 0; i1 < 5; i1++) {
				v256 y = v_zero();
				for (int k1 = 0; k1 < 5; k1++) {
					const uint8x16_t m = vld1q_u8(masks[(i1 + 5 - k1) % 5]);
					y = v_or(y, v_make(vandq_u8(x[k1].lo, m), vandq_u8(x[k1].hi, m)));
				}
				const uint8x16_t idx = vandq_u8(vaddq_u8(vld1q_u8(shuffle), vdupq_n_u8((uint8_t)i1)), vdupq_n_u8(0xf));
				STORE256(dst + i1 * SNOVA_m1 * SNOVA_o + b1, v_shuffle2(y, v_make(idx, idx)));
			}
		}
#endif
	}
}

/**
 * SK expansion. Calculates F12 = P11 * T12 + P12 and the transpose of F21 = T12^t * P11 + P21.
 */
NEON_NOINLINE int neon_sk_expand(expanded_SK *skx_out, const uint8_t *sk, public_buf_t *pb) {
	neon_SK *skx = (neon_SK *)skx_out;

	memcpy(skx->sk_seed, sk + SEED_LENGTH_PUBLIC, SEED_LENGTH_PRIVATE);
	memcpy(skx->pk_id, sk + SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE, BYTES_PK_HASH);

	alignas(32) uint8_t T12[VL_P * OL_S];
	alignas(32) uint8_t T12_tab[TAB_SIZE(VL_P, OL)];

	expand_T12_pairs(T12, skx->sk_seed);
	gen_tables_transposed(T12_tab, T12, OL_S, VL_P, OL);
	transpose_pairs(skx->T12t, VL_S, T12, OL_S, VL_P, OL_P);

	uint8_t *pub = pb->pub;
	uint8_t *P11t = pb->P11;
	uint8_t *P12 = pb->P12;
	alignas(32) uint8_t F21[OL_P * MVL_S];
	alignas(32) uint8_t F12t[OL_P * MVL_S];
	alignas(32) uint8_t temp[VL_Q * MOL_S + REORDER_PAD];

	snova_pk_expand(pub, NUM_GEN_PUB_BYTES, sk, SEED_LENGTH_PUBLIC);
	for (int mi = 0; mi < SNOVA_m1; mi++) {
		pack_rows(skx->P11 + mi * VL, MVL_S, pub, P11_CELL(mi), SNOVA_v, SNOVA_v);
		pack_rows(P12 + mi * OL, MOL_S, pub, P12_CELL(mi), SNOVA_v, SNOVA_o);
		pack_rows(F21 + mi * VL, MVL_S, pub, P21_CELL(mi), SNOVA_o, SNOVA_v);
	}
	clear_odd_column(skx->P11, MVL_S, VL_P, VL);
	for (int mi = 0; mi < SNOVA_m1; mi++) {
		transpose_pairs(P11t + mi * VL, MVL_S, skx->P11 + mi * VL, MVL_S, VL_P, VL_P);
	}

	/**
	 * Calculate F12, F21
	 */
	matmul(F21, MVL_S, T12_tab, TAB_BYTES(OL), skx->P11, MVL_S, VL_P, OL_P, SNOVA_m1 * VL, 1);
	matmul(F12t, MVL_S, T12_tab, TAB_BYTES(OL), P11t, MVL_S, VL_P, OL_P, SNOVA_m1 * VL, 0);

	for (int mi = 0; mi < SNOVA_m1; mi++) {
		transpose_pairs(temp + mi * OL, MOL_S, F21 + mi * VL, MVL_S, OL_P, VL_P);
	}
	reorder_columns(skx->F21, temp);

	for (int mi = 0; mi < SNOVA_m1; mi++) {
		transpose_pairs(temp + mi * OL, MOL_S, F12t + mi * VL, MVL_S, OL_P, VL_P);
	}
	for (int i1 = 0; i1 < VL_P; i1++)
		for (int j1 = 0; j1 < SNOVA_m1 * OL; j1++) {
			temp[i1 * MOL_S + j1] ^= P12[i1 * MOL_S + j1];
		}
	reorder_columns(skx->F12, temp);

	return 0;
}

#define STACK_SK_EXPAND                                                                                               \
    (STACK_EXPAND_T12 + STACK_PACK + VL_P * OL_S + TAB_SIZE(VL_P, OL) + 2 * OL_P * MVL_S + VL_Q * MOL_S + REORDER_PAD)

DEFINE_CLEAR_STACK(clear_stack_sk_expand, STACK_SK_EXPAND)

int SNOVA_NAMESPACE(sk_expand)(expanded_SK *skx_out, const uint8_t *sk) {
	public_buf_t pb;
	int res = neon_sk_expand(skx_out, sk, &pb);
	clear_stack_sk_expand();
	KEEP_FRAME(&pb);
	return res;
}

/**
 * Whip the (vinegar part of the) signature and generate the tables for the transpose
 */
NEON_INLINE void whip_signature(uint8_t *whipped_sig, uint8_t *whipped_tab, const uint8_t *signature_in_GF, int num_cells) {
	const uint8x16_t mask_r = FROM_U64(vdupq_n_u64(0x0f0f0f0f0f0f0f0full >> (8 * (8 - SNOVA_r))));

	for (int ni = 0; ni < num_cells; ni++) {
		const int odd = (ni * SNOVA_l) & 1;
		const int num_p = (SNOVA_l + odd + 1) / 2;
		uint8_t *dst = whipped_sig + (ni * SNOVA_l / 2) * LR_S;

		for (int ab = 0; ab < SNOVA_l; ab += 2) {
			v256 sum[WHIP_P];
			for (int p1 = 0; p1 < num_p; p1++) {
				sum[p1] = v_zero();
			}
			for (int k1 = 0; k1 < SNOVA_l; k1++) {
				const uint8x16_t row = vandq_u8(LOAD128(signature_in_GF + (ni * SNOVA_l + k1) * SNOVA_r), mask_r);
				for (int p1 = 0; p1 < num_p; p1++) {
					sum[p1] = v_xor(sum[p1], v_shuffle2(LOAD256(S_whip[odd][ab / 2][k1][p1]), v_make(row, row)));
				}
			}
			for (int p1 = 0; p1 < num_p; p1++) {
				uint8_t *dst_p = dst + p1 * LR_S + ab * SNOVA_r;
				uint8x8_t low = vget_low_u8(sum[p1].lo);
				uint8x8_t high = vget_low_u8(sum[p1].hi);
				if (odd && p1 == 0) {
					// The even row of this pair is the last row of the previous cell
					low = veor_u8(low, vld1_u8(dst_p));
					high = veor_u8(high, vld1_u8(dst_p + SNOVA_r));
				}
				vst1_u8(dst_p, low);
				if (ab + 1 < SNOVA_l) {
					vst1_u8(dst_p + SNOVA_r, high);
				}
			}
		}
	}

	gen_tables_transposed(whipped_tab, whipped_sig, LR_S, (num_cells * SNOVA_l + 1) / 2, SNOVA_lr);
}

/**
 * Evaluate the whipped central map, the transpose of W^t * P * W.
 *
 * Used by sign for P11 and by verify for P. P is (num_rows x num_rows) with row stride P_s. The result has format
 * [mi][a1][b1][j1][i1] with one element per byte.
 */
#define SUM_S (SNOVA_l2 * R2_S)
#define SUM_BYTES (SNOVA_m1 * SUM_S + 32)

NEON_INLINE void eval_central_map(uint8_t *sum_t1, uint8_t *sum_t0, uint8_t *sum_t0t, const uint8_t *P, size_t P_s,
                                  const uint8_t *whipped_tab, int num_rows) {
	const int num_p = (num_rows + 1) / 2;
	alignas(32) uint8_t sum[LR_P * MLR_S];

	// Left, all mi simultaneously
	matmul(sum_t0, P_s, whipped_tab, TAB_BYTES(SNOVA_lr), P, P_s, num_p, LR_P, SNOVA_m1 * num_rows, 0);

	// Right
	clear_odd_column(sum_t0, P_s, LR_P, num_rows);
	for (int mi = 0; mi < SNOVA_m1; mi++) {
		transpose_pairs(sum_t0t + mi * SNOVA_lr, MLR_S, sum_t0 + mi * num_rows, P_s, LR_P, num_p);
	}
	matmul(sum, MLR_S, whipped_tab, TAB_BYTES(SNOVA_lr), sum_t0t, MLR_S, num_p, LR_P, SNOVA_m1 * SNOVA_lr, 0);

	for (int mi = 0; mi < SNOVA_m1; mi++)
		for (int a1 = 0; a1 < SNOVA_l; a1++)
			for (int b1 = 0; b1 < SNOVA_l; b1++)
				for (int j1 = 0; j1 < SNOVA_r; j1++) {
					const int row = b1 * SNOVA_r + j1;
					uint64_t val = load64(&sum[(row / 2) * MLR_S + mi * SNOVA_lr + a1 * SNOVA_r]) >> (4 * (row & 1));
					store64(&sum_t1[mi * SUM_S + (a1 * SNOVA_l + b1) * R2_S + j1 * SNOVA_r], val & 0x0f0f0f0f0f0f0f0full);
				}
}

/**
 * The central map for sign. The large stages of sign are separate functions, such that these use the same part of the stack.
 */
#define STACK_CENTRAL (LR_P * MVL_S + VL_Q * MLR_S + LR_P * MLR_S)

NEON_NOINLINE void eval_central_map_sign(uint8_t *sum_t1, const uint8_t *P11, const uint8_t *whipped_tab) {
	alignas(32) uint8_t sum_t0[LR_P * MVL_S];
	alignas(32) uint8_t sum_t0t[VL_Q * MLR_S];

	eval_central_map(sum_t1, sum_t0, sum_t0t, P11, MVL_S, whipped_tab, VL);
}

// Split the result for a pair of lanes
NEON_INLINE void split_lanes(uint8_t *lanes, size_t lane_s, const uint8_t *src, int num_bytes) {
	for (int i1 = 0; i1 < num_bytes; i1 += 32) {
		const v256 x = LOAD256(src + i1);
		STORE256(lanes + i1, ROW_EVEN(x));
		STORE256(lanes + lane_s + i1, ROW_ODD(x));
	}
}

// Tables for two lanes
NEON_INLINE v256 load_table2(uint16_t idx0, uint16_t idx1) {
	return v_make(LOAD_TABLE(mult_tab + idx0), LOAD_TABLE(mult_tab + idx1));
}

/**
 * Apply A, B, q1 and q2, aka E matrix
 */
NEON_NOINLINE void apply_ABQ(uint8_t *res, const uint8_t *sum_t1, const abq_tab_t *abq) {
	alignas(32) uint8_t lanes[MI_LANES][R2_S + 32];
	alignas(32) uint8_t pair[R2_S];
	// [mi][row pair][columns 0, 2, 4, -, 1, 3, 5, -]
	alignas(32) uint8_t sum[SNOVA_o + 1][R_P][16] = {0};
	// Shift the odd words by 4 to get the odd row
	const int32x4_t shift_odd = {0, -4, 0, -4};

	for (int mi_prime = 0; mi_prime < SNOVA_m1; mi_prime++) {
		const int num_pairs = abq->num_pairs[mi_prime];

		// Apply q1 and q2
		for (int i1 = 0; i1 < num_pairs; i1++) {
			matmul_pub(pair, R2_S, abq->qq[mi_prime][i1], 1, &sum_t1[mi_prime * SUM_S], R2_S, SNOVA_l2, 1, SNOVA_r2);
			split_lanes(lanes[2 * i1], R2_S + 32, pair, R2_S);
		}

		// Apply B and A for two lanes simultaneously, one in each half
		for (int i1 = 0; i1 < num_pairs; i1++) {
			const int lane0 = abq->lane[mi_prime][2 * i1];
			const int lane1 = abq->lane[mi_prime][2 * i1 + 1];
			const uint16_t *B0 = abq->B[lane0];
			const uint16_t *B1 = abq->B[lane1];
			const uint16_t *A0 = abq->A[lane0];
			const uint16_t *A1 = abq->A[lane1];

			// Column pairs of sum * B, [j1 / 2][i1]
			v256 col[4] = {v_zero(), v_zero(), v_zero(), v_zero()};
SNOVA_UNROLL(8)
			for (int k1 = 0; k1 < SNOVA_r; k1++) {
				const v256 x = v_make(LOAD128(lanes[2 * i1] + k1 * SNOVA_r), LOAD128(lanes[2 * i1 + 1] + k1 * SNOVA_r));
SNOVA_UNROLL(4)
				for (int j1 = 0; j1 < L_P; j1++) {
					const v256 table = load_table2(B0[k1 * L_P + j1], B1[k1 * L_P + j1]);
					col[j1] = v_xor(col[j1], v_shuffle2(table, x));
				}
			}

			// Transpose
			uint32x4_t rows_lo[2], rows_hi[2];
			{
				const uint16x8_t xl = AS_U16(vzip1q_u8(col[0].lo, col[1].lo));
				const uint16x8_t yl = AS_U16(vzip1q_u8(col[2].lo, col[3].lo));
				const uint16x8_t xh = AS_U16(vzip1q_u8(col[0].hi, col[1].hi));
				const uint16x8_t yh = AS_U16(vzip1q_u8(col[2].hi, col[3].hi));
				rows_lo[0] = vreinterpretq_u32_u16(vzip1q_u16(xl, yl));
				rows_lo[1] = vreinterpretq_u32_u16(vzip2q_u16(xl, yl));
				rows_hi[0] = vreinterpretq_u32_u16(vzip1q_u16(xh, yh));
				rows_hi[1] = vreinterpretq_u32_u16(vzip2q_u16(xh, yh));
			}

			v256 acc[R_P];
SNOVA_UNROLL(4)
			for (int j1 = 0; j1 < R_P; j1++) {
				acc[j1] = v_zero();
			}

#define APPLY_A(k1)                                                                                         \
    if (k1 < SNOVA_r)                                                                                       \
    {                                                                                                       \
        const v256 x = ROW_EVEN(v_make(FROM_U32(vshlq_u32(vdupq_laneq_u32(rows_lo[k1 / 4], k1 % 4), shift_odd)), \
                                       FROM_U32(vshlq_u32(vdupq_laneq_u32(rows_hi[k1 / 4], k1 % 4), shift_odd)))); \
        SNOVA_UNROLL(4) for (int j1 = 0; j1 < R_P; j1++)                                                    \
        {                                                                                                   \
            const v256 table = load_table2(A0[(k1 % SNOVA_r) * R_P + j1], A1[(k1 % SNOVA_r) * R_P + j1]);   \
            acc[j1] = v_xor(acc[j1], v_shuffle2(table, x));                                                 \
        }                                                                                                   \
    }
			APPLY_A(0)
			APPLY_A(1)
			APPLY_A(2)
			APPLY_A(3)
			APPLY_A(4)
			APPLY_A(5)
			APPLY_A(6)
			APPLY_A(7)
#undef APPLY_A

			// Sum over alpha
			uint8_t *sum0 = sum[lane0 / SNOVA_alpha][0];
			uint8_t *sum1 = sum[lane1 / SNOVA_alpha][0];
			for (int j1 = 0; j1 < R_P; j1++) {
				STORE128(sum0 + 16 * j1, veorq_u8(LOAD128(sum0 + 16 * j1), acc[j1].lo));
				STORE128(sum1 + 16 * j1, veorq_u8(LOAD128(sum1 + 16 * j1), acc[j1].hi));
			}
		}
	}

	for (int mi = 0; mi < SNOVA_o; mi++)
		for (int i1 = 0; i1 < SNOVA_r; i1++)
			for (int j1 = 0; j1 < SNOVA_l; j1++) {
				res[mi * SNOVA_lr + i1 * SNOVA_l + j1] = (sum[mi][i1 / 2][4 * (j1 & 1) + j1 / 2] >> (4 * (i1 & 1))) & 0xf;
			}
}

/**
 * The Gauss matrix is stored as row pairs. Its size is rounded up to an even number. The last column is the right hand side,
 * the column before that is not used. Columns are aligned to the right, such that the number of vectors to process decreases
 * as soon as possible. A column pair is always in a single vector.
 *
 * The columns have order [tj2][tj1][idx], this is restored in back_substitution.
 */
#define GAUSS_N ROUND_UP(OLR, 2)
#define GAUSS_P (GAUSS_N / 2)
#define GAUSS_S ROUND_UP(GAUSS_N + 2, 32)
#define GAUSS_PAD (GAUSS_S - GAUSS_N - 2)
#define GAUSS_B ((GAUSS_P + 15) / 16)

/**
 * Whip F12 or F21, multiply by the powers of S and convert to one element per byte.
 *
 * The result is [mi][c][b1][k1][i1][idx]. For F12 the order of c and b1 is reversed.
 */
#define WF_VEC_S ROUND_UP(OLR + 8, 32)
#define WF_S (SNOVA_l2 * WF_VEC_S)
#define WF_BYTES (SNOVA_m1 * WF_S + 32)

NEON_INLINE void whip_F(uint8_t *whipped_F, const uint8_t *F, const uint8_t *whipped_tab, int c_first) {
	alignas(32) uint8_t pairs[LR_P * MOL_S];
	alignas(32) uint8_t rows[SNOVA_lr + 1][MOL_S];
	alignas(32) uint8_t row_S[L2_P * MO_S];
	alignas(32) uint8_t elements_S[2 * L2_P + 1][MO_S];

	matmul(pairs, MOL_S, whipped_tab, TAB_BYTES(SNOVA_lr), F, MOL_S, VL_P, LR_P, SNOVA_m1 * OL, 0);

	for (int i1 = 0; i1 < LR_P; i1++)
		for (int j1 = 0; j1 < MOL_S; j1 += 32) {
			const v256 x = LOAD256(&pairs[i1 * MOL_S + j1]);
			STORE256(rows[2 * i1] + j1, ROW_EVEN(x));
			STORE256(rows[2 * i1 + 1] + j1, ROW_ODD(x));
		}

	for (int b1 = 0; b1 < SNOVA_l; b1++)
		for (int k1 = 0; k1 < SNOVA_r; k1++) {
			matmul_pub(row_S, MO_S, S_pair[0], L2_P, rows[b1 * SNOVA_r + k1], SNOVA_m1 * SNOVA_o, SNOVA_l, L2_P,
			           SNOVA_m1 * SNOVA_o);

			for (int i1 = 0; i1 < L2_P; i1++)
				for (int j1 = 0; j1 < MO_S; j1 += 32) {
					const v256 x = LOAD256(&row_S[i1 * MO_S + j1]);
					STORE256(elements_S[2 * i1] + j1, ROW_EVEN(x));
					STORE256(elements_S[2 * i1 + 1] + j1, ROW_ODD(x));
				}

			// Every store overwrites the excess of the previous one.
			for (int c1 = 0; c1 < SNOVA_l; c1++)
				for (int i1 = 0; i1 < SNOVA_l; i1++) {
					const uint8_t *src = elements_S[c1 * SNOVA_l + i1];
					uint8_t *dst = whipped_F + (c_first ? c1 * SNOVA_l + b1 : b1 * SNOVA_l + c1) * WF_VEC_S +
					               (k1 * SNOVA_l + i1) * SNOVA_o;
					for (int mi = 0; mi < SNOVA_m1; mi++)
						for (int j1 = 0; j1 < SNOVA_o; j1 += 8) {
							store64(dst + mi * WF_S + j1, load64(src + mi * SNOVA_o + j1));
						}
				}
		}
}

/**
 * For every lane, calculate the sum over the whipped matrices and multiply by a pair of columns of B or rows of A.
 * The result is [lane][j1][i1][idx], one element per byte, for j1 < num_j.
 */
#define COEF_S(num_j) ROUND_UP((num_j) * OL + OL_S - OL, 32)
#define COEF_MAX_S (COEF_S(SNOVA_l) > COEF_S(SNOVA_r) ? COEF_S(SNOVA_l) : COEF_S(SNOVA_r))

NEON_INLINE void apply_lanes(uint8_t *coef, const uint8_t *whipped_F, const abq_tab_t *abq, const uint16_t *tab, int num_j) {
	const int num_p = (num_j + 1) / 2;
	alignas(32) uint8_t lanes[MI_LANES][OLR_S + 32];
	alignas(32) uint8_t pair[OLR_S];
	alignas(32) uint8_t prod[4 * OL_S];

	for (int mi_prime = 0; mi_prime < SNOVA_m1; mi_prime++) {
		const int num_pairs = abq->num_pairs[mi_prime];

		for (int i1 = 0; i1 < num_pairs; i1++) {
			matmul_pub(pair, OLR_S, abq->qq[mi_prime][i1], 1, whipped_F + mi_prime * WF_S, WF_VEC_S, SNOVA_l2, 1, OLR);
			split_lanes(lanes[2 * i1], OLR_S + 32, pair, OLR_S);
		}

		for (int i1 = 0; i1 < 2 * num_pairs; i1++) {
			const int lane = abq->lane[mi_prime][i1];
			matmul_pub(prod, OL_S, tab + lane * SNOVA_r * num_p, num_p, lanes[i1], OL, SNOVA_r, num_p, OL);
			for (int j1 = 0; j1 < num_j; j1++)
				for (int b1 = 0; b1 < OL_S; b1 += 32) {
					const v256 x = LOAD256(prod + (j1 / 2) * OL_S + b1);
					STORE256(coef + lane * COEF_S(num_j) + j1 * OL + b1, (j1 & 1) ? ROW_ODD(x) : ROW_EVEN(x));
				}
		}
	}
}

#if SNOVA_r % 2
// Elements of a row of the Gauss matrix, 32 columns starting at [tj2][b1]
NEON_INLINE v256 gauss_elements(const uint8_t *gauss1, const uint8_t *gauss2, int row, int tj2, int b1) {
	const int mi = row / SNOVA_lr;
	const int ti1 = row % SNOVA_lr / SNOVA_l;
	const int ti2 = row % SNOVA_l;
	const int idx1 = ti1 * SNOVA_r + tj2;
	const int idx2 = ti2 * SNOVA_r + tj2;

	v256 x = LOAD256(&gauss1[(mi * R2_P + idx1 / 2) * OL2_S + ti2 * OL + b1]);
	v256 y = LOAD256(&gauss2[(mi * LR_P + idx2 / 2) * OLR_S + ti1 * OL + b1]);
	x = (idx1 & 1) ? ROW_ODD(x) : x;
	y = (idx2 & 1) ? ROW_ODD(y) : y;
	return ROW_EVEN(v_xor(x, y));
}
#endif

/**
 * Compute the coefficients of Xo and Xo^t and put into gauss matrix.
 */
NEON_NOINLINE void gen_gauss_matrix(uint8_t *gauss, const neon_SK *skx, const uint8_t *whipped_tab, const abq_tab_t *abq,
                                    const abq_sign_tab_t *abqs) {
	alignas(32) uint8_t whipped_F[WF_BYTES];
	// [lane][ti2][tj1][idx], later [lane][ti1][tj1][idx]. The last lane is for padding.
	alignas(32) uint8_t coef[(NUM_LANES + 1) * COEF_MAX_S];
	// [mi][pair (ti1, tj2)][ti2][tj1][idx] and [mi][pair (ti2, tj2)][ti1][tj1][idx].
	alignas(32) uint8_t gauss1[SNOVA_o * R2_P * OL2_S + 32];
	alignas(32) uint8_t gauss2[SNOVA_o * LR_P * OLR_S + 32];

	// Sum over alpha, apply A
	whip_F(whipped_F, skx->F21, whipped_tab, 1);
	apply_lanes(coef, whipped_F, abq, abq->B[0], SNOVA_l);
	for (int mi = 0; mi < SNOVA_o; mi++) {
		const int lane = mi * SNOVA_alpha;
		matmul_pub(&gauss1[mi * R2_P * OL2_S], OL2_S, abqs->A[lane], R2_P, &coef[lane * COEF_S(SNOVA_l)], COEF_S(SNOVA_l),
		           SNOVA_alpha, R2_P, OL * SNOVA_l);
	}

	// Sum over alpha, apply B
	whip_F(whipped_F, skx->F12, whipped_tab, 0);
	apply_lanes(coef, whipped_F, abq, abq->A[0], SNOVA_r);
	for (int mi = 0; mi < SNOVA_o; mi++) {
		const int lane = mi * SNOVA_alpha;
		matmul_pub(&gauss2[mi * LR_P * OLR_S], OLR_S, abqs->Bt[lane], LR_P, &coef[lane * COEF_S(SNOVA_r)], COEF_S(SNOVA_r),
		           SNOVA_alpha, LR_P, OLR);
	}

	// Convert to row pairs of the Gauss matrix. Every store overwrites the excess of the previous one.
#if SNOVA_r % 2 == 0
	// Both nibbles of gauss1 and gauss2 are tj2 and tj2 + 1 of the same row of the Gauss matrix, so two rows give two columns.
	for (int row = 0; row < OLR; row += 2) {
		uint8_t *dst = &gauss[(row / 2) * GAUSS_S + GAUSS_PAD];
		const uint8_t *g1[2];
		const uint8_t *g2[2];
		for (int i1 = 0; i1 < 2; i1++) {
			const int idx = row + i1 < OLR ? row + i1 : row;
			const int mi = idx / SNOVA_lr;
			const int ti1 = idx % SNOVA_lr / SNOVA_l;
			const int ti2 = idx % SNOVA_l;
			g1[i1] = &gauss1[(mi * R2_P + ti1 * SNOVA_r / 2) * OL2_S + ti2 * OL];
			g2[i1] = &gauss2[(mi * LR_P + ti2 * SNOVA_r / 2) * OLR_S + ti1 * OL];
		}

		for (int p1 = 0; p1 < SNOVA_r / 2; p1++)
			for (int b1 = 0; b1 < OL; b1 += 32) {
				const v256 x0 = v_xor(LOAD256(g1[0] + p1 * OL2_S + b1), LOAD256(g2[0] + p1 * OLR_S + b1));
				v256 x1 = v_zero();
				if (row + 1 < OLR) {
					x1 = v_xor(LOAD256(g1[1] + p1 * OL2_S + b1), LOAD256(g2[1] + p1 * OLR_S + b1));
				}
				// even = low nibbles of x0 and x1, odd = high nibbles of x0 and x1
				const v256 even = v_make(vsliq_n_u8(x0.lo, x1.lo, 4), vsliq_n_u8(x0.hi, x1.hi, 4));
				const v256 odd = v_make(vsriq_n_u8(x1.lo, x0.lo, 4), vsriq_n_u8(x1.hi, x0.hi, 4));
				STORE256(dst + 2 * p1 * OL + b1, even);
				STORE256(dst + (2 * p1 + 1) * OL + b1, odd);
			}
	}
#else
	for (int row = 0; row < OLR; row += 2) {
		uint8_t *dst = &gauss[(row / 2) * GAUSS_S + GAUSS_PAD];
		for (int tj2 = 0; tj2 < SNOVA_r; tj2++)
			for (int b1 = 0; b1 < OL; b1 += 32) {
				v256 x = gauss_elements(gauss1, gauss2, row, tj2, b1);
				if (row + 1 < OLR) {
					x = v_or(x, v_shl4(gauss_elements(gauss1, gauss2, row + 1, tj2, b1)));
				}
				STORE256(dst + tj2 * OL + b1, x);
			}
	}
#endif
}

/**
 * Constant time helpers for Gaussian elimination
 */

// Product in GF(16)
NEON_INLINE uint32_t ct_gf_mult(uint32_t a, uint32_t b) {
	const uint32_t val = a * gf16_expand(b);
	return gf16_compress(val);
}

// Inverse in GF(16)
NEON_INLINE uint32_t ct_gf_inverse(uint32_t a) {
	static const uint8_t inverse_tab[16] = {0, 1, 9, 14, 13, 11, 7, 6, 15, 2, 12, 5, 10, 4, 3, 8};
	return vgetq_lane_u8(vqtbl1q_u8(vld1q_u8(inverse_tab), vdupq_n_u8((uint8_t)(a & 0xf))), 0);
}

// Returns 0xffffffff if val is zero and 0 otherwise. The asm prevents the compiler from introducing branches.
NEON_INLINE uint32_t ct_is_zero_mask(uint32_t val) {
	uint32_t mask = ((val | (0 - val)) >> 31) - 1;
#if defined(__GNUC__)
	__asm__("" : "+r"(mask));
#else
	mask ^= SNOVA_CT_ZERO;
#endif
	return mask;
}

// One bit for every non-zero byte
NEON_INLINE uint32_t ct_non_zero_bits(v256 x) {
	static const uint8_t weights[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
	const uint8x16_t w = vld1q_u8(weights);
	const uint8x16_t lo = vandq_u8(vtstq_u8(x.lo, x.lo), w);
	const uint8x16_t hi = vandq_u8(vtstq_u8(x.hi, x.hi), w);
	// Three pairwise additions give the bits of bytes 0 - 7, 8 - 15, 16 - 23 and 24 - 31 in the first four bytes
	uint8x16_t sum = vpaddq_u8(lo, hi);
	sum = vpaddq_u8(sum, sum);
	sum = vpaddq_u8(sum, sum);
	return vgetq_lane_u32(AS_U32(sum), 0);
}

// Expand bits to bytes 0x00 or 0xff
NEON_INLINE v256 ct_expand_bits(uint32_t val) {
	static const uint8_t idx[32] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1,
	                                2, 2, 2, 2, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3
	                               };
	static const uint8_t bits[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
	const uint8x16_t b = vld1q_u8(bits);
	const uint8x16_t v = FROM_U32(vdupq_n_u32(val));
	return v_make(vtstq_u8(vqtbl1q_u8(v, vld1q_u8(idx)), b), vtstq_u8(vqtbl1q_u8(v, vld1q_u8(idx + 16)), b));
}

// Sum of all bytes
NEON_INLINE uint32_t sum_bytes(v256 x) {
	const uint64x2_t y = AS_U64(veorq_u8(x.lo, x.hi));
	uint64_t val = vgetq_lane_u64(y, 0) ^ vgetq_lane_u64(y, 1);
	val ^= val >> 32;
	val ^= val >> 16;
	return (uint32_t)(val ^ (val >> 8)) & 0xff;
}

// For every row pair a mask of 4 bytes, given one byte for every row. Even rows select the low nibbles, odd rows the high.
NEON_INLINE void store_row_masks16(uint32_t *mask, uint8x16_t select) {
	uint16x8_t x = vandq_u16(AS_U16(select), vdupq_n_u16(0xf00f));
	x = vorrq_u16(x, vorrq_u16(vshlq_n_u16(x, 8), vshrq_n_u16(x, 8)));
	vst1q_u32(mask, vreinterpretq_u32_u16(vzip1q_u16(x, x)));
	vst1q_u32(mask + 4, vreinterpretq_u32_u16(vzip2q_u16(x, x)));
}

NEON_INLINE void store_row_masks(uint32_t *mask, v256 select) {
	store_row_masks16(mask, select.lo);
	store_row_masks16(mask + 8, select.hi);
}

/**
 * Set the first row pair to the inverse times the sum of the selected rows, and eliminate it from all other row pairs.
 */
NEON_INLINE void gauss_eliminate(uint8_t *gauss, const uint32_t *mask0, const uint32_t *mask1, const uint8x16_t *inverse,
                                 const uint8_t *elim_tab, int num_rows, int num_vec) {
	v256 sum0[GAUSS_S / 32];
	v256 sum1[GAUSS_S / 32];

	// Row 0 and row 1 are always selected
	for (int k = 0; k < num_vec; k++) {
		const v256 x = LOAD256(gauss + 32 * k);
		sum0[k] = v_make(vandq_u8(x.lo, vdupq_n_u8(0x0f)), vandq_u8(x.hi, vdupq_n_u8(0x0f)));
		sum1[k] = v_make(vandq_u8(x.lo, vdupq_n_u8(0xf0)), vandq_u8(x.hi, vdupq_n_u8(0xf0)));
	}
	for (int j = 0; j < num_rows; j++) {
		const uint8x16_t m0 = FROM_U32(vdupq_n_u32(mask0[j]));
		const uint8x16_t m1 = FROM_U32(vdupq_n_u32(mask1[j]));
		for (int k = 0; k < num_vec; k++) {
			const v256 x = LOAD256(gauss + j * GAUSS_S + 32 * k);
			sum0[k] = v_xor(sum0[k], v_make(vandq_u8(x.lo, m0), vandq_u8(x.hi, m0)));
			sum1[k] = v_xor(sum1[k], v_make(vandq_u8(x.lo, m1), vandq_u8(x.hi, m1)));
		}
	}
	for (int k = 0; k < num_vec; k++) {
		const v256 x = ROW_EVEN(v_xor(sum0[k], ROW_ODD(sum0[k])));
		const v256 y = ROW_EVEN(v_xor(sum1[k], ROW_ODD(sum1[k])));
		const v256 z = v_xor(v_shuffle(inverse[0], x), v_shuffle(inverse[1], y));
		STORE256(gauss + 32 * k, z);
		sum0[k] = ROW_EVEN(z);
		sum1[k] = ROW_ODD(z);
	}
	for (int j = 1; j < num_rows; j++) {
		const uint8x16_t table0 = LOAD_TABLE(elim_tab + 32 * j);
		const uint8x16_t table1 = LOAD_TABLE(elim_tab + 32 * j + 16);
		for (int k = 0; k < num_vec; k++) {
			uint8_t *dst = gauss + j * GAUSS_S + 32 * k;
			const v256 x = v_xor(v_shuffle(table0, sum0[k]), v_shuffle(table1, sum1[k]));
			STORE256(dst, v_xor(LOAD256(dst), x));
		}
	}
}

// Use a constant num_vec for the usual sizes, such that the compiler can keep the pivot in registers.
#define GAUSS_CASE(n, function, ...)       \
    if (n <= GAUSS_S / 32 && num_vec == n) \
    {                                      \
        function(__VA_ARGS__, n);          \
    }                                      \
    else
#define GAUSS_CASES(function, ...)       \
    GAUSS_CASE(1, function, __VA_ARGS__) \
    GAUSS_CASE(2, function, __VA_ARGS__) \
    GAUSS_CASE(3, function, __VA_ARGS__) \
    GAUSS_CASE(4, function, __VA_ARGS__) \
    GAUSS_CASE(5, function, __VA_ARGS__) \
    GAUSS_CASE(6, function, __VA_ARGS__) \
    {                                    \
        function(__VA_ARGS__, num_vec);  \
    }

/**
 * Gaussian elimination in constant time, two columns at a time. Returns non-zero if the matrix is singular.
 *
 * The selection of the pivots only needs two columns of the matrix.
 */
NEON_NOINLINE uint32_t gauss_elimination(uint8_t *gauss) {
	alignas(32) uint16_t cols[GAUSS_B * 16] = {0};
	alignas(32) uint32_t mask0[GAUSS_B * 16];
	alignas(32) uint32_t mask1[GAUSS_B * 16];
	alignas(32) uint8_t elim_tab[GAUSS_B * 16 * 32];
	v256 rows[GAUSS_B];
	uint8x16_t inverse[2];
	uint32_t singular = 0;

	for (int i = 0; i < GAUSS_P; i++) {
		const int num_rows = GAUSS_P - i;
		const int num_b = (num_rows + 15) / 16;
		const int col = GAUSS_PAD + 2 * i;
		const int num_vec = GAUSS_S / 32 - col / 32;
		uint8_t *gauss_i = gauss + i * GAUSS_S;

		// Get both columns. In rows[] there is one byte for every row.
		for (int j = 0; j < num_rows; j++) {
			memcpy(&cols[j], gauss_i + j * GAUSS_S + col, 2);
		}
		if (num_rows < GAUSS_P) {
			cols[num_rows] = 0;
		}
		for (int b1 = 0; b1 < num_b; b1++) {
			const v256 x = LOAD256(&cols[16 * b1]);
			gen_tables(elim_tab + 32 * 16 * b1, x);
			rows[b1] = transpose_nibbles(x);
		}
		const uint32_t row01 = vgetq_lane_u32(AS_U32(rows[0].lo), 0);

		// If the first column is zero in row 0, add the first row that has a non-zero value.
		uint32_t done = ~ct_is_zero_mask(row01 & 0xf);
		v256 sum = v_zero();
		for (int b1 = 0; b1 < num_b; b1++) {
			uint32_t bits = ct_non_zero_bits(ROW_EVEN(rows[b1]));
			if (b1 == 0) {
				bits &= ~1u;
			}
			const v256 select0 = ct_expand_bits(bits & (0 - bits) & ~done);
			store_row_masks(&mask0[16 * b1], select0);
			sum = v_xor(sum, v_and(rows[b1], select0));
			done |= ~ct_is_zero_mask(bits);
		}
		const uint32_t pivot0 = (row01 & 0xff) ^ sum_bytes(sum);
		const uint32_t a = pivot0 & 0xf;
		const uint32_t b = pivot0 >> 4;

		// Same for the second column and row 1, after elimination of the first column.
		const uint8x16_t ratio = gen_table(ct_gf_mult(b, ct_gf_inverse(a)));
		sum = v_zero();
		for (int b1 = 0; b1 < num_b; b1++) {
			const v256 x = v_shuffle(ratio, ROW_EVEN(rows[b1]));
			uint32_t bits = ct_non_zero_bits(v_xor(x, ROW_ODD(rows[b1])));
			if (b1 == 0) {
				done = ~ct_is_zero_mask(bits & 2);
				bits &= ~3u;
			}
			const v256 select1 = ct_expand_bits(bits & (0 - bits) & ~done);
			store_row_masks(&mask1[16 * b1], select1);
			sum = v_xor(sum, v_and(rows[b1], select1));
			done |= ~ct_is_zero_mask(bits);
		}
		const uint32_t pivot1 = ((row01 >> 8) & 0xff) ^ sum_bytes(sum);
		const uint32_t c = pivot1 & 0xf;
		const uint32_t d = pivot1 >> 4;

		// Invert the 2 x 2 pivot (a b ; c d)
		const uint32_t det = ct_gf_mult(a, d) ^ ct_gf_mult(b, c);
		const uint32_t det_inv = ct_gf_inverse(det);
		inverse[0] = gen_table(ct_gf_mult(d, det_inv) | (ct_gf_mult(c, det_inv) << 4));
		inverse[1] = gen_table(ct_gf_mult(b, det_inv) | (ct_gf_mult(a, det_inv) << 4));
		singular |= ct_is_zero_mask(det);

		GAUSS_CASES(gauss_eliminate, gauss_i + col / 32 * 32, mask0, mask1, inverse, elim_tab, num_rows)
	}

	return singular;
}

/**
 * Last step of Gaussian elimination, one column pair at a time. Restores the order of the solution.
 */
NEON_NOINLINE void back_substitution(uint8_t *solution, const uint8_t *gauss) {
	alignas(32) uint16_t cols[GAUSS_B * 16] = {0};
	// Right hand side, replaced by the solution. One byte for every row.
	alignas(32) uint8_t sol[GAUSS_B * 32];

	for (int i = 0; i < GAUSS_P; i++) {
		const uint8_t val = gauss[i * GAUSS_S + GAUSS_S - 1];
		sol[2 * i] = val & 0xf;
		sol[2 * i + 1] = val >> 4;
	}
	for (int i = GAUSS_P - 1; i > 0; i--) {
		const uint8x16_t table0 = gen_table(sol[2 * i]);
		const uint8x16_t table1 = gen_table(sol[2 * i + 1]);

		for (int j = 0; j < i; j++) {
			memcpy(&cols[j], gauss + j * GAUSS_S + GAUSS_PAD + 2 * i, 2);
		}
		cols[i] = 0;
		for (int b1 = 0; b1 < 2 * i; b1 += 32) {
			v256 x = transpose_nibbles(LOAD256(&cols[b1 / 2]));
			x = v_xor(v_shuffle(table0, ROW_EVEN(x)), v_shuffle(table1, ROW_ODD(x)));
			STORE256(sol + b1, v_xor(x, LOAD256(sol + b1)));
		}
	}

	for (int idx = 0; idx < SNOVA_o; idx++)
		for (int tj1 = 0; tj1 < SNOVA_l; tj1++)
			for (int tj2 = 0; tj2 < SNOVA_r; tj2++) {
				solution[idx * SNOVA_lr + tj1 * SNOVA_r + tj2] = sol[tj2 * OL + tj1 * SNOVA_o + idx];
			}

}

/**
 * Establish signature using T12, calculates the transpose of T12 * solution
 */
NEON_NOINLINE void apply_T12(uint8_t *signature_in_GF, const uint8_t *vinegar_in_GF, const uint8_t *T12t,
                             const uint8_t *solution) {
	alignas(32) uint8_t pairs[ROUND_UP(2 * OL_P * R_P, 32)] = {0};
	alignas(32) uint8_t tab[16 * ROUND_UP(2 * OL_P * R_P, 32)];
	alignas(32) uint8_t sum[R_P * VL_S];

	for (int i1 = 0; i1 < OL; i1++)
		for (int j1 = 0; j1 < SNOVA_r; j1++) {
			// [row pair][column pair][even / odd]
			pairs[2 * ((i1 / 2) * R_P + j1 / 2) + (i1 & 1)] |= solution[i1 * SNOVA_r + j1] << (4 * (j1 & 1));
		}
	for (int i1 = 0; i1 < 2 * OL_P * R_P; i1 += 32) {
		gen_tables(tab + 16 * i1, LOAD256(pairs + i1));
	}
	matmul(sum, VL_S, tab, 32 * R_P, T12t, VL_S, OL_P, R_P, VL, 0);

	for (int i1 = 0; i1 < VL; i1++)
		for (int j1 = 0; j1 < SNOVA_r; j1++) {
			signature_in_GF[i1 * SNOVA_r + j1] =
			    vinegar_in_GF[i1 * SNOVA_r + j1] ^ ((sum[(j1 / 2) * VL_S + i1] >> (4 * (j1 & 1))) & 0xf);
		}
}

/**
 * Optimized version of Sign. Deterministic using the salt provided
 */
NEON_NOINLINE int neon_sign(const expanded_SK *skx_in, uint8_t *sig, const uint8_t *digest, const size_t len_digest,
                            const uint8_t *salt) {
	const neon_SK *skx = (const neon_SK *)skx_in;
	const abq_tab_t *abq = &fixed_abq_tab;
	const abq_sign_tab_t *abqs = &fixed_abq_sign_tab;

	// Calculate message hash of size o * l * r
	uint8_t hash_in_GF16[GF16_HASH];
	uint8_t sign_hashb[BYTES_HASH];

	hash_combined(sign_hashb, digest, len_digest, skx->pk_id, salt);
	convert_bytes_to_GF(hash_in_GF16, sign_hashb, GF16_HASH);

	/**
	 * All variables that may contain secrets
	 */
	uint8_t vinegar_in_byte[NUM_GEN_SEC_BYTES];
	uint8_t vinegar_in_GF[SNOVA_v * SNOVA_lr + 16] = {0};
	uint8_t Fvv_in_GF16[OLR];
	uint8_t solution[OLR];
	shake_t v_instance;

	alignas(32) uint8_t whipped_sig[VL_P * LR_S];
	alignas(32) uint8_t whipped_tab[TAB_SIZE(VL_P, SNOVA_lr)];
	alignas(32) uint8_t sum_t1[SUM_BYTES];
	alignas(32) uint8_t gauss[GAUSS_P * GAUSS_S + 32];

	uint8_t signature_in_GF[SNOVA_n * SNOVA_lr + 16];
	uint8_t num_sign = 0;
	uint32_t flag_redo;
	int res = 0;

	do {
		num_sign++;
		if (num_sign == 255) {
			// Probability of getting here is about q^{-254}
			res = -1;
			break;
		}

		// generate the vinegar value
		shake256_init(&v_instance);
		shake_absorb(&v_instance, skx->sk_seed, SEED_LENGTH_PRIVATE);
		shake_absorb(&v_instance, digest, len_digest);
		shake_absorb(&v_instance, salt, BYTES_SALT);
		shake_absorb(&v_instance, &num_sign, 1);
		shake_finalize(&v_instance);
		shake_squeeze(vinegar_in_byte, NUM_GEN_SEC_BYTES, &v_instance);
		convert_bytes_to_GF(vinegar_in_GF, vinegar_in_byte, SNOVA_v * SNOVA_lr);

		// Evaluate whipped central map
		whip_signature(whipped_sig, whipped_tab, vinegar_in_GF, SNOVA_v);
		eval_central_map_sign(sum_t1, skx->P11, whipped_tab);
		apply_ABQ(Fvv_in_GF16, sum_t1, abq);

		// Set up the Gauss matrix. The last column of a row pair is set last.
		gen_gauss_matrix(gauss, skx, whipped_tab, abq, abqs);
		for (int i1 = 0; i1 < GAUSS_P; i1++) {
			uint8_t val = hash_in_GF16[2 * i1] ^ Fvv_in_GF16[2 * i1];
#if (SNOVA_o * SNOVA_l * SNOVA_r) & 1
			// Add one row and one column of the identity matrix
			gauss[i1 * GAUSS_S + GAUSS_S - 3] = (i1 == GAUSS_P - 1) ? 0x10 : 0;
			if (i1 < GAUSS_P - 1)
#endif
				val |= (hash_in_GF16[2 * i1 + 1] ^ Fvv_in_GF16[2 * i1 + 1]) << 4;
			gauss[i1 * GAUSS_S + GAUSS_S - 1] = val;
		}

		flag_redo = gauss_elimination(gauss);
	} while (flag_redo);

	if (res) {
		memset(sig, 0, BYTES_SIGNATURE);
	} else {
		back_substitution(solution, gauss);
		apply_T12(signature_in_GF, vinegar_in_GF, skx->T12t, solution);
		memcpy(signature_in_GF + SNOVA_v * SNOVA_lr, solution, OLR);

		compress_gf(sig, signature_in_GF, SNOVA_n * SNOVA_lr);
		memcpy(sig + BYTES_SIGNATURE - BYTES_SALT, salt, BYTES_SALT);
	}

	return res;
}

#define STACK_ABQ (MI_LANES * (R2_S + 32) + R2_S + (SNOVA_o + 1) * R_P * 16)
// Both are inlined twice
#define STACK_WHIP_F (LR_P * MOL_S + (SNOVA_lr + 1) * MOL_S + L2_P * MO_S + (2 * L2_P + 1) * MO_S)
#define STACK_LANES (MI_LANES * (OLR_S + 32) + OLR_S + 4 * OL_S)
#define STACK_GEN_GAUSS                                                                                                 \
    (2 * STACK_WHIP_F + 2 * STACK_LANES + WF_BYTES + (NUM_LANES + 1) * COEF_MAX_S + SNOVA_o * R2_P * OL2_S + \
     SNOVA_o * LR_P * OLR_S + 64)
#define STACK_SOLVE \
    (GAUSS_B * (32 + 2 * 64 + 16 * 32 + 2 * 32 + 32 + 32) + 17 * ROUND_UP(2 * OL_P * R_P, 32) + R_P * VL_S)
// The stages of sign are not inlined, so only the largest one counts. STACK_FRAME is for the rest of their stack frame.
#define STACK_MAX(a, b) ((a) > (b) ? (a) : (b))
#define STACK_FRAME 4096
#define STACK_STAGES STACK_MAX(STACK_MAX(STACK_CENTRAL, STACK_ABQ), STACK_MAX(STACK_GEN_GAUSS, STACK_SOLVE))
#define STACK_SIGN                                                                                                    \
    (STACK_STAGES + STACK_FRAME + 3 * SNOVA_n * SNOVA_lr + 4 * OLR + sizeof(shake_t) + VL_P * LR_S +                     \
     TAB_SIZE(VL_P, SNOVA_lr) + SUM_BYTES + GAUSS_P * GAUSS_S)

DEFINE_CLEAR_STACK(clear_stack_sign, STACK_SIGN)

int SNOVA_NAMESPACE(sign)(const expanded_SK *skx_in, uint8_t *sig, const uint8_t *digest, const size_t len_digest,
                          const uint8_t *salt) {
	int res = neon_sign(skx_in, sig, digest, len_digest, salt);
	clear_stack_sign();
	return res;
}

/**
 * PK expansion.
 */
int SNOVA_NAMESPACE(pk_expand)(expanded_PK *pkx_out, const uint8_t *pk) {
	neon_PK *pkx = (neon_PK *)pkx_out;

	shake256(pkx->pk_id, BYTES_PK_HASH, pk, BYTES_PK);

	/**
	 * Create P matrix
	 */
	alignas(32) uint8_t pub[PUB_BYTES];
	uint8_t P22[BYTES_PK - SEED_LENGTH_PUBLIC + PUB_PAD];

	snova_pk_expand(pub, NUM_GEN_PUB_BYTES, pk, SEED_LENGTH_PUBLIC);
	memcpy(P22, pk + SEED_LENGTH_PUBLIC, BYTES_PK - SEED_LENGTH_PUBLIC);
	pack_P(pkx->P, pub, P22);

	return 0;
}

/**
 * Optimized version of verify.
 */
int SNOVA_NAMESPACE(verify)(const expanded_PK *pkx_in, const uint8_t *sig, const uint8_t *digest, const size_t len_digest) {
	const neon_PK *pkx = (const neon_PK *)pkx_in;
	const abq_tab_t *abq = &fixed_abq_tab;

	uint8_t signature_in_GF[NUMGF_SIGNATURE + 16];
	convert_bytes_to_GF(signature_in_GF, sig, NUMGF_SIGNATURE);

	/**
	 * Evaluate whipped central map
	 */
	alignas(32) uint8_t whipped_sig[NL_P * LR_S];
	alignas(32) uint8_t whipped_tab[TAB_SIZE(NL_P, SNOVA_lr)];
	alignas(32) uint8_t sum_t0[LR_P * MNL_S];
	alignas(32) uint8_t sum_t0t[NL_Q * MLR_S];
	alignas(32) uint8_t sum_t1[SUM_BYTES];
	uint8_t hash_in_GF[OLR];

	whip_signature(whipped_sig, whipped_tab, signature_in_GF, SNOVA_n);
	eval_central_map(sum_t1, sum_t0, sum_t0t, pkx->P, MNL_S, whipped_tab, NL);
	apply_ABQ(hash_in_GF, sum_t1, abq);

	/**
	 * Check hashes
	 */
	uint8_t signed_bytes[BYTES_HASH];
	uint8_t signed_gf[GF16_HASH] = {0};
	const uint8_t *salt = sig + BYTES_SIGNATURE - BYTES_SALT;

	hash_combined(signed_bytes, digest, len_digest, pkx->pk_id, salt);
	convert_bytes_to_GF(signed_gf, signed_bytes, GF16_HASH);

	return memcmp(hash_in_GF, signed_gf, GF16_HASH) ? -1 : 0;
}
