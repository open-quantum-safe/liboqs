// SPDX-License-Identifier: MIT

#include <immintrin.h>
#include <stdint.h>
#include <string.h>
#include <oqs/common.h>
#include "pqc_avx512.h"
#include "cleanse.h"

typedef __m512i vec;

OQS_PQC_HIDDEN void OQS_pqc_avx512_keccak8(vec s[25], const uint64_t rc[24]);

static const uint64_t rc[24] = {
	0x0000000000000001, 0x0000000000008082, 0x800000000000808a, 0x8000000080008000,
	0x000000000000808b, 0x0000000080000001, 0x8000000080008081, 0x8000000000008009,
	0x000000000000008a, 0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
	0x000000008000808b, 0x800000000000008b, 0x8000000000008089, 0x8000000000008003,
	0x8000000000008002, 0x8000000000000080, 0x000000000000800a, 0x800000008000000a,
	0x8000000080008081, 0x8000000000008080, 0x0000000080000001, 0x8000000080008008
};

static inline void absorb(vec s[25], const uint8_t *seed, unsigned words,
                          vec suffix, unsigned rate) {
	memset(s, 0, 25 * sizeof(*s));
	for (unsigned i = 0; i < words; ++i) {
		uint64_t x;
		memcpy(&x, seed + 8 * i, 8);
		s[i] = _mm512_set1_epi64(x);
	}
	s[words] = suffix;
	s[rate / 8 - 1] = _mm512_set1_epi64(INT64_MIN);
}

static inline void split(vec *x, vec *y) {
	vec a = *x, b = *y;
	*x = _mm512_shuffle_i64x2(a, b, 0x88);
	*y = _mm512_shuffle_i64x2(a, b, 0xdd);
}

/* Last tile is padded; the next block overwrites the unused bytes. */
static inline void tile(uint8_t *out, unsigned stride, const vec *s) {
	vec v[8];

#pragma GCC unroll 4
	for (unsigned j = 0; j < 8; j += 2) {
		v[j] = _mm512_unpacklo_epi64(s[j], s[j + 1]);
		v[j + 1] = _mm512_unpackhi_epi64(s[j], s[j + 1]);
	}
	split(&v[0], &v[2]);
	split(&v[1], &v[3]);
	split(&v[4], &v[6]);
	split(&v[5], &v[7]);
#pragma GCC unroll 4
	for (unsigned i = 0; i < 4; ++i) {
		split(&v[i], &v[i + 4]);
		_mm512_storeu_si512(out + i * stride, v[i]);
		_mm512_storeu_si512(out + (i + 4) * stride, v[i + 4]);
	}
}

static inline void squeeze(uint8_t *out, unsigned stride, vec s[25]) {
	OQS_pqc_avx512_keccak8(s, rc);
	tile(out, stride, s);
	tile(out + 64, stride, s + 8);
	tile(out + 128, stride, s + 16);
}

void OQS_pqc_avx512_dsa_gamma(void *out, const uint8_t seed[64], uint16_t kappa) {
	vec s[25];
	_Alignas(64) uint8_t buf[8 * 736];
	vec n = _mm512_add_epi64(_mm512_set1_epi64(kappa), _mm512_setr_epi64(0, 1, 2, 3, 4, 5, 6, 7));
	vec suffix = _mm512_or_si512(_mm512_and_si512(n, _mm512_set1_epi64(65535)),
	                             _mm512_set1_epi64(0x1f0000));

	absorb(s, seed, 8, suffix, 136);
	for (unsigned i = 0; i < 5; ++i) {
		squeeze(buf + 136 * i, 736, s);
	}
	for (unsigned i = 0; i < 5; ++i) {
		OQS_pqc_avx512_dsa_unpack_z((int32_t *)((uint8_t *)out + 1024 * i), buf + 736 * i);
	}
	OQS_MEM_cleanse(s, sizeof(s));
	OQS_MEM_cleanse(buf, sizeof(buf));
	clear_zmm();
}

