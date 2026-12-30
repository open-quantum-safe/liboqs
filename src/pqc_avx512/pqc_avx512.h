// SPDX-License-Identifier: MIT

#ifndef OQS_PQC_AVX512_H
#define OQS_PQC_AVX512_H

#include <stdint.h>

#define OQS_PQC_HIDDEN __attribute__((visibility("hidden")))

OQS_PQC_HIDDEN int OQS_pqc_avx512_supported(void);

OQS_PQC_HIDDEN void OQS_pqc_avx512_kem_ntt(int16_t *r);
OQS_PQC_HIDDEN void OQS_pqc_avx512_kem_cbd2(int16_t *r, const uint8_t *buf);
OQS_PQC_HIDDEN void OQS_pqc_avx512_kem_pack12(uint8_t *dst, const int16_t *a);
OQS_PQC_HIDDEN void OQS_pqc_avx512_kem_unpack12(int16_t *r, const uint8_t *src);
OQS_PQC_HIDDEN void OQS_pqc_avx512_kem_matrix8(void *matrix, const uint8_t seed[32], unsigned first,
                                               unsigned cols, int transpose);
OQS_PQC_HIDDEN void OQS_pqc_avx512_kem_noise8(void *a, void *b, void *extra, const uint8_t seed[32], unsigned rank);

OQS_PQC_HIDDEN void OQS_pqc_avx512_dsa_ntt(int32_t *r);
OQS_PQC_HIDDEN void OQS_pqc_avx512_dsa_pack_z(uint8_t *r, const int32_t *a);
OQS_PQC_HIDDEN void OQS_pqc_avx512_dsa_unpack_z(int32_t *r, const uint8_t *a);
OQS_PQC_HIDDEN void OQS_pqc_avx512_dsa_gamma(void *out, const uint8_t seed[64], uint16_t kappa);
OQS_PQC_HIDDEN void OQS_pqc_avx512_dsa_matrix(void *out, const uint8_t rho[32]);

#endif
