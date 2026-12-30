// SPDX-License-Identifier: MIT

#include <immintrin.h>
#include <stdint.h>
#include "pqc_avx512.h"
#include "cleanse.h"

typedef __m512i vec;

void OQS_pqc_avx512_kem_cbd2(int16_t *r, const uint8_t *buf) {
	for (unsigned i = 0; i < 4; ++i) {
		vec b = _mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i *)(buf + 32 * i)));
		vec x = _mm512_or_si512(b, _mm512_slli_epi16(b, 4));
		vec lo = _mm512_popcnt_epi8(_mm512_and_si512(x, _mm512_set1_epi8(3)));
		vec hi = _mm512_popcnt_epi8(_mm512_and_si512(x, _mm512_set1_epi8(12)));
		vec d = _mm512_sub_epi8(lo, hi);
		_mm512_storeu_si512(r + 64 * i, _mm512_cvtepi8_epi16(_mm512_castsi512_si256(d)));
		_mm512_storeu_si512(r + 64 * i + 32, _mm512_cvtepi8_epi16(_mm512_extracti64x4_epi64(d, 1)));
	}
	clear_zmm();
}

void OQS_pqc_avx512_dsa_pack_z(uint8_t *r, const int32_t *a) {
	static const uint8_t idx[64] = {
		0, 1, 2, 3, 4, 8, 9, 10, 11, 12, 16, 17, 18, 19, 20, 24, 25, 26, 27, 28,
		32, 33, 34, 35, 36, 40, 41, 42, 43, 44, 48, 49, 50, 51, 52, 56, 57, 58, 59, 60
	};
	const vec mask = _mm512_set1_epi64(0xfffff);
	const vec gamma = _mm512_set1_epi32(1 << 19);
	const vec shuffle = _mm512_loadu_si512(idx);

#pragma GCC unroll 16
	for (unsigned i = 0; i < 16; ++i) {
		vec x = _mm512_sub_epi32(gamma, _mm512_loadu_si512(a + 16 * i));
		vec t = _mm512_ternarylogic_epi64(mask, x, _mm512_srli_epi64(x, 12), 0xca);
		_mm512_mask_storeu_epi64(r + 40 * i, 0x1f, _mm512_permutexvar_epi8(shuffle, t));
	}
	clear_zmm();
}

void OQS_pqc_avx512_dsa_unpack_z(int32_t *r, const uint8_t *a) {
	static const uint8_t idx[64] = {
		0, 1, 2, 0, 2, 3, 4, 0, 5, 6, 7, 0, 7, 8, 9, 0,
		10, 11, 12, 0, 12, 13, 14, 0, 15, 16, 17, 0, 17, 18, 19, 0,
		20, 21, 22, 0, 22, 23, 24, 0, 25, 26, 27, 0, 27, 28, 29, 0,
		30, 31, 32, 0, 32, 33, 34, 0, 35, 36, 37, 0, 37, 38, 39, 0
	};
	const vec mask = _mm512_set1_epi32(0xfffff);
	const vec gamma = _mm512_set1_epi32(1 << 19);
	const vec shuffle = _mm512_loadu_si512(idx);
	const vec shift = _mm512_set1_epi64(4LL << 32);

#pragma GCC unroll 16
	for (unsigned i = 0; i < 16; ++i) {
		vec x = _mm512_maskz_loadu_epi64(0x1f, a + 40 * i);
		vec t = _mm512_srlv_epi32(_mm512_permutexvar_epi8(shuffle, x), shift);
		_mm512_storeu_si512(r + 16 * i, _mm512_sub_epi32(gamma, _mm512_and_si512(t, mask)));
	}
	clear_zmm();
}

static inline vec pair12(vec a, vec b, vec index) {
	vec x = _mm512_permutex2var_epi16(a, index, b);
	return _mm512_madd_epi16(x, _mm512_set1_epi32(0x10000001));
}