/* FIPS 203 SampleNTT and FIPS 204 RejNTTPoly consume public rho only. */
static unsigned reject12(int16_t *r, const uint8_t *p, unsigned bytes) {
	static const uint8_t idx[64] = {
		0, 1, 1, 2, 3, 4, 4, 5, 6, 7, 7, 8, 9, 10, 10, 11,
		12, 13, 13, 14, 15, 16, 16, 17, 18, 19, 19, 20, 21, 22, 22, 23,
		24, 25, 25, 26, 27, 28, 28, 29, 30, 31, 31, 32, 33, 34, 34, 35,
		36, 37, 37, 38, 39, 40, 40, 41, 42, 43, 43, 44, 45, 46, 46, 47
	};
	const vec shuf = _mm512_loadu_si512(idx);
	unsigned n = 0;

	for (unsigned j = 0; j < bytes; j += 48) {
		vec block = _mm512_maskz_loadu_epi64(bytes - j == 24 ? 7 : 63, p + j);
		vec x = _mm512_permutexvar_epi8(shuf, block);
		x = _mm512_srlv_epi16(x, _mm512_set1_epi32(0x00040000));
		x = _mm512_and_si512(x, _mm512_set1_epi16(4095));
		uint32_t k = _mm512_cmplt_epi16_mask(x, _mm512_set1_epi16(3329));
		if (bytes - j == 24) {
			k &= 0xffff;
		}
		_mm512_mask_compressstoreu_epi16(r + n, k, x);
		n += __builtin_popcount(k);
	}
	return n;
}

static unsigned reject23(int32_t *r, const uint8_t *p, unsigned bytes) {
	static const uint8_t idx[64] = {
		0, 1, 2, 0, 3, 4, 5, 0, 6, 7, 8, 0, 9, 10, 11, 0,
		12, 13, 14, 0, 15, 16, 17, 0, 18, 19, 20, 0, 21, 22, 23, 0,
		24, 25, 26, 0, 27, 28, 29, 0, 30, 31, 32, 0, 33, 34, 35, 0,
		36, 37, 38, 0, 39, 40, 41, 0, 42, 43, 44, 0, 45, 46, 47, 0
	};
	const vec shuf = _mm512_loadu_si512(idx);
	unsigned n = 0;

	for (unsigned j = 0; j < bytes; j += 48) {
		vec block = _mm512_maskz_loadu_epi64(bytes - j == 24 ? 7 : 63, p + j);
		vec x = _mm512_permutexvar_epi8(shuf, block);
		x = _mm512_and_si512(x, _mm512_set1_epi32(0x7fffff));
		uint16_t k = _mm512_cmplt_epi32_mask(x, _mm512_set1_epi32(8380417));
		if (bytes - j == 24) {
			k &= 0xff;
		}
		_mm512_mask_compressstoreu_epi32(r + n, k, x);
		n += __builtin_popcount(k);
	}
	return n;
}

static inline vec coordinates(unsigned first, unsigned cols, int transpose) {
	uint64_t c[8];
	for (unsigned i = 0; i < 8; ++i) {
		unsigned x = (first + i) / cols;
		unsigned y = (first + i) % cols;
		c[i] = 0x1f0000 | (transpose ? y * 256 + x : x * 256 + y);
	}
	return _mm512_loadu_si512(c);
}

void OQS_pqc_avx512_kem_matrix8(void *matrix, const uint8_t seed[32], unsigned first,
                                unsigned cols, int transpose) {
	uint8_t *r = (uint8_t *)matrix + first * 512;
	vec s[25];
	_Alignas(64) uint8_t buf[8 * 576];
	unsigned n[8], more = 0;

	absorb(s, seed, 4, coordinates(first, cols, transpose), 168);
	for (unsigned i = 0; i < 3; ++i) {
		squeeze(buf + 168 * i, 576, s);
	}
	for (unsigned i = 0; i < 8; ++i) {
		int16_t tmp[336];
		n[i] = reject12(tmp, buf + 576 * i, 504);
		unsigned take = n[i] < 256 ? n[i] : 256;
		memcpy(r + 512 * i, tmp, take * sizeof(*tmp));
		more |= n[i] < 256;
	}
	while (more) {
		squeeze(buf, 576, s);
		more = 0;
		for (unsigned i = 0; i < 8; ++i) {
			if (n[i] >= 256) {
				continue;
			}
			int16_t tmp[112];
			unsigned got = reject12(tmp, buf + 576 * i, 168);
			unsigned take = got < 256 - n[i] ? got : 256 - n[i];
			memcpy(r + 512 * i + n[i] * sizeof(*tmp), tmp, take * sizeof(*tmp));
			n[i] += take;
			more |= n[i] < 256;
		}
	}
	OQS_MEM_cleanse(s, sizeof(s));
	OQS_MEM_cleanse(buf, sizeof(buf));
	clear_zmm();
}

