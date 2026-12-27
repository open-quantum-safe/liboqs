// SPDX-License-Identifier: MIT

/**
 * Optimized q=16 implementation for AVX2. See snova_gfni.c for an implementation that uses GFNI.
 *
 * This implementation is based on code written by the authors, which was then optimized with the assistance of Claude Code.
 *
 * Copyright (c) 2026 SNOVA TEAM
 */

#include <immintrin.h>
#include <stdalign.h>
#include <stdint.h>
#include <string.h>

#include "snova.h"
#include "symmetric.h"


// The implementation based on vpshufb supports r <= 8
_Static_assert((SNOVA_r <= 8), "(SNOVA_r <= 8)");

#if 0
static inline uint16_t gf16_expand(const uint8_t a) {
	uint16_t val = a | (a << 3) | (a << 6) | (a << 9);
	return val & 0x1111;
}

static inline uint16_t gf16_compress(const uint16_t a) {
	uint16_t val = (a & 0xf) ^ ((a & 0xf0) >> 3) ^ ((a & 0xf00) >> 6) ^ ((a & 0xf000) >> 9);
	return (val ^ ((val & 0xf0) >> 3) ^ (val >> 4)) & 0xf;
}

/**
 * Constant time function. CT is according to valgrind
 */
static inline uint32_t ct_is_not_zero(uint8_t val) {
	// return (val | (val >> 1) | (val >> 2) | (val >> 3)) & 1;
	return val != 0;
}
#else

#define gf16_expand(a) (((a) | ((a) << 3) | ((a) << 6) | ((a) << 9)) & 0x1111)
#define gf16_compress(a) (((a) & 0xf) ^ (((a) >> 3) & 0xe) ^ (((a) >> 6) & 0xe) ^ (((a) >> 7) & 0x1) ^ (((a) >> 9) & 0xe) ^ (((a) >> 10) & 0x3) ^ (((a) >> 12) & 0xe) ^ (((a) >> 13) & 0x7))

#define ct_is_not_zero(val) ((val) != 0)

#endif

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
	if (len_digest == BYTES_DIGEST) {
		// The usual digest length. The one-shot SHAKE256 is faster
		uint8_t data[BYTES_PK_HASH + BYTES_DIGEST + BYTES_SALT];
		memcpy(data, pk_seed, BYTES_PK_HASH);
		memcpy(data + BYTES_PK_HASH, digest, BYTES_DIGEST);
		memcpy(data + BYTES_PK_HASH + BYTES_DIGEST, salt, BYTES_SALT);
		shake256(hash_out, BYTES_HASH, data, sizeof(data));
	} else {
		shake_t state;
		shake256_init(&state);
		shake_absorb(&state, pk_seed, BYTES_PK_HASH);
		shake_absorb(&state, digest, len_digest);
		shake_absorb(&state, salt, BYTES_SALT);
		shake_finalize(&state);
		shake_squeeze(hash_out, BYTES_HASH, &state);
	}
}

/**
 * AVX2 implementation
 *
 * All bulk arithmetic is done on matrices in "row pair" format: rows 2 * p and 2 * p + 1 of a GF(16) matrix share a
 * byte vector, with the even row in the low nibbles and the odd row in the high nibbles.
 *
 * Multiplication uses vpshufb. A table of 16 bytes contains the products of two elements a and b with all elements of GF(16),
 *
 *     table[x] = a * x | (b * x) << 4
 *
 * such that one vpshufb performs 64 multiplications and directly produces a row pair. No further reduction is needed.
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

#define AVX2_INLINE static SNOVA_FORCE_INLINE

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

#define LOAD128(p) _mm_loadu_si128((const __m128i *)(p))
#define LOAD256(p) _mm256_loadu_si256((const __m256i *)(p))
#define STORE128(p, x) _mm_storeu_si128((__m128i *)(p), x)
#define STORE256(p, x) _mm256_storeu_si256((__m256i *)(p), x)
#define LOAD_TABLE(p) _mm256_broadcastsi128_si256(_mm_load_si128((const __m128i *)(p)))

// Even and odd rows of a row pair
#define ROW_EVEN(x) _mm256_and_si256(x, _mm256_set1_epi8(0xf))
#define ROW_ODD(x) _mm256_and_si256(_mm256_srli_epi16(x, 4), _mm256_set1_epi8(0xf))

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
 * Precomputed tables, generated by gen_abq.c:
 *
 * - mult_tab, the products with two public elements a and b, indexed by 16 * (a | b << 4)
 * - fixed_abq_tab and fixed_abq_sign_tab, see above
 * - The powers of S as elements, S_cell, as pairs of elements, S_pair[k1][pair (c, i1)], and as tables used for whipping the
 *   signature, S_whip[odd][ab / 2][k1][pair][ab & 1]. If l is odd, the first row of a cell can be the odd row of a row pair.
 *   This is the first index of S_whip.
 * - pack_tab if l is 5
 */
#ifdef SNOVA_GEN_TABLES
static alignas(64) uint8_t mult_tab[256 * 16];
static alignas(64) abq_tab_t fixed_abq_tab;
static alignas(64) abq_sign_tab_t fixed_abq_sign_tab;
static alignas(32) uint8_t S_cell[SNOVA_l][32];
static uint16_t S_pair[SNOVA_l][L2_P];
static alignas(32) uint8_t S_whip[2][L_P][SNOVA_l][WHIP_P][2][16];
#if SNOVA_l == 5
static alignas(32) pack_tab_t pack_tab[2][2][3];
#endif
#else
#include "abq_avx2.h"
#endif

/**
 * Utilities for AVX2
 */

AVX2_INLINE uint64_t load64(const uint8_t *p) {
	uint64_t x;
	memcpy(&x, p, 8);
	return x;
}

AVX2_INLINE void store64(uint8_t *p, uint64_t x) {
	memcpy(p, &x, 8);
}

// Transpose 2 x 2 blocks of nibbles
AVX2_INLINE __m256i transpose_nibbles(__m256i x) {
	__m256i t = _mm256_and_si256(_mm256_xor_si256(x, _mm256_srli_epi16(x, 4)), _mm256_set1_epi16(0x00f0));
	return _mm256_xor_si256(x, _mm256_xor_si256(t, _mm256_slli_epi16(t, 4)));
}

// Multiply all nibbles by x
AVX2_INLINE __m256i mul_x(__m256i a) {
	__m256i high = _mm256_and_si256(_mm256_srli_epi16(a, 3), _mm256_set1_epi8(0x11));
	__m256i t = _mm256_xor_si256(_mm256_and_si256(a, _mm256_set1_epi8(0x77)), high);
	return _mm256_xor_si256(_mm256_add_epi8(t, t), high);
}

/**
 * Generate the multiplication tables of 32 bytes (a | b << 4) in constant time.
 *
 * As table[4 * i + j] = table[4 * i] ^ table[j], only products with 0..3 and 0, 4, 8, 12 need to be transposed.
 */
AVX2_INLINE void gen_tables(uint8_t *tab, __m256i ab) {
	const __m256i zero = _mm256_setzero_si256();
	const __m256i ab2 = mul_x(ab);
	const __m256i ab4 = mul_x(ab2);
	const __m256i ab8 = mul_x(ab4);
	const __m256i ab3 = _mm256_xor_si256(ab, ab2);
	const __m256i ab12 = _mm256_xor_si256(ab4, ab8);

	__m256i low[4], high[4];
	__m256i x, y;

	x = _mm256_unpacklo_epi8(zero, ab);
	y = _mm256_unpacklo_epi8(ab2, ab3);
	low[0] = _mm256_unpacklo_epi16(x, y);
	low[1] = _mm256_unpackhi_epi16(x, y);
	x = _mm256_unpackhi_epi8(zero, ab);
	y = _mm256_unpackhi_epi8(ab2, ab3);
	low[2] = _mm256_unpacklo_epi16(x, y);
	low[3] = _mm256_unpackhi_epi16(x, y);

	x = _mm256_unpacklo_epi8(zero, ab4);
	y = _mm256_unpacklo_epi8(ab8, ab12);
	high[0] = _mm256_unpacklo_epi16(x, y);
	high[1] = _mm256_unpackhi_epi16(x, y);
	x = _mm256_unpackhi_epi8(zero, ab4);
	y = _mm256_unpackhi_epi8(ab8, ab12);
	high[2] = _mm256_unpacklo_epi16(x, y);
	high[3] = _mm256_unpackhi_epi16(x, y);

#define STORE_TABLES(i, j)                                                                                  \
    x = _mm256_broadcastsi128_si256(_mm_set_epi32(0x03030303 + 0x04040404 * j, 0x02020202 + 0x04040404 * j, \
                                                  0x01010101 + 0x04040404 * j, 0x04040404 * j));            \
    x = _mm256_xor_si256(_mm256_shuffle_epi32(low[i], 0x55 * j), _mm256_shuffle_epi8(high[i], x));          \
    _mm_store_si128((__m128i *)(tab + 16 * (4 * i + j)), _mm256_castsi256_si128(x));                        \
    _mm_store_si128((__m128i *)(tab + 16 * (4 * i + j + 16)), _mm256_extracti128_si256(x, 1));

#define STORE_TABLES4(i) STORE_TABLES(i, 0) STORE_TABLES(i, 1) STORE_TABLES(i, 2) STORE_TABLES(i, 3)

	STORE_TABLES4(0)
	STORE_TABLES4(1)
	STORE_TABLES4(2)
	STORE_TABLES4(3)
}