/* The two inputs hold four columns of eight 24-bit pairs each. */
static inline void pack_rows(uint8_t *dst, vec a, vec b) {
	static const uint8_t idx[64] = {
		0, 1, 2, 32, 33, 34, 64, 65, 66, 96, 97, 98,
		4, 5, 6, 36, 37, 38, 68, 69, 70, 100, 101, 102,
		8, 9, 10, 40, 41, 42, 72, 73, 74, 104, 105, 106,
		12, 13, 14, 44, 45, 46, 76, 77, 78, 108, 109, 110
	};
	const vec lo = _mm512_loadu_si512(idx);
	const vec hi = _mm512_add_epi8(lo, _mm512_set1_epi8(16));
	_mm512_mask_storeu_epi64(dst, 0x3f, _mm512_permutex2var_epi8(a, lo, b));
	_mm512_mask_storeu_epi64(dst + 48, 0x3f, _mm512_permutex2var_epi8(a, hi, b));
}

void OQS_pqc_avx512_kem_pack12(uint8_t *dst, const int16_t *a) {
	static const uint16_t idx[32] = {
		0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23,
		32, 48, 33, 49, 34, 50, 35, 51, 36, 52, 37, 53, 38, 54, 39, 55
	};
	const vec lo = _mm512_loadu_si512(idx);
	const vec hi = _mm512_add_epi16(lo, _mm512_set1_epi16(8));
	for (unsigned i = 0; i < 2; ++i, a += 128, dst += 192) {
		vec x = _mm512_loadu_si512(a);
		vec y = _mm512_loadu_si512(a + 32);
		vec z = _mm512_loadu_si512(a + 64);
		vec w = _mm512_loadu_si512(a + 96);
		pack_rows(dst, pair12(x, y, lo), pair12(z, w, lo));
		pack_rows(dst + 96, pair12(x, y, hi), pair12(z, w, hi));
	}
	clear_zmm();
}

static inline void unpack_cols(int16_t *dst, vec a, vec b) {
	const vec mask = _mm512_set1_epi16(4095);
	vec x = _mm512_unpacklo_epi64(a, b);
	vec y = _mm512_unpackhi_epi64(a, b);
	x = _mm512_mask_srli_epi16(x, 0xffff0000, x, 4);
	y = _mm512_mask_srli_epi16(y, 0xffff0000, y, 4);
	_mm512_storeu_si512(dst, _mm512_and_si512(x, mask));
	_mm512_storeu_si512(dst + 32, _mm512_and_si512(y, mask));
}

void OQS_pqc_avx512_kem_unpack12(int16_t *r, const uint8_t *src) {
	static const uint8_t idx[64] = {
		0, 1, 12, 13, 24, 25, 36, 37, 3, 4, 15, 16, 27, 28, 39, 40,
		64, 65, 76, 77, 88, 89, 100, 101, 67, 68, 79, 80, 91, 92, 103, 104,
		1, 2, 13, 14, 25, 26, 37, 38, 4, 5, 16, 17, 28, 29, 40, 41,
		65, 66, 77, 78, 89, 90, 101, 102, 68, 69, 80, 81, 92, 93, 104, 105
	};
	const vec lo = _mm512_loadu_si512(idx);
	const vec hi = _mm512_add_epi8(lo, _mm512_set1_epi8(6));
	for (unsigned i = 0; i < 2; ++i, src += 192, r += 128) {
		vec a = _mm512_maskz_loadu_epi64(0x3f, src);
		vec b = _mm512_maskz_loadu_epi64(0x3f, src + 48);
		vec c = _mm512_maskz_loadu_epi64(0x3f, src + 96);
		vec d = _mm512_maskz_loadu_epi64(0x3f, src + 144);
		unpack_cols(r, _mm512_permutex2var_epi8(a, lo, c), _mm512_permutex2var_epi8(b, lo, d));
		unpack_cols(r + 64, _mm512_permutex2var_epi8(a, hi, c), _mm512_permutex2var_epi8(b, hi, d));
	}
	clear_zmm();
}