static inline void transpose8(int32_t *dst, const int32_t *src) {
	const vec a = _mm512_loadu_si512(src);
	const vec b = _mm512_loadu_si512(src + 16);
	const vec c = _mm512_loadu_si512(src + 32);
	const vec d = _mm512_loadu_si512(src + 48);
	const vec lo = _mm512_setr_epi32(0, 8, 16, 24, 1, 9, 17, 25, 2, 10, 18, 26, 3, 11, 19, 27);
	const vec hi = _mm512_add_epi32(lo, _mm512_set1_epi32(4));
	vec x = _mm512_permutex2var_epi32(a, lo, b);
	vec y = _mm512_permutex2var_epi32(c, lo, d);
	vec u = _mm512_permutex2var_epi32(a, hi, b);
	vec v = _mm512_permutex2var_epi32(c, hi, d);
	const vec even = _mm512_setr_epi64(0, 1, 8, 9, 2, 3, 10, 11);
	const vec odd = _mm512_add_epi64(even, _mm512_set1_epi64(4));
	_mm512_storeu_si512(dst, _mm512_permutex2var_epi64(x, even, y));
	_mm512_storeu_si512(dst + 16, _mm512_permutex2var_epi64(x, odd, y));
	_mm512_storeu_si512(dst + 32, _mm512_permutex2var_epi64(u, even, v));
	_mm512_storeu_si512(dst + 48, _mm512_permutex2var_epi64(u, odd, v));
}

void OQS_pqc_avx512_dsa_matrix(void *out, const uint8_t rho[32]) {
	vec s[25];
	_Alignas(64) uint8_t buf[8 * 896];

	for (unsigned first = 0; first < 30; first += 8) {
		_Alignas(64) int32_t tmp[8][320];
		unsigned n[8], more = 0;
		unsigned count = first == 24 ? 6 : 8;
		absorb(s, rho, 4, coordinates(first, 5, 0), 168);
		for (unsigned i = 0; i < 5; ++i) {
			squeeze(buf + 168 * i, 896, s);
		}
		for (unsigned i = 0; i < count; ++i) {
			n[i] = reject23(tmp[i], buf + 896 * i, 840);
			more |= n[i] < 256;
		}
		while (more) {
			more = 0;
			squeeze(buf, 896, s);
			for (unsigned i = 0; i < count; ++i) {
				if (n[i] < 256) {
					n[i] += reject23(tmp[i] + n[i], buf + 896 * i, 168);
				}
				more |= n[i] < 256;
			}
		}
		for (unsigned i = 0; i < count; ++i) {
			for (unsigned j = 0; j < 256; j += 64) {
				transpose8((int32_t *)((uint8_t *)out + (first + i) * 1024) + j, tmp[i] + j);
			}
		}
	}
	OQS_MEM_cleanse(s, sizeof(s));
	OQS_MEM_cleanse(buf, sizeof(buf));
	clear_zmm();
}

void OQS_pqc_avx512_kem_noise8(void *a, void *b, void *extra,
                               const uint8_t seed[32], unsigned rank) {
	vec s[25];
	_Alignas(64) uint8_t buf[8 * 128];
	const vec suffix = _mm512_setr_epi64(0x1f00, 0x1f01, 0x1f02, 0x1f03,
	                                     0x1f04, 0x1f05, 0x1f06, 0x1f07);
	absorb(s, seed, 4, suffix, 136);
	OQS_pqc_avx512_keccak8(s, rc);
	tile(buf, 128, s);
	tile(buf + 64, 128, s + 8);
	for (unsigned i = 0; i < rank; ++i) {
		OQS_pqc_avx512_kem_cbd2((int16_t *)((uint8_t *)a + 512 * i), buf + 128 * i);
		OQS_pqc_avx512_kem_cbd2((int16_t *)((uint8_t *)b + 512 * i), buf + 128 * (rank + i));
	}
	if (extra) {
		OQS_pqc_avx512_kem_cbd2(extra, buf + 128 * 6);
	}
	OQS_MEM_cleanse(s, sizeof(s));
	OQS_MEM_cleanse(buf, sizeof(buf));
	clear_zmm();
}