// Generate a single table
AVX2_INLINE __m256i gen_table(uint32_t ab) {
	const uint32_t h1 = (ab >> 3) & 0x11;
	const uint32_t ab2 = (((ab & 0x77) ^ h1) << 1) ^ h1;
	const uint32_t h2 = (ab2 >> 3) & 0x11;
	const uint32_t ab4 = (((ab2 & 0x77) ^ h2) << 1) ^ h2;
	const uint32_t h4 = (ab4 >> 3) & 0x11;
	const uint32_t ab8 = (((ab4 & 0x77) ^ h4) << 1) ^ h4;
	const __m256i low = _mm256_set1_epi32((int)((ab << 8) | (ab2 << 16) | ((ab ^ ab2) << 24)));
	const __m256i high = _mm256_set1_epi32((int)((ab4 << 8) | (ab8 << 16) | ((ab4 ^ ab8) << 24)));
	const __m256i idx = _mm256_broadcastsi128_si256(_mm_setr_epi32(0, 0x01010101, 0x02020202, 0x03030303));
	return _mm256_xor_si256(low, _mm256_shuffle_epi8(high, idx));
}

/**
 * Tables for multiplication by A^t, given the row pairs of A. The result is [row pair of A][row pair of A^t][even / odd].
 * Always writes a multiple of 32 tables, the excess is overwritten by the next row pair. TAB_SIZE has room for the last one.
 */
#define TAB_BYTES(num_cols) (32 * (((num_cols) + 1) / 2))
#define TAB_SIZE(num_p, num_cols) ((num_p) * TAB_BYTES(num_cols) + 512)

AVX2_INLINE void gen_tables_transposed(uint8_t *tab, const uint8_t *a, size_t a_s, int num_p, int num_cols) {
	for (int i1 = 0; i1 < num_p; i1++)
		for (int j1 = 0; j1 < num_cols; j1 += 32) {
			gen_tables(tab + i1 * TAB_BYTES(num_cols) + 16 * j1, transpose_nibbles(LOAD256(a + i1 * a_s + j1)));
		}
}

/**
 * Transpose a matrix of row pairs, using blocks of 16 x 32 elements. Here rows_p is the number of row pairs of src and cols_p
 * the number of row pairs of dst. As only full blocks are written, dst must have a multiple of 16 row pairs.
 */
AVX2_INLINE void transpose_pairs(uint8_t *dst, size_t dst_s, const uint8_t *src, size_t src_s, int rows_p, int cols_p) {
	for (int i1 = 0; i1 < rows_p; i1 += 8)
		for (int j1 = 0; j1 < cols_p; j1 += 16) {
			__m256i x[8], y[8];
			for (int k1 = 0; k1 < 8; k1++) {
				x[k1] = _mm256_setzero_si256();
				if (i1 + k1 < rows_p) {
					x[k1] = transpose_nibbles(LOAD256(src + (i1 + k1) * src_s + 2 * j1));
				}
			}
			// Three perfect shuffles transpose a 8 x 8 matrix
			for (int k1 = 0; k1 < 4; k1++) {
				y[2 * k1] = _mm256_unpacklo_epi16(x[k1], x[k1 + 4]);
				y[2 * k1 + 1] = _mm256_unpackhi_epi16(x[k1], x[k1 + 4]);
			}
			for (int k1 = 0; k1 < 4; k1++) {
				x[2 * k1] = _mm256_unpacklo_epi16(y[k1], y[k1 + 4]);
				x[2 * k1 + 1] = _mm256_unpackhi_epi16(y[k1], y[k1 + 4]);
			}
			for (int k1 = 0; k1 < 4; k1++) {
				y[2 * k1] = _mm256_unpacklo_epi16(x[k1], x[k1 + 4]);
				y[2 * k1 + 1] = _mm256_unpackhi_epi16(x[k1], x[k1 + 4]);
			}
			for (int k1 = 0; k1 < 8; k1++) {
				STORE128(dst + (j1 + k1) * dst_s + 2 * i1, _mm256_castsi256_si128(y[k1]));
				STORE128(dst + (j1 + k1 + 8) * dst_s + 2 * i1, _mm256_extracti128_si256(y[k1], 1));
			}
		}
}

/**
 * If the number of columns per matrix is odd, the transpose also uses the column that follows. The result is only multiplied by
 * zero, but the column after the last of the m1 matrices must be initialized to have well defined values only.
 */
AVX2_INLINE void clear_odd_column(uint8_t *a, size_t a_s, int num_p, int num_cols) {
	if (num_cols & 1) {
		for (int i1 = 0; i1 < num_p; i1++) {
			a[i1 * a_s + SNOVA_m1 * num_cols] = 0;
		}
	}
}

/**
 * Accumulate the product of table and x. The asm prevents the compiler from changing the order of the additions, as this
 * results in many accumulators being spilled to the stack.
 */
AVX2_INLINE void mac(__m256i *acc, __m256i table, __m256i x) {
	__m256i sum = _mm256_xor_si256(*acc, _mm256_shuffle_epi8(table, x));
#if defined(__GNUC__)
	__asm__("" : "+x"(sum));
#endif
	*acc = sum;
}

/**
 * Multiply and accumulate for up to 5 row pairs and up to 2 vectors per row pair, using generated tables.
 */
