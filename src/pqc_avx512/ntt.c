// SPDX-License-Identifier: MIT

#include <immintrin.h>
#include <stdint.h>
#include "pqc_avx512.h"
#include "cleanse.h"
#include "kem_w.h"
#include "dsa_w.h"

typedef __m512i vec;

static inline vec load(const int16_t *p) {
	return _mm512_loadu_si512(p);
}

static inline void put(int16_t *p, vec a) {
	_mm512_storeu_si512(p, a);
}

static inline vec widen(const int32_t *p) {
	return _mm512_cvtepu32_epi64(_mm256_loadu_si256((const __m256i *)p));
}

static inline void narrow(int32_t *p, vec a) {
	_mm256_storeu_si256((__m256i *)p, _mm512_cvtepi64_epi32(a));
}

static inline void halves(vec *a, vec *b) {
	vec x = *a, y = *b;
	*a = _mm512_shuffle_i64x2(x, y, 0x44);
	*b = _mm512_shuffle_i64x2(x, y, 0xee);
}

static inline void quarters(vec *a, vec *b) {
	vec x = *a, y = *b;
	*a = _mm512_shuffle_i64x2(x, y, 0x88);
	*b = _mm512_shuffle_i64x2(x, y, 0xdd);
}

static inline void interleave(vec *a, vec *b) {
	vec x = *a, y = *b;
	*a = _mm512_unpacklo_epi64(x, y);
	*b = _mm512_unpackhi_epi64(x, y);
}

static inline void kem_finish(vec *a, vec *b) {
	static const uint16_t idx[32] = {
		0, 32, 4, 36, 16, 48, 20, 52, 8, 40, 12, 44, 24, 56, 28, 60,
		1, 33, 5, 37, 17, 49, 21, 53, 9, 41, 13, 45, 25, 57, 29, 61
	};
	const vec lo = _mm512_loadu_si512(idx);
	const vec hi = _mm512_add_epi16(lo, _mm512_set1_epi16(2));
	vec x = *a, y = *b;
	*a = _mm512_permutex2var_epi16(x, lo, y);
	*b = _mm512_permutex2var_epi16(x, hi, y);
}

static inline void dsa_middle(vec *a, vec *b) {
	const vec lo = _mm512_setr_epi64(0, 1, 8, 9, 4, 5, 12, 13);
	const vec hi = _mm512_setr_epi64(2, 3, 10, 11, 6, 7, 14, 15);
	vec x = *a, y = *b;
	*a = _mm512_permutex2var_epi64(x, lo, y);
	*b = _mm512_permutex2var_epi64(x, hi, y);
}

static inline void kem_bfly(vec *a, vec *b, const int16_t w[2][32]) {
	const vec q = _mm512_set1_epi16(3329);
	vec x = *a;
	vec hi = _mm512_mulhi_epi16(*b, _mm512_load_si512(w[0]));
	vec m = _mm512_mullo_epi16(*b, _mm512_load_si512(w[1]));
	vec t = _mm512_sub_epi16(hi, _mm512_mulhi_epi16(m, q));
	*a = _mm512_add_epi16(x, t);
	*b = _mm512_sub_epi16(x, t);
}

/* Only the low word of each 64-bit lane is live between butterflies. */
static inline void dsa_bfly(vec *a, vec *b, const int64_t w[2][8]) {
	const vec q = _mm512_set1_epi32(8380417);
	vec x = *a;
	vec prod = _mm512_mul_epi32(*b, _mm512_load_si512(w[0]));
	vec m = _mm512_mul_epi32(*b, _mm512_load_si512(w[1]));
	vec t = _mm512_srli_epi64(_mm512_sub_epi64(prod, _mm512_mul_epi32(m, q)), 32);
	*a = _mm512_add_epi32(x, t);
	*b = _mm512_sub_epi32(x, t);
}

void OQS_pqc_avx512_kem_ntt(int16_t *r) {
	vec a[8];
#include "kem.inc"
	clear_zmm();
}

void OQS_pqc_avx512_dsa_ntt(int32_t *r) {
	vec a[16];
#include "dsa.inc"
	clear_zmm();
}