AVX2_INLINE void matmul_kernel(uint8_t *res, size_t res_s, const uint8_t *tab, size_t tab_s, const uint8_t *vec, size_t vec_s,
                               int num_k, int num_p, int num_vec, int add) {
	__m256i a0, a1, a2, a3, a4, b0, b1, b2, b3, b4;
	a0 = a1 = a2 = a3 = a4 = b0 = b1 = b2 = b3 = b4 = _mm256_setzero_si256();

#define KERNEL_LOAD(n)                            \
    if (num_p > n)                                \
    {                                             \
        a##n = LOAD256(res + n * res_s);          \
        if (num_vec > 1)                          \
        {                                         \
            b##n = LOAD256(res + n * res_s + 32); \
        }                                         \
    }
#define KERNEL_MAC(n, odd)                                   \
    if (num_p > n)                                           \
    {                                                        \
        __m256i table = LOAD_TABLE(tab + 32 * n + 16 * odd); \
        mac(&a##n, table, x0);                               \
        if (num_vec > 1)                                     \
        {                                                    \
            mac(&b##n, table, x1);                           \
        }                                                    \
    }
#define KERNEL_STORE(n)                           \
    if (num_p > n)                                \
    {                                             \
        STORE256(res + n * res_s, a##n);          \
        if (num_vec > 1)                          \
        {                                         \
            STORE256(res + n * res_s + 32, b##n); \
        }                                         \
    }

	if (add) {
		KERNEL_LOAD(0)
		KERNEL_LOAD(1)
		KERNEL_LOAD(2)
		KERNEL_LOAD(3)
		KERNEL_LOAD(4)
	}

	for (int k1 = 0; k1 < num_k; k1++) {
		__m256i x0 = ROW_EVEN(LOAD256(vec));
		__m256i x1 = num_vec > 1 ? ROW_EVEN(LOAD256(vec + 32)) : x0;
		KERNEL_MAC(0, 0)
		KERNEL_MAC(1, 0)
		KERNEL_MAC(2, 0)
		KERNEL_MAC(3, 0)
		KERNEL_MAC(4, 0)
		x0 = ROW_ODD(LOAD256(vec));
		x1 = num_vec > 1 ? ROW_ODD(LOAD256(vec + 32)) : x0;
		KERNEL_MAC(0, 1)
		KERNEL_MAC(1, 1)
		KERNEL_MAC(2, 1)
		KERNEL_MAC(3, 1)
		KERNEL_MAC(4, 1)
		tab += tab_s;
		vec += vec_s;
	}

	KERNEL_STORE(0)
	KERNEL_STORE(1)
	KERNEL_STORE(2)
	KERNEL_STORE(3)
	KERNEL_STORE(4)
}

AVX2_INLINE void matmul_rows(uint8_t *res, size_t res_s, const uint8_t *tab, size_t tab_s, const uint8_t *vec, size_t vec_s,
                             int num_k, int num_p, int num_vec, int add) {
	// Prefer 4 + 4 above 5 + 3
	const int step = (num_p % 5 == 0 || num_p % 4 != 0) ? 5 : 4;
	int p1 = 0;
	for (; p1 + step <= num_p; p1 += step) {
		matmul_kernel(res + p1 * res_s, res_s, tab + 32 * p1, tab_s, vec, vec_s, num_k, step, num_vec, add);
	}
	if (num_p % step) {
		matmul_kernel(res + p1 * res_s, res_s, tab + 32 * p1, tab_s, vec, vec_s, num_k, num_p % step, num_vec, add);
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
AVX2_INLINE void matmul(uint8_t *res, size_t res_s, const uint8_t *tab, size_t tab_s, const uint8_t *vec, size_t vec_s,
                        int num_k, int num_p, int num_cols, int add) {
	int c1 = 0;
	for (; c1 + 32 < num_cols; c1 += 64) {
		matmul_rows(res + c1, res_s, tab, tab_s, vec + c1, vec_s, num_k, num_p, 2, add);
	}
	if (((num_cols + 31) / 32) & 1) {
		matmul_rows(res + c1, res_s, tab, tab_s, vec + c1, vec_s, num_k, num_p, 1, add);
	}
}

/**
 * Same for public multipliers. Here idx[k][p] is the offset in mult_tab and vec has one element per byte.
 */
AVX2_INLINE void matmul_pub_kernel(uint8_t *res, size_t res_s, const uint16_t *idx, size_t idx_s, const uint8_t *vec,
                                   size_t vec_s, int num_k, int num_p, int num_vec) {
	__m256i acc[12];

SNOVA_UNROLL(12)
	for (int i1 = 0; i1 < num_p * num_vec; i1++) {
		acc[i1] = _mm256_setzero_si256();
	}
	for (int k1 = 0; k1 < num_k; k1++) {
SNOVA_UNROLL(12)
		for (int p1 = 0; p1 < num_p; p1++) {
			__m256i table = LOAD_TABLE(mult_tab + idx[k1 * idx_s + p1]);
SNOVA_UNROLL(12)
			for (int v1 = 0; v1 < num_vec; v1++) {
				mac(&acc[p1 * num_vec + v1], table, LOAD256(vec + k1 * vec_s + 32 * v1));
			}
		}
	}
SNOVA_UNROLL(12)
	for (int p1 = 0; p1 < num_p; p1++)
SNOVA_UNROLL(12)
		for (int v1 = 0; v1 < num_vec; v1++) {
			STORE256(res + p1 * res_s + 32 * v1, acc[p1 * num_vec + v1]);
		}
}

AVX2_INLINE void matmul_pub_rows(uint8_t *res, size_t res_s, const uint16_t *idx, size_t idx_s, const uint8_t *vec,
                                 size_t vec_s, int num_k, int num_p, int num_vec) {
	const int step = 12 / num_vec;
	int p1 = 0;
	for (; p1 + step <= num_p; p1 += step) {
		matmul_pub_kernel(res + p1 * res_s, res_s, idx + p1, idx_s, vec, vec_s, num_k, step, num_vec);
	}
	if (num_p % step) {
		matmul_pub_kernel(res + p1 * res_s, res_s, idx + p1, idx_s, vec, vec_s, num_k, num_p % step, num_vec);
	}
}

AVX2_INLINE void matmul_pub(uint8_t *res, size_t res_s, const uint16_t *idx, size_t idx_s, const uint8_t *vec, size_t vec_s,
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
 *
 * CLEAR_REGS clears the general purpose and mask registers that are not preserved by a function call when the function returns.
 * Requires GCC 11 or clang 15. As neither this nor vzeroall clears zmm16 - zmm31, CLEAR_ZMM_HIGH is used for AVX512.
 * Other compilers do not clear zmm16 - zmm31.
 */
#if defined(__has_attribute)
#if __has_attribute(zero_call_used_regs)
#define CLEAR_REGS __attribute__((zero_call_used_regs("all")))
#endif
#endif
#ifndef CLEAR_REGS
#define CLEAR_REGS
#endif

#if defined(__AVX512F__) && defined(__GNUC__)
#define CLEAR_ZMM(n) __asm__ __volatile__("vpxord %%zmm" #n ", %%zmm" #n ", %%zmm" #n ::: "xmm" #n);
#define CLEAR_ZMM_HIGH                                      \
    CLEAR_ZMM(16) CLEAR_ZMM(17) CLEAR_ZMM(18) CLEAR_ZMM(19) \
    CLEAR_ZMM(20) CLEAR_ZMM(21) CLEAR_ZMM(22) CLEAR_ZMM(23) \
    CLEAR_ZMM(24) CLEAR_ZMM(25) CLEAR_ZMM(26) CLEAR_ZMM(27) \
    CLEAR_ZMM(28) CLEAR_ZMM(29) CLEAR_ZMM(30) CLEAR_ZMM(31)
#else
#define CLEAR_ZMM_HIGH
#endif

#define STACK_MARGIN 8192
DEFINE_CLEAR_REGS(clear_regs)
#define AVX2_NOINLINE static SNOVA_ATTR_NOINLINE
#define DEFINE_CLEAR_STACK(name, size)                                        \
    AVX2_NOINLINE CLEAR_REGS NO_STACK_PROTECTOR void name(void)               \
    {                                                                         \
        alignas(32) uint8_t stack[CLEAR_STACK_SIZE((size) + STACK_MARGIN)];   \
        clear_regs();                                                         \
        _mm256_zeroall();                                                     \
        CLEAR_ZMM_HIGH                                                        \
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
} avx2_SK;

typedef struct {
	uint8_t P[NL_P * MNL_S]; // [row pair][mi][col]
	uint8_t pk_id[BYTES_PK_ID]; // pk_hash or pk_seed
} avx2_PK;

_Static_assert(sizeof(avx2_SK) <= sizeof(expanded_SK), "avx2_SK size error");
_Static_assert(sizeof(avx2_PK) <= sizeof(expanded_PK), "avx2_PK size error");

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

// Convert one row of cells to 2 row pairs
AVX2_INLINE void pack_cell_row(uint8_t *dst, size_t dst_s, const uint8_t *src, int num_cells) {
	const __m256i even = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 0, 1, 1, 4, 4, 5, 5, 8, 8, 9, 9, 12, 12, 13, 13));
	const __m256i odd = _mm256_broadcastsi128_si256(_mm_setr_epi8(2, 2, 3, 3, 6, 6, 7, 7, 10, 10, 11, 11, 14, 14, 15, 15));
	const __m256i split = _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7);

	for (int nj = 0; nj < num_cells; nj += 4) {
		__m256i cells = LOAD256(src + nj * CELL_BYTES);
		__m256i x = _mm256_shuffle_epi8(cells, even);
		__m256i y = _mm256_shuffle_epi8(cells, odd);

		__m256i res = _mm256_and_si256(x, _mm256_set1_epi16(0x000f));
		res = _mm256_or_si256(res, _mm256_slli_epi16(_mm256_and_si256(y, _mm256_set1_epi16(0x000f)), 4));
		res = _mm256_or_si256(res, _mm256_and_si256(_mm256_srli_epi16(x, 4), _mm256_set1_epi16(0x0f00)));
		res = _mm256_or_si256(res, _mm256_and_si256(y, _mm256_set1_epi16((short)0xf000)));
		res = _mm256_permutevar8x32_epi32(res, split);

		_mm_storeu_si128((__m128i *)(dst + nj * 4), _mm256_castsi256_si128(res));
		_mm_storeu_si128((__m128i *)(dst + dst_s + nj * 4), _mm256_extracti128_si256(res, 1));
	}
}

// Row pairs of a (rows x cols) matrix of cells
AVX2_INLINE void pack_rows(uint8_t *dst, size_t dst_s, const uint8_t *pub, size_t cell, int rows, int cols) {
	for (int ni = 0; ni < rows; ni++) {
		pack_cell_row(dst + 2 * ni * dst_s, dst_s, pub + (cell + ni * cols) * CELL_BYTES, cols);
	}
}

// Inverse of pack_rows for P22, given the transpose. This has two consecutive columns in one byte.
static void compress_P22(uint8_t *pk, const uint8_t *P22t) {
	for (int mi = 0; mi < SNOVA_m1; mi++)
		for (int ni = 0; ni < SNOVA_o; ni++)
			for (int nj = 0; nj < SNOVA_o; nj++) {
				int x, y;
				memcpy(&x, P22t + 2 * nj * MOL_S + mi * OL + ni * 4, 4);
				memcpy(&y, P22t + (2 * nj + 1) * MOL_S + mi * OL + ni * 4, 4);
				_mm_storel_epi64((__m128i *)(pk + ((mi * SNOVA_o + ni) * SNOVA_o + nj) * CELL_BYTES),
				                 _mm_unpacklo_epi8(_mm_cvtsi32_si128(x), _mm_cvtsi32_si128(y)));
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

#elif SNOVA_l == 5

/**
 * Cells are 25 nibbles and may start halfway a byte. As l is odd, every two rows of cells give 5 row pairs. Each row of cells
 * contributes to 3 row pairs,
 *
 *     even row of cells: (0, 1), (2, 3), (4, -)
 *     odd row of cells:  (-, 0), (1, 2), (3, 4)
 *
 * All 15 bytes of a cell are obtained from a single load. Three consecutive cells use a different order for the row pairs,
 * such that these can be combined using masks. The result is rotated for the second and third row pair. In the upper lanes are
 * the next three cells.
 */
AVX2_INLINE __m256i pack_cells(const uint8_t *src, size_t cell, const pack_tab_t *tab) {
	const uint8_t *src0 = src + cell * SNOVA_l2 / 2;
	const uint8_t *src1 = src + (cell + 3) * SNOVA_l2 / 2;
	__m256i cells = _mm256_inserti128_si256(_mm256_castsi128_si256(LOAD128(src0)), LOAD128(src1), 1);

	// Get the bytes that contain the even and the odd row. The required nibbles are always different.
	__m256i x = _mm256_shuffle_epi8(cells, LOAD256(tab->even));
	__m256i y = _mm256_shuffle_epi8(cells, LOAD256(tab->odd));
	x = _mm256_xor_si256(y, _mm256_and_si256(_mm256_xor_si256(x, y), LOAD256(tab->select)));

	// Swap nibbles if the even row is in the high nibble
	__m256i swap = _mm256_and_si256(x, LOAD256(tab->swap));
	x = _mm256_xor_si256(x, swap);
	x = _mm256_or_si256(x, _mm256_and_si256(_mm256_srli_epi16(swap, 4), _mm256_set1_epi8(0x0f)));
	return _mm256_or_si256(x, _mm256_and_si256(_mm256_slli_epi16(swap, 4), _mm256_set1_epi8((char)0xf0)));
}

// Select 5 bytes of each
AVX2_INLINE __m256i combine_cells(__m256i x, __m256i y, __m256i z) {
	const __m256i mask_x = _mm256_broadcastsi128_si256(_mm_setr_epi8(-1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
	const __m256i mask_y = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 0, 0, 0, 0, -1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 0));
	const __m256i mask_z = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, -1, -1, -1, -1, 0));
	return _mm256_or_si256(_mm256_and_si256(x, mask_x),
	                       _mm256_or_si256(_mm256_and_si256(y, mask_y), _mm256_and_si256(z, mask_z)));
}

// Get the 3 row pairs of 6 cells.
AVX2_INLINE void pack_cells6(__m256i *res, const uint8_t *src, size_t cell, int odd) {
	const __m256i rotate1 = _mm256_broadcastsi128_si256(_mm_setr_epi8(5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 0, 1, 2, 3, 4, -1));
	const __m256i rotate2 = _mm256_broadcastsi128_si256(_mm_setr_epi8(10, 11, 12, 13, 14, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, -1));
	const pack_tab_t *tab = pack_tab[odd][cell & 1];

	__m256i x = pack_cells(src, cell, &tab[0]);
	__m256i y = pack_cells(src, cell + 1, &tab[1]);
	__m256i z = pack_cells(src, cell + 2, &tab[2]);
	res[0] = combine_cells(x, y, z);
	res[1] = _mm256_shuffle_epi8(combine_cells(z, x, y), rotate1);
	res[2] = _mm256_shuffle_epi8(combine_cells(y, z, x), rotate2);
}

/**
 * Convert two rows of cells to 5 row pairs, or a single row to 3 row pairs if src1 is NULL. Up to 26 bytes past the end of the
 * row are written.
 */
AVX2_INLINE void pack_cell_rows(uint8_t *dst, size_t dst_s, const uint8_t *src0, size_t cell0, const uint8_t *src1,
                                size_t cell1, int num_cells) {
	for (int nj = 0; nj < num_cells; nj += 6) {
		const int num_p = src1 ? 5 : 3;
		__m256i res[5];

		pack_cells6(res, src0, cell0 + nj, 0);
		if (src1) {
			__m256i last = res[2];
			pack_cells6(&res[2], src1, cell1 + nj, 1);
			res[2] = _mm256_or_si256(res[2], last);
		}
		for (int p1 = 0; p1 < num_p; p1++) {
			STORE128(dst + p1 * dst_s + nj * SNOVA_l, _mm256_castsi256_si128(res[p1]));
			STORE128(dst + p1 * dst_s + (nj + 3) * SNOVA_l, _mm256_extracti128_si256(res[p1], 1));
		}
	}
}

// Row pairs of a (rows x cols) matrix of cells
AVX2_INLINE void pack_rows(uint8_t *dst, size_t dst_s, const uint8_t *pub, size_t cell, int rows, int cols) {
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

#else

// A row of cells is first unpacked to one element per byte. Up to 96 bytes past the end are used.
#define CELL_ROW_S (SNOVA_n * SNOVA_l2 + 128)

// Uses dst[-1] as a cell may start halfway a byte.
AVX2_INLINE void unpack_cells(uint8_t *dst, const uint8_t *src, size_t cell, int num_cells) {
	const size_t start = cell * SNOVA_l2;
	const uint8_t previous = dst[-1];

	src += start / 2;
	dst -= start & 1;
	for (int i1 = 0; i1 < num_cells * SNOVA_l2 + 1; i1 += 32) {
		__m256i x = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(src + i1 / 2)));
		STORE256(dst + i1, _mm256_and_si256(_mm256_or_si256(x, _mm256_slli_epi16(x, 4)), _mm256_set1_epi8(0xf)));
	}
	dst += start & 1;
	dst[-1] = previous;
	memset(dst + num_cells * SNOVA_l2, 0, 96);
}

// Combine every element with the element that is l positions further.
AVX2_INLINE void combine_rows(uint8_t *dst, const uint8_t *src, int num_cells) {
	for (int i1 = 0; i1 < num_cells * SNOVA_l2; i1 += 32) {
		STORE256(dst + i1, _mm256_or_si256(LOAD256(src + i1), _mm256_slli_epi16(LOAD256(src + i1 + SNOVA_l), 4)));
	}
	memset(dst + num_cells * SNOVA_l2, 0, 96);
}

// Convert two (unpacked) rows of cells to num_pairs row pairs.
AVX2_INLINE void pack_cell_rows(uint8_t *dst, size_t dst_s, const uint8_t *cells0, const uint8_t *cells1, int num_pairs,
                                int num_cells) {
	uint8_t pairs0[CELL_ROW_S];
	uint8_t pairs1[CELL_ROW_S];
	combine_rows(pairs0, cells0, num_cells);
	combine_rows(pairs1, cells1, num_cells);

	for (int nj = 0; nj < num_cells; nj++)
		for (int p1 = 0; p1 < num_pairs; p1++) {
			const int offset = nj * SNOVA_l2;
			uint64_t res;

			if (2 * p1 == SNOVA_l - 1) {
				// Last row of cells0 and first row of cells1
				res = load64(cells0 + offset + 2 * p1 * SNOVA_l) | (load64(cells1 + offset) << 4);
			} else {
				res = load64(offset + (2 * p1 < SNOVA_l ? pairs0 + 2 * p1 * SNOVA_l : pairs1 + (2 * p1 - SNOVA_l) * SNOVA_l));
			}
			store64(dst + p1 * dst_s + nj * SNOVA_l, res);
		}
}

// Row pairs of a (rows x cols) matrix of cells
AVX2_INLINE void pack_rows(uint8_t *dst, size_t dst_s, const uint8_t *pub, size_t cell, int rows, int cols) {
	uint8_t cells[2][32 + CELL_ROW_S] = {0};

	for (int ni = 0; ni < rows; ni += 2) {
		// The number of rows may be odd
		const int num_ni = ni + 1 < rows ? 2 : 1;
		if (num_ni == 1) {
			memset(cells[1], 0, sizeof(cells[1]));
		}
		for (int i1 = 0; i1 < num_ni; i1++) {
			unpack_cells(cells[i1] + 32, pub, cell + (ni + i1) * cols, cols);
		}
		pack_cell_rows(dst + (ni / 2) * SNOVA_l * dst_s, dst_s, cells[0] + 32, cells[1] + 32, (num_ni * SNOVA_l + 1) / 2, cols);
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
	uint8_t cells[2][32 + CELL_ROW_S] = {0};

	for (int mi = 0; mi < SNOVA_m1; mi++)
		for (int ni = 0; ni < SNOVA_n; ni += 2) {
			const int num_ni = ni + 1 < SNOVA_n ? 2 : 1;
			if (num_ni == 1) {
				memset(cells[1], 0, sizeof(cells[1]));
			}
			for (int i1 = 0; i1 < num_ni; i1++) {
				const int nk = ni + i1 - SNOVA_v;
				uint8_t *row = cells[i1] + 32;
				if (nk < 0) {
					unpack_cells(row, pub, P11_CELL(mi) + (ni + i1) * SNOVA_v, SNOVA_v);
					unpack_cells(row + SNOVA_v * SNOVA_l2, pub, P12_CELL(mi) + (ni + i1) * SNOVA_o, SNOVA_o);
				} else {
					unpack_cells(row, pub, P21_CELL(mi) + nk * SNOVA_v, SNOVA_v);
					unpack_cells(row + SNOVA_v * SNOVA_l2, P22, (mi * SNOVA_o + nk) * SNOVA_o, SNOVA_o);
				}
			}
			pack_cell_rows(P + (ni / 2) * SNOVA_l * MNL_S + mi * NL, MNL_S, cells[0] + 32, cells[1] + 32,
			               (num_ni * SNOVA_l + 1) / 2, SNOVA_n);
		}
}

#endif

/**
 * Expand T12 to row pairs. Shared by genkey and sk_expand
 */
#define T12_S ROUND_UP(OL + 8, 32)
static void expand_T12_pairs(uint8_t *T12, const uint8_t *seed) {
	uint8_t sk_data[(SNOVA_o * SNOVA_v * SNOVA_l + 1) / 2];
	alignas(32) uint8_t T12coef[ROUND_UP(SNOVA_o * SNOVA_v * SNOVA_l, 32)] = {0};
	alignas(32) uint8_t T12_tab[16 * ROUND_UP(SNOVA_o * SNOVA_v * SNOVA_l, 32)];
	alignas(32) uint8_t T12_gf[2 * VL_P * T12_S] = {0};
	alignas(32) uint8_t cell[32];

	shake256(sk_data, sizeof(sk_data), seed, SEED_LENGTH_PRIVATE);
	convert_bytes_to_GF(T12coef, sk_data, SNOVA_o * SNOVA_v * SNOVA_l);

	for (int i1 = 0; i1 < SNOVA_o * SNOVA_v * SNOVA_l; i1 += 32) {
		gen_tables(T12_tab + 16 * i1, LOAD256(T12coef + i1));
	}

	for (int ni = 0; ni < SNOVA_v; ni++)
		for (int nj = 0; nj < SNOVA_o; nj++) {
			__m256i sum = _mm256_setzero_si256();
			for (int k1 = 0; k1 < SNOVA_l; k1++) {
				__m256i table = LOAD_TABLE(&T12_tab[16 * ((ni * SNOVA_o + nj) * SNOVA_l + k1)]);
				sum = _mm256_xor_si256(sum, _mm256_shuffle_epi8(table, LOAD256(S_cell[k1])));
			}
			STORE256(cell, sum);
			for (int i1 = 0; i1 < SNOVA_l; i1++) {
				store64(&T12_gf[(ni * SNOVA_l + i1) * T12_S + nj * SNOVA_l],
				        load64(cell + i1 * SNOVA_l) & ((1ull << (8 * SNOVA_l)) - 1));
			}
		}

	for (int i1 = 0; i1 < VL_P; i1++)
		for (int j1 = 0; j1 < OL_S; j1 += 32) {
			__m256i even = LOAD256(&T12_gf[2 * i1 * T12_S + j1]);
			__m256i odd = LOAD256(&T12_gf[(2 * i1 + 1) * T12_S + j1]);
			STORE256(&T12[i1 * OL_S + j1], _mm256_or_si256(even, _mm256_slli_epi16(odd, 4)));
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
AVX2_NOINLINE int avx2_genkeys(uint8_t *pk, uint8_t *sk, const uint8_t *seed, public_buf_t *pb) {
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

#define STACK_EXPAND_T12 (18 * ROUND_UP(SNOVA_o * SNOVA_v * SNOVA_l, 32) + 2 * VL_P * T12_S)
#define STACK_PACK (8 * (SNOVA_n * SNOVA_l2 + 160))
#define STACK_GENKEYS                                                                                             \
    (STACK_EXPAND_T12 + STACK_PACK + VL_P * OL_S + TAB_SIZE(VL_P, OL) + OL_P * MVL_S + VL_Q * MOL_S + OL_P * MOL_S + \
     OL_Q * MOL_S + NUMGF_PK)

DEFINE_CLEAR_STACK(clear_stack_genkeys, STACK_GENKEYS)

int SNOVA_NAMESPACE(genkeys)(uint8_t *pk, uint8_t *sk, const uint8_t *seed) {
	public_buf_t pb;
	int res = avx2_genkeys(pk, sk, seed, &pb);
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
		const __m256i shuffle = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15));
		const __m256i permute = _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7);
		for (int b1 = (SNOVA_m1 * SNOVA_o - 1) / 8 * 8; b1 >= 0; b1 -= 8) {
			__m256i x = _mm256_permutevar8x32_epi32(_mm256_shuffle_epi8(LOAD256(src + 4 * b1), shuffle), permute);
			__m128i low = _mm256_castsi256_si128(x);
			__m128i high = _mm256_extracti128_si256(x, 1);
			_mm_storel_epi64((__m128i *)(dst + b1), low);
			store64(dst + SNOVA_m1 * SNOVA_o + b1, (uint64_t)_mm_extract_epi64(low, 1));
			_mm_storel_epi64((__m128i *)(dst + 2 * SNOVA_m1 * SNOVA_o + b1), high);
			store64(dst + 3 * SNOVA_m1 * SNOVA_o + b1, (uint64_t)_mm_extract_epi64(high, 1));
		}
#elif SNOVA_l == 5
		// Column i1 of vector k1 is at the positions (i1 - k1) % 5 modulo 5. These are different for all k1.
		const __m256i mask = _mm256_broadcastsi128_si256(_mm_setr_epi8(-1, 0, 0, 0, 0, -1, 0, 0, 0, 0, -1, 0, 0, 0, 0, -1));
		const __m256i masks[5] = {mask, _mm256_slli_si256(mask, 1), _mm256_slli_si256(mask, 2), _mm256_slli_si256(mask, 3),
		                          _mm256_slli_si256(mask, 4)
		                         };
		// Position of element j1 is 5 * j1 + i1 (mod 16)
		const __m256i shuffle = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11));

		for (int b1 = (SNOVA_m1 * SNOVA_o - 1) / 32 * 32; b1 >= 0; b1 -= 32) {
			__m256i x[5];
			for (int k1 = 0; k1 < 5; k1++) {
				const uint8_t *src_k = src + 5 * b1 + 16 * k1;
				x[k1] = _mm256_inserti128_si256(_mm256_castsi128_si256(LOAD128(src_k)), LOAD128(src_k + 80), 1);
			}
			for (int i1 = 0; i1 < 5; i1++) {
				__m256i y = _mm256_setzero_si256();
				for (int k1 = 0; k1 < 5; k1++) {
					y = _mm256_or_si256(y, _mm256_and_si256(x[k1], masks[(i1 + 5 - k1) % 5]));
				}
				__m256i idx = _mm256_and_si256(_mm256_add_epi8(shuffle, _mm256_set1_epi8(i1)), _mm256_set1_epi8(0xf));
				STORE256(dst + i1 * SNOVA_m1 * SNOVA_o + b1, _mm256_shuffle_epi8(y, idx));
			}
		}
#else
		for (int mi = 0; mi < SNOVA_m1; mi++)
			for (int ni = 0; ni < SNOVA_o; ni++)
				for (int i1 = 0; i1 < SNOVA_l; i1++) {
					dst[(i1 * SNOVA_m1 + mi) * SNOVA_o + ni] = src[(mi * SNOVA_o + ni) * SNOVA_l + i1];
				}
#endif
	}
}

/**
 * SK expansion. Calculates F12 = P11 * T12 + P12 and the transpose of F21 = T12^t * P11 + P21.
 */
AVX2_NOINLINE int avx2_sk_expand(expanded_SK *skx_out, const uint8_t *sk, public_buf_t *pb) {
	avx2_SK *skx = (avx2_SK *)skx_out;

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
	int res = avx2_sk_expand(skx_out, sk, &pb);
	clear_stack_sk_expand();
	KEEP_FRAME(&pb);
	return res;
}

/**
 * Whip the (vinegar part of the) signature and generate the tables for the transpose
 */
AVX2_INLINE void whip_signature(uint8_t *whipped_sig, uint8_t *whipped_tab, const uint8_t *signature_in_GF, int num_cells) {
	const __m256i mask_r = _mm256_set1_epi64x((long long)(0x0f0f0f0f0f0f0f0full >> (8 * (8 - SNOVA_r))));

	for (int ni = 0; ni < num_cells; ni++) {
		const int odd = (ni * SNOVA_l) & 1;
		const int num_p = (SNOVA_l + odd + 1) / 2;
		uint8_t *dst = whipped_sig + (ni * SNOVA_l / 2) * LR_S;

		for (int ab = 0; ab < SNOVA_l; ab += 2) {
			__m256i sum[WHIP_P];
			for (int p1 = 0; p1 < num_p; p1++) {
				sum[p1] = _mm256_setzero_si256();
			}
			for (int k1 = 0; k1 < SNOVA_l; k1++) {
				__m256i row = _mm256_broadcastsi128_si256(LOAD128(signature_in_GF + (ni * SNOVA_l + k1) * SNOVA_r));
				row = _mm256_and_si256(row, mask_r);
				for (int p1 = 0; p1 < num_p; p1++) {
					sum[p1] = _mm256_xor_si256(sum[p1], _mm256_shuffle_epi8(LOAD256(S_whip[odd][ab / 2][k1][p1]), row));
				}
			}
			for (int p1 = 0; p1 < num_p; p1++) {
				uint8_t *dst_p = dst + p1 * LR_S + ab * SNOVA_r;
				__m128i low = _mm256_castsi256_si128(sum[p1]);
				__m128i high = _mm256_extracti128_si256(sum[p1], 1);
				if (odd && p1 == 0) {
					// The even row of this pair is the last row of the previous cell
					low = _mm_xor_si128(low, _mm_loadl_epi64((const __m128i *)dst_p));
					high = _mm_xor_si128(high, _mm_loadl_epi64((const __m128i *)(dst_p + SNOVA_r)));
				}
				_mm_storel_epi64((__m128i *)dst_p, low);
				if (ab + 1 < SNOVA_l) {
					_mm_storel_epi64((__m128i *)(dst_p + SNOVA_r), high);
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

AVX2_INLINE void eval_central_map(uint8_t *sum_t1, uint8_t *sum_t0, uint8_t *sum_t0t, const uint8_t *P, size_t P_s,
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

AVX2_NOINLINE void eval_central_map_sign(uint8_t *sum_t1, const uint8_t *P11, const uint8_t *whipped_tab) {
	alignas(32) uint8_t sum_t0[LR_P * MVL_S];
	alignas(32) uint8_t sum_t0t[VL_Q * MLR_S];

	eval_central_map(sum_t1, sum_t0, sum_t0t, P11, MVL_S, whipped_tab, VL);
}

// Split the result for a pair of lanes
AVX2_INLINE void split_lanes(uint8_t *lanes, size_t lane_s, const uint8_t *src, int num_bytes) {
	for (int i1 = 0; i1 < num_bytes; i1 += 32) {
		__m256i x = LOAD256(src + i1);
		STORE256(lanes + i1, ROW_EVEN(x));
		STORE256(lanes + lane_s + i1, ROW_ODD(x));
	}
}

// Tables for two lanes
AVX2_INLINE __m256i load_table2(uint16_t idx0, uint16_t idx1) {
	__m128i low = _mm_load_si128((const __m128i *)(mult_tab + idx0));
	return _mm256_inserti128_si256(_mm256_castsi128_si256(low), _mm_load_si128((const __m128i *)(mult_tab + idx1)), 1);
}

/**
 * Apply A, B, q1 and q2, aka E matrix
 */
AVX2_NOINLINE void apply_ABQ(uint8_t *res, const uint8_t *sum_t1, const abq_tab_t *abq) {
	alignas(32) uint8_t lanes[MI_LANES][R2_S + 32];
	alignas(32) uint8_t pair[R2_S];
	// [mi][row pair][columns 0, 2, 4, -, 1, 3, 5, -]
	alignas(32) uint8_t sum[SNOVA_o + 1][R_P][16] = {0};

	for (int mi_prime = 0; mi_prime < SNOVA_m1; mi_prime++) {
		const int num_pairs = abq->num_pairs[mi_prime];

		// Apply q1 and q2
		for (int i1 = 0; i1 < num_pairs; i1++) {
			matmul_pub(pair, R2_S, abq->qq[mi_prime][i1], 1, &sum_t1[mi_prime * SUM_S], R2_S, SNOVA_l2, 1, SNOVA_r2);
			split_lanes(lanes[2 * i1], R2_S + 32, pair, R2_S);
		}

		// Apply B and A for two lanes simultaneously
		for (int i1 = 0; i1 < num_pairs; i1++) {
			const int lane0 = abq->lane[mi_prime][2 * i1];
			const int lane1 = abq->lane[mi_prime][2 * i1 + 1];
			const uint16_t *B0 = abq->B[lane0];
			const uint16_t *B1 = abq->B[lane1];
			const uint16_t *A0 = abq->A[lane0];
			const uint16_t *A1 = abq->A[lane1];

			// Column pairs of sum * B, [j1 / 2][i1]
			__m256i col[4] = {_mm256_setzero_si256(), _mm256_setzero_si256(), _mm256_setzero_si256(), _mm256_setzero_si256()};
SNOVA_UNROLL(8)
			for (int k1 = 0; k1 < SNOVA_r; k1++) {
				__m256i x = _mm256_castsi128_si256(LOAD128(lanes[2 * i1] + k1 * SNOVA_r));
				x = _mm256_inserti128_si256(x, LOAD128(lanes[2 * i1 + 1] + k1 * SNOVA_r), 1);
SNOVA_UNROLL(4)
				for (int j1 = 0; j1 < L_P; j1++) {
					__m256i table = load_table2(B0[k1 * L_P + j1], B1[k1 * L_P + j1]);
					col[j1] = _mm256_xor_si256(col[j1], _mm256_shuffle_epi8(table, x));
				}
			}

			// Transpose
			__m256i x = _mm256_unpacklo_epi8(col[0], col[1]);
			__m256i y = _mm256_unpacklo_epi8(col[2], col[3]);
			__m256i rows[2] = {_mm256_unpacklo_epi16(x, y), _mm256_unpackhi_epi16(x, y)};

			__m256i acc[R_P];
SNOVA_UNROLL(4)
			for (int j1 = 0; j1 < R_P; j1++) {
				acc[j1] = _mm256_setzero_si256();
			}

#define APPLY_A(k1)                                                                                    \
    if (k1 < SNOVA_r)                                                                                  \
    {                                                                                                  \
        x = _mm256_shuffle_epi32(rows[k1 / 4], 0x55 * (k1 % 4));                                       \
        x = ROW_EVEN(_mm256_srlv_epi32(x, _mm256_setr_epi32(0, 4, 0, 4, 0, 4, 0, 4)));                 \
        SNOVA_UNROLL(4) for (int j1 = 0; j1 < R_P; j1++)                                       \
        {                                                                                              \
            __m256i table = load_table2(A0[(k1 % SNOVA_r) * R_P + j1], A1[(k1 % SNOVA_r) * R_P + j1]); \
            acc[j1] = _mm256_xor_si256(acc[j1], _mm256_shuffle_epi8(table, x));                        \
        }                                                                                              \
    }
			APPLY_A(0)
			APPLY_A(1)
			APPLY_A(2)
			APPLY_A(3)
			APPLY_A(4)
			APPLY_A(5)
			APPLY_A(6)
			APPLY_A(7)

			// Sum over alpha
			uint8_t *sum0 = sum[lane0 / SNOVA_alpha][0];
			uint8_t *sum1 = sum[lane1 / SNOVA_alpha][0];
			for (int j1 = 0; j1 < R_P; j1++) {
				STORE128(sum0 + 16 * j1, _mm_xor_si128(LOAD128(sum0 + 16 * j1), _mm256_castsi256_si128(acc[j1])));
				STORE128(sum1 + 16 * j1, _mm_xor_si128(LOAD128(sum1 + 16 * j1), _mm256_extracti128_si256(acc[j1], 1)));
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

AVX2_INLINE void whip_F(uint8_t *whipped_F, const uint8_t *F, const uint8_t *whipped_tab, int c_first) {
	alignas(32) uint8_t pairs[LR_P * MOL_S];
	alignas(32) uint8_t rows[SNOVA_lr + 1][MOL_S];
	alignas(32) uint8_t row_S[L2_P * MO_S];
	alignas(32) uint8_t elements_S[2 * L2_P + 1][MO_S];

	matmul(pairs, MOL_S, whipped_tab, TAB_BYTES(SNOVA_lr), F, MOL_S, VL_P, LR_P, SNOVA_m1 * OL, 0);

	for (int i1 = 0; i1 < LR_P; i1++)
		for (int j1 = 0; j1 < MOL_S; j1 += 32) {
			__m256i x = LOAD256(&pairs[i1 * MOL_S + j1]);
			STORE256(rows[2 * i1] + j1, ROW_EVEN(x));
			STORE256(rows[2 * i1 + 1] + j1, ROW_ODD(x));
		}

	for (int b1 = 0; b1 < SNOVA_l; b1++)
		for (int k1 = 0; k1 < SNOVA_r; k1++) {
			matmul_pub(row_S, MO_S, S_pair[0], L2_P, rows[b1 * SNOVA_r + k1], SNOVA_m1 * SNOVA_o, SNOVA_l, L2_P,
			           SNOVA_m1 * SNOVA_o);

			for (int i1 = 0; i1 < L2_P; i1++)
				for (int j1 = 0; j1 < MO_S; j1 += 32) {
					__m256i x = LOAD256(&row_S[i1 * MO_S + j1]);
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

AVX2_INLINE void apply_lanes(uint8_t *coef, const uint8_t *whipped_F, const abq_tab_t *abq, const uint16_t *tab, int num_j) {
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
					__m256i x = LOAD256(prod + (j1 / 2) * OL_S + b1);
					STORE256(coef + lane * COEF_S(num_j) + j1 * OL + b1, (j1 & 1) ? ROW_ODD(x) : ROW_EVEN(x));
				}
		}
	}
}

#if SNOVA_r % 2
// Elements of a row of the Gauss matrix, 32 columns starting at [tj2][b1]
AVX2_INLINE __m256i gauss_elements(const uint8_t *gauss1, const uint8_t *gauss2, int row, int tj2, int b1) {
	const int mi = row / SNOVA_lr;
	const int ti1 = row % SNOVA_lr / SNOVA_l;
	const int ti2 = row % SNOVA_l;
	const int idx1 = ti1 * SNOVA_r + tj2;
	const int idx2 = ti2 * SNOVA_r + tj2;

	__m256i x = LOAD256(&gauss1[(mi * R2_P + idx1 / 2) * OL2_S + ti2 * OL + b1]);
	__m256i y = LOAD256(&gauss2[(mi * LR_P + idx2 / 2) * OLR_S + ti1 * OL + b1]);
	x = (idx1 & 1) ? _mm256_srli_epi16(x, 4) : x;
	y = (idx2 & 1) ? _mm256_srli_epi16(y, 4) : y;
	return ROW_EVEN(_mm256_xor_si256(x, y));
}
#endif

/**
 * Compute the coefficients of Xo and Xo^t and put into gauss matrix.
 */
AVX2_NOINLINE void gen_gauss_matrix(uint8_t *gauss, const avx2_SK *skx, const uint8_t *whipped_tab, const abq_tab_t *abq,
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
	const __m256i mask = _mm256_set1_epi8(0xf);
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
				__m256i x0 = _mm256_xor_si256(LOAD256(g1[0] + p1 * OL2_S + b1), LOAD256(g2[0] + p1 * OLR_S + b1));
				__m256i x1 = _mm256_setzero_si256();
				if (row + 1 < OLR) {
					x1 = _mm256_xor_si256(LOAD256(g1[1] + p1 * OL2_S + b1), LOAD256(g2[1] + p1 * OLR_S + b1));
				}
				__m256i even = _mm256_or_si256(_mm256_and_si256(x0, mask), _mm256_andnot_si256(mask, _mm256_slli_epi16(x1, 4)));
				__m256i odd = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(x0, 4), mask), _mm256_andnot_si256(mask, x1));
				STORE256(dst + 2 * p1 * OL + b1, even);
				STORE256(dst + (2 * p1 + 1) * OL + b1, odd);
			}
	}
#else
	for (int row = 0; row < OLR; row += 2) {
		uint8_t *dst = &gauss[(row / 2) * GAUSS_S + GAUSS_PAD];
		for (int tj2 = 0; tj2 < SNOVA_r; tj2++)
			for (int b1 = 0; b1 < OL; b1 += 32) {
				__m256i x = gauss_elements(gauss1, gauss2, row, tj2, b1);
				if (row + 1 < OLR) {
					x = _mm256_or_si256(x, _mm256_slli_epi16(gauss_elements(gauss1, gauss2, row + 1, tj2, b1), 4));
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
AVX2_INLINE uint32_t ct_gf_mult(uint32_t a, uint32_t b) {
	const uint32_t val = a * gf16_expand(b);
	return gf16_compress(val);
}

// Inverse in GF(16)
AVX2_INLINE uint32_t ct_gf_inverse(uint32_t a) {
	const __m128i table = _mm_setr_epi8(0, 1, 9, 14, 13, 11, 7, 6, 15, 2, 12, 5, 10, 4, 3, 8);
	return (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi8(table, _mm_cvtsi32_si128((int)a))) & 0xf;
}

// Returns 0xffffffff if val is zero and 0 otherwise. The asm prevents the compiler from introducing branches.
AVX2_INLINE uint32_t ct_is_zero_mask(uint32_t val) {
	uint32_t mask = ((val | (0 - val)) >> 31) - 1;
#if defined(__GNUC__)
	__asm__("" : "+r"(mask));
#else
	mask ^= SNOVA_CT_ZERO;
#endif
	return mask;
}

// One bit for every non-zero byte
AVX2_INLINE uint32_t ct_non_zero_bits(__m256i x) {
	return ~(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, _mm256_setzero_si256()));
}

// Expand bits to bytes 0x00 or 0xff
AVX2_INLINE __m256i ct_expand_bits(uint32_t val) {
	const __m256i idx = _mm256_setr_epi64x(0, 0x0101010101010101ll, 0x0202020202020202ll, 0x0303030303030303ll);
	const __m256i bits = _mm256_set1_epi64x((long long)0x8040201008040201ull);
	__m256i x = _mm256_shuffle_epi8(_mm256_set1_epi32((int)val), idx);
	return _mm256_cmpeq_epi8(_mm256_and_si256(x, bits), bits);
}

// Sum of all bytes
AVX2_INLINE uint32_t sum_bytes(__m256i x) {
	__m128i y = _mm_xor_si128(_mm256_castsi256_si128(x), _mm256_extracti128_si256(x, 1));
	uint64_t val = (uint64_t)_mm_cvtsi128_si64(_mm_xor_si128(y, _mm_srli_si128(y, 8)));
	val ^= val >> 32;
	val ^= val >> 16;
	return (uint32_t)(val ^ (val >> 8)) & 0xff;
}

// Store for every row pair a mask of 4 bytes, given one byte for every row.
AVX2_INLINE void store_row_masks(uint32_t *mask, __m256i select) {
	__m256i x = _mm256_permute4x64_epi64(select, 0xd8);
	// Even rows select the low nibbles, odd rows select the high nibbles.
	x = _mm256_and_si256(x, _mm256_set1_epi16((short)0xf00f));
	x = _mm256_or_si256(x, _mm256_or_si256(_mm256_slli_epi16(x, 8), _mm256_srli_epi16(x, 8)));
	STORE256(mask, _mm256_unpacklo_epi16(x, x));
	STORE256(mask + 8, _mm256_unpackhi_epi16(x, x));
}

/**
 * Set the first row pair to the inverse times the sum of the selected rows, and eliminate it from all other row pairs.
 */
AVX2_INLINE void gauss_eliminate(uint8_t *gauss, const uint32_t *mask0, const uint32_t *mask1, const __m256i *inverse,
                                 const uint8_t *elim_tab, int num_rows, int num_vec) {
	__m256i sum0[GAUSS_S / 32];
	__m256i sum1[GAUSS_S / 32];

	// Row 0 and row 1 are always selected
	for (int k = 0; k < num_vec; k++) {
		__m256i x = LOAD256(gauss + 32 * k);
		sum0[k] = _mm256_and_si256(x, _mm256_set1_epi8(0x0f));
		sum1[k] = _mm256_and_si256(x, _mm256_set1_epi8((char)0xf0));
	}
	for (int j = 0; j < num_rows; j++) {
		const __m256i m0 = _mm256_set1_epi32((int)mask0[j]);
		const __m256i m1 = _mm256_set1_epi32((int)mask1[j]);
		for (int k = 0; k < num_vec; k++) {
			__m256i x = LOAD256(gauss + j * GAUSS_S + 32 * k);
			sum0[k] = _mm256_xor_si256(sum0[k], _mm256_and_si256(x, m0));
			sum1[k] = _mm256_xor_si256(sum1[k], _mm256_and_si256(x, m1));
		}
	}
	for (int k = 0; k < num_vec; k++) {
		__m256i x = ROW_EVEN(_mm256_xor_si256(sum0[k], _mm256_srli_epi16(sum0[k], 4)));
		__m256i y = ROW_EVEN(_mm256_xor_si256(sum1[k], _mm256_srli_epi16(sum1[k], 4)));
		x = _mm256_xor_si256(_mm256_shuffle_epi8(inverse[0], x), _mm256_shuffle_epi8(inverse[1], y));
		STORE256(gauss + 32 * k, x);
		sum0[k] = ROW_EVEN(x);
		sum1[k] = ROW_ODD(x);
	}
	for (int j = 1; j < num_rows; j++) {
		const __m256i table0 = LOAD_TABLE(elim_tab + 32 * j);
		const __m256i table1 = LOAD_TABLE(elim_tab + 32 * j + 16);
		for (int k = 0; k < num_vec; k++) {
			uint8_t *dst = gauss + j * GAUSS_S + 32 * k;
			__m256i x = _mm256_xor_si256(_mm256_shuffle_epi8(table0, sum0[k]), _mm256_shuffle_epi8(table1, sum1[k]));
			STORE256(dst, _mm256_xor_si256(LOAD256(dst), x));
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
AVX2_NOINLINE uint32_t gauss_elimination(uint8_t *gauss) {
	alignas(32) uint16_t cols[GAUSS_B * 16] = {0};
	alignas(32) uint32_t mask0[GAUSS_B * 16];
	alignas(32) uint32_t mask1[GAUSS_B * 16];
	alignas(32) uint8_t elim_tab[GAUSS_B * 16 * 32];
	__m256i rows[GAUSS_B];
	__m256i select0[GAUSS_B];
	__m256i inverse[2];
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
			__m256i x = LOAD256(&cols[16 * b1]);
			gen_tables(elim_tab + 32 * 16 * b1, x);
			rows[b1] = transpose_nibbles(x);
		}
		const uint32_t row01 = (uint32_t)_mm_cvtsi128_si32(_mm256_castsi256_si128(rows[0]));

		// If the first column is zero in row 0, add the first row that has a non-zero value.
		uint32_t done = ~ct_is_zero_mask(row01 & 0xf);
		__m256i sum = _mm256_setzero_si256();
		for (int b1 = 0; b1 < num_b; b1++) {
			uint32_t bits = ct_non_zero_bits(ROW_EVEN(rows[b1]));
			if (b1 == 0) {
				bits &= ~1u;
			}
			select0[b1] = ct_expand_bits(bits & (0 - bits) & ~done);
			store_row_masks(&mask0[16 * b1], select0[b1]);
			sum = _mm256_xor_si256(sum, _mm256_and_si256(rows[b1], select0[b1]));
			done |= ~ct_is_zero_mask(bits);
		}
		const uint32_t pivot0 = (row01 & 0xff) ^ sum_bytes(sum);
		const uint32_t a = pivot0 & 0xf;
		const uint32_t b = pivot0 >> 4;

		// Same for the second column and row 1, after elimination of the first column.
		const __m256i ratio = gen_table(ct_gf_mult(b, ct_gf_inverse(a)));
		sum = _mm256_setzero_si256();
		for (int b1 = 0; b1 < num_b; b1++) {
			__m256i x = _mm256_shuffle_epi8(ratio, ROW_EVEN(rows[b1]));
			uint32_t bits = ct_non_zero_bits(_mm256_xor_si256(x, ROW_ODD(rows[b1])));
			if (b1 == 0) {
				done = ~ct_is_zero_mask(bits & 2);
				bits &= ~3u;
			}
			__m256i select1 = ct_expand_bits(bits & (0 - bits) & ~done);
			store_row_masks(&mask1[16 * b1], select1);
			sum = _mm256_xor_si256(sum, _mm256_and_si256(rows[b1], select1));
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
AVX2_NOINLINE void back_substitution(uint8_t *solution, const uint8_t *gauss) {
	alignas(32) uint16_t cols[GAUSS_B * 16] = {0};
	// Right hand side, replaced by the solution. One byte for every row.
	alignas(32) uint8_t sol[GAUSS_B * 32];

	for (int i = 0; i < GAUSS_P; i++) {
		const uint8_t val = gauss[i * GAUSS_S + GAUSS_S - 1];
		sol[2 * i] = val & 0xf;
		sol[2 * i + 1] = val >> 4;
	}
	for (int i = GAUSS_P - 1; i > 0; i--) {
		const __m256i table0 = gen_table(sol[2 * i]);
		const __m256i table1 = gen_table(sol[2 * i + 1]);

		for (int j = 0; j < i; j++) {
			memcpy(&cols[j], gauss + j * GAUSS_S + GAUSS_PAD + 2 * i, 2);
		}
		cols[i] = 0;
		for (int b1 = 0; b1 < 2 * i; b1 += 32) {
			__m256i x = transpose_nibbles(LOAD256(&cols[b1 / 2]));
			x = _mm256_xor_si256(_mm256_shuffle_epi8(table0, ROW_EVEN(x)), _mm256_shuffle_epi8(table1, ROW_ODD(x)));
			STORE256(sol + b1, _mm256_xor_si256(x, LOAD256(sol + b1)));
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
AVX2_NOINLINE void apply_T12(uint8_t *signature_in_GF, const uint8_t *vinegar_in_GF, const uint8_t *T12t,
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
AVX2_NOINLINE int avx2_sign(const expanded_SK *skx_in, uint8_t *sig, const uint8_t *digest, const size_t len_digest,
                            const uint8_t *salt) {
	const avx2_SK *skx = (const avx2_SK *)skx_in;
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
	int res = avx2_sign(skx_in, sig, digest, len_digest, salt);
	clear_stack_sign();
	return res;
}

/**
 * PK expansion.
 */
int SNOVA_NAMESPACE(pk_expand)(expanded_PK *pkx_out, const uint8_t *pk) {
	avx2_PK *pkx = (avx2_PK *)pkx_out;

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
	const avx2_PK *pkx = (const avx2_PK *)pkx_in;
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
