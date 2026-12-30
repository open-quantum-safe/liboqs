// SPDX-License-Identifier: MIT

/**
 * SNOVA header. Identical for all options.
 *
 * Copyright (c) 2026 SNOVA TEAM
 */

#ifndef SNOVA_H
#define SNOVA_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifndef SNOVA_q
#include "snova_params.h"
#else

#ifndef SNOVA_r
#define SNOVA_r SNOVA_l
#endif

#ifndef SNOVA_m1
#define SNOVA_m1 ((SNOVA_o * SNOVA_r) / SNOVA_l)
#endif
#endif

#if SNOVA_OPT
_Static_assert(SNOVA_q == 16, "Unsupported q");
#endif

#ifndef SNOVA_alpha
#if SNOVA_l == 1 && SNOVA_r == 1
#define SNOVA_alpha 1
#else
#define SNOVA_alpha (SNOVA_l * SNOVA_r + 2 * SNOVA_r)
#endif
#endif

#if defined(SNOVA_OPT) && SNOVA_OPT == 0
#define SNOVA_OPT_NAME ref
#elif SNOVA_OPT == 5
#define SNOVA_OPT_NAME memopt
#elif SNOVA_OPT == 10
#define SNOVA_OPT_NAME opt
#elif SNOVA_OPT == 11
#define SNOVA_OPT_NAME neon
#elif SNOVA_OPT == 20
#define SNOVA_OPT_NAME avx2
#elif SNOVA_OPT == 21
#define SNOVA_OPT_NAME gfni
#else
#error "Unsupported SNOVA_OPT"
#endif

/**
 * Round 3 changes
 */

#ifndef FIXED_ABQ
#define FIXED_ABQ 1
#endif
#ifndef HASH_PK
#define HASH_PK 1
#endif
#ifndef ROUND2_T12
#define ROUND2_T12 0
#endif
#ifndef ABQ_ALG2
#define ABQ_ALG2 1
#endif

// Name

#ifdef AESCTR
#define PKX_NAME _aes_
#else
#define PKX_NAME _
#endif

#define SEED_LENGTH_PUBLIC 16
#define SEED_LENGTH_PRIVATE 32

#define BYTES_SALT 16
#define BYTES_DIGEST 64

// Derived
#define SNOVA_n (SNOVA_v + SNOVA_o)
#define SNOVA_l2 (SNOVA_l * SNOVA_l)
#define SNOVA_r2 (SNOVA_r * SNOVA_r)
#define SNOVA_lr (SNOVA_l * SNOVA_r)

#if SNOVA_l == 1
#define NUMGF_PK (SNOVA_m1 * (SNOVA_o * (SNOVA_o + 1)) / 2)
#else
#define NUMGF_PK (SNOVA_m1 * SNOVA_o * SNOVA_o * SNOVA_l2)
#endif

#define NUMGF_SIGNATURE (SNOVA_n * SNOVA_lr)

#if SNOVA_q == 11
#define Q_A 0
#define Q_B 3
#define Q_C 6
#define PACK_GF 16
#define PACK_BYTES 7

#elif SNOVA_q == 13
#define Q_A 2
#define Q_B 11
#define Q_C 3
#define PACK_GF 15
#define PACK_BYTES 7

#elif SNOVA_q == 16
#define PACK_GF 2
#define PACK_BYTES 1

#elif SNOVA_q == 17
#define Q_A 1
#define Q_B 11
#define Q_C 10
#define PACK_GF 15
#define PACK_BYTES 8

#elif SNOVA_q == 19
#define Q_A 1
#define Q_B 3
#define Q_C 15
#define PACK_GF 15
#define PACK_BYTES 8

#elif SNOVA_q == 23
#define Q_A 1
#define Q_B 11
#define Q_C 22
#define PACK_GF 7
#define PACK_BYTES 4

#elif SNOVA_q == 29
#define Q_A 3
#define Q_B 12
#define Q_C 11
#define PACK_GF 13
#define PACK_BYTES 8

#elif SNOVA_q == 31
#define Q_A 2
#define Q_B 5
#define Q_C 8
#define PACK_GF 8
#define PACK_BYTES 5

#elif SNOVA_q == 256
#define PACK_GF 1
#define PACK_BYTES 1

#else
#error "Parameters not supported"
#endif

#define BYTES_GF(x) ((PACK_BYTES * (x) + PACK_GF - 1) / PACK_GF)

#if HASH_PK
#ifndef BYTES_PK_HASH
#define BYTES_PK_HASH 48
#endif
#define BYTES_SK (SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE + BYTES_PK_HASH)
#else
#define BYTES_SK (SEED_LENGTH_PUBLIC + SEED_LENGTH_PRIVATE)
#endif
#define BYTES_PK (BYTES_GF(NUMGF_PK) + SEED_LENGTH_PUBLIC)
#define BYTES_SIGNATURE (BYTES_GF(NUMGF_SIGNATURE) + BYTES_SALT)

#define GF16_HASH (SNOVA_o * SNOVA_l * SNOVA_r)
#define BYTES_HASH (BYTES_GF(GF16_HASH))

#if SNOVA_l > 2
#define BUFF_BYTES BYTES_PK
#else
#define BUFF_BYTES (BYTES_PK < 1024 ? BYTES_PK : 1024)
#endif

#if SNOVA_l == 1
#if FIXED_ABQ
#define NUM_GEN_PUB_GF (SNOVA_m1 * (SNOVA_v * (SNOVA_v + 1) / 2 + SNOVA_v * SNOVA_o) * SNOVA_l2)
#else
#define NUM_GEN_PUB_GF                                                         \
    (SNOVA_m1 * (SNOVA_v * (SNOVA_v + 1) / 2 + SNOVA_v * SNOVA_o) * SNOVA_l2 + \
     (SNOVA_o * SNOVA_alpha) * (SNOVA_r2 + SNOVA_lr) + 2 * SNOVA_o * SNOVA_alpha * SNOVA_l)
#endif
#else
#if FIXED_ABQ
#define NUM_GEN_PUB_GF (SNOVA_m1 * (SNOVA_v * SNOVA_v + 2 * SNOVA_v * SNOVA_o) * SNOVA_l2)
#else
#define NUM_GEN_PUB_GF                                                                                                     \
    (SNOVA_m1 * (SNOVA_v * SNOVA_v + 2 * SNOVA_v * SNOVA_o) * SNOVA_l2 + (SNOVA_o * SNOVA_alpha) * (SNOVA_r2 + SNOVA_lr) + \
     2 * SNOVA_o * SNOVA_alpha * SNOVA_l)
#endif
#endif
#define NUM_PUB_GF                                                                                                       \
    (SNOVA_m1 * (SNOVA_v * SNOVA_v + 2 * SNOVA_v * SNOVA_o) * SNOVA_l2 + SNOVA_o * SNOVA_alpha * (SNOVA_r2 + SNOVA_lr) + \
     2 * SNOVA_o * SNOVA_alpha * SNOVA_l)

#if SNOVA_q != 16
#define NUM_GEN_PUB_BYTES (NUM_GEN_PUB_GF)
#else
#define NUM_GEN_PUB_BYTES ((NUM_GEN_PUB_GF + 1) / 2)
#endif
#define NUM_GEN_SEC_BYTES (BYTES_GF(SNOVA_v * SNOVA_lr))

#define i_prime(mi, alpha) ((alpha + mi) % SNOVA_m1)

typedef struct {
#if SNOVA_OPT == 5
	uint8_t _data[BYTES_SK];
#elif SNOVA_OPT >= 20 || SNOVA_OPT == 11
	uint8_t _data[BYTES_SK + NUM_PUB_GF + (2 * SNOVA_m1 + 1) * SNOVA_o * SNOVA_v * SNOVA_l2 +
	              SNOVA_o * SNOVA_alpha * (SNOVA_r2 + SNOVA_lr + 2 * SNOVA_l2) + 64];
#else
#if SNOVA_l == 2 && SNOVA_OPT != 0
	uint8_t P11[SNOVA_m1 * SNOVA_v * (SNOVA_v + 1) * SNOVA_l2];
#else
	uint16_t P11[SNOVA_m1 * SNOVA_v * SNOVA_v * SNOVA_l2];
#endif
	uint16_t T12[SNOVA_o * SNOVA_v * SNOVA_l2];
	uint16_t F21[SNOVA_m1 * SNOVA_o * SNOVA_v * SNOVA_l2];
	uint16_t F12[SNOVA_m1 * SNOVA_o * SNOVA_v * SNOVA_l2];
#if !FIXED_ABQ || SNOVA_OPT == 0
	uint16_t Am[SNOVA_o * SNOVA_alpha * SNOVA_r2];
	uint16_t Bm[SNOVA_o * SNOVA_alpha * SNOVA_lr];
	uint16_t Q1[SNOVA_o * SNOVA_alpha * SNOVA_l2];
	uint16_t Q2[SNOVA_o * SNOVA_alpha * SNOVA_l2];
	uint16_t q1[SNOVA_o * SNOVA_alpha * SNOVA_l];
	uint16_t q2[SNOVA_o * SNOVA_alpha * SNOVA_l];
#endif
	uint8_t pk_seed[SEED_LENGTH_PUBLIC];
	uint8_t sk_seed[SEED_LENGTH_PRIVATE];
#if HASH_PK
	uint8_t pk_hash[BYTES_PK_HASH];
#endif
#endif
} expanded_SK;

typedef struct {
#if SNOVA_OPT == 5
	uint8_t _data[BYTES_PK];
#elif SNOVA_OPT >= 20 || SNOVA_OPT == 11
#if SNOVA_l == 5
#define RCT_JOG_NL (SNOVA_n * SNOVA_l)
#define RCT_JOG_VTL ((RCT_JOG_NL + 31) / 32)
#define RCT_JOG_L32 (RCT_JOG_VTL * 32)
	uint8_t _data[SNOVA_m1 * RCT_JOG_NL * RCT_JOG_L32 + SEED_LENGTH_PUBLIC + BYTES_PK_HASH +
	              SNOVA_o * SNOVA_alpha * (SNOVA_r2 + SNOVA_lr + 2 * SNOVA_l)];
#else
	uint8_t _data[SNOVA_m1 * SNOVA_n * SNOVA_n * SNOVA_l2 + SEED_LENGTH_PUBLIC + BYTES_PK_HASH +
	              SNOVA_o * SNOVA_alpha * (SNOVA_r2 + SNOVA_lr + 2 * SNOVA_l)];
#endif
#else
#if SNOVA_l == 2 && SNOVA_OPT != 0
	uint8_t P[SNOVA_m1 * SNOVA_n * (SNOVA_n + 1) * SNOVA_l2];
#else
	uint16_t P[SNOVA_m1 * SNOVA_n * SNOVA_n * SNOVA_l2];
#endif
#if !FIXED_ABQ || SNOVA_OPT == 0
	uint8_t Am[SNOVA_o * SNOVA_alpha * SNOVA_r2];
	uint8_t Bm[SNOVA_o * SNOVA_alpha * SNOVA_lr];
	uint8_t q1[SNOVA_o * SNOVA_alpha * SNOVA_l];
	uint8_t q2[SNOVA_o * SNOVA_alpha * SNOVA_l];
#endif
	uint8_t pk_seed[SEED_LENGTH_PUBLIC];
#if HASH_PK
	uint8_t pk_hash[BYTES_PK_HASH];
#endif
#endif
} expanded_PK;

#define PARAM_JOIN_(n, o, f) _##n##_##o##_##f
#define PARAM_JOIN(n, o, f) PARAM_JOIN_(n, o, f)
#define SNOVA_NAMESPACE(f) PARAM_JOIN(SNOVA_NAME, SNOVA_OPT_NAME, f)

int SNOVA_NAMESPACE(genkeys)(uint8_t *pk, uint8_t *sk, const uint8_t *seed);
int SNOVA_NAMESPACE(sk_expand)(expanded_SK *skx, const uint8_t *sk);
int SNOVA_NAMESPACE(sign)(const expanded_SK *skx, uint8_t *sig, const uint8_t *digest, const size_t len_digest,
                          const uint8_t *salt);
int SNOVA_NAMESPACE(pk_expand)(expanded_PK *pkx, const uint8_t *pk);
int SNOVA_NAMESPACE(verify)(const expanded_PK *pkx, const uint8_t *sig, const uint8_t *digest, const size_t len_digest);

/**
 * For the functions that clear the stack, see DEFINE_CLEAR_STACK in the implementations. The whole frame of such a function must
 * be cleared, as the function that handled the secrets may have left them anywhere in that part of the stack. Some implementations
 * align the array to 32 bytes, so its size is rounded up to a multiple of 32. The stack protector is disabled, as its canary would
 * be stored above the array. CLEAR_STACK_SAFETY adds 32 bytes to the size.
 *
 * The compiler may still leave unused bytes above the array, e.g. clang with -flto. These are not cleared. Clearing up to
 * __builtin_frame_address(0) is not safe: the function may save the registers of its caller in that part of its frame.
 */
#define CLEAR_STACK_SAFETY 32
#define CLEAR_STACK_SIZE(size) (((size) + CLEAR_STACK_SAFETY + 31) & ~(size_t)31)

#if defined(__has_attribute)
#if __has_attribute(no_stack_protector)
#define NO_STACK_PROTECTOR __attribute__((no_stack_protector))
#endif
#endif
#ifndef NO_STACK_PROTECTOR
#define NO_STACK_PROTECTOR
#endif

/**
 * Compiler extensions. GCC and clang (which also defines __GNUC__) get the extensions, MSVC gets its equivalents where these
 * exist, and other compilers get standard C.
 *
 * The constant time barriers (__asm__ statements) are defined in the implementations themselves, as ct_msan.sed rewrites them
 * there. For other compilers they use SNOVA_CT_ZERO: a volatile zero that the compiler cannot see through. This is weaker than
 * an empty asm statement, as it costs a memory load, and the protection against compiler-induced branches has only been
 * verified for GCC and clang.
 */
#if defined(__GNUC__)
#define SNOVA_ATTR_NOINLINE __attribute__((noinline))
#define SNOVA_FORCE_INLINE inline __attribute__((always_inline))
#define SNOVA_PRAGMA(x) _Pragma(#x)
#define SNOVA_UNROLL(n) SNOVA_PRAGMA(GCC unroll n)
#elif defined(_MSC_VER)
#define SNOVA_ATTR_NOINLINE __declspec(noinline)
#define SNOVA_FORCE_INLINE __forceinline
#define SNOVA_UNROLL(n)
#else
#define SNOVA_ATTR_NOINLINE
#define SNOVA_FORCE_INLINE inline
#define SNOVA_UNROLL(n)
#endif

#if !defined(__GNUC__)
static volatile unsigned char SNOVA_CT_ZERO = 0;
#endif

/**
 * Defines a function that clears the registers that are not preserved by a function call. These can still hold secrets, and may be
 * saved to the stack later. For example, the dynamic linker saves the vector registers when a library function is called for the
 * first time. Call this function before clearing the stack, as clearing the stack can also be the first call of memset.
 *
 * The asm statement prevents that the compiler removes the call. Requires GCC 11 or clang 15, other compilers do not clear the
 * registers. The attribute does not clear zmm16 - zmm31. It also does not clear the upper halves of ymm6 - ymm15 on Windows, where
 * a function call only preserves the lower halves, xmm6 - xmm15.
 */
#if defined(__AVX__) && defined(__GNUC__)
#define SNOVA_CLEAR_YMM_UPPER __builtin_ia32_vzeroupper();
#else
#define SNOVA_CLEAR_YMM_UPPER
#endif

#if defined(__AVX512F__) && defined(__GNUC__)
#define SNOVA_CLEAR_ZMM(n) __asm__ __volatile__("vpxord %%zmm" #n ", %%zmm" #n ", %%zmm" #n ::: "xmm" #n);
#define SNOVA_CLEAR_ZMM_HIGH                                                    \
	SNOVA_CLEAR_ZMM(16) SNOVA_CLEAR_ZMM(17) SNOVA_CLEAR_ZMM(18) SNOVA_CLEAR_ZMM(19) \
	SNOVA_CLEAR_ZMM(20) SNOVA_CLEAR_ZMM(21) SNOVA_CLEAR_ZMM(22) SNOVA_CLEAR_ZMM(23) \
	SNOVA_CLEAR_ZMM(24) SNOVA_CLEAR_ZMM(25) SNOVA_CLEAR_ZMM(26) SNOVA_CLEAR_ZMM(27) \
	SNOVA_CLEAR_ZMM(28) SNOVA_CLEAR_ZMM(29) SNOVA_CLEAR_ZMM(30) SNOVA_CLEAR_ZMM(31)
#else
#define SNOVA_CLEAR_ZMM_HIGH
#endif

#if defined(__has_attribute)
#if __has_attribute(zero_call_used_regs)
#define DEFINE_CLEAR_REGS(name)                                                                    \
	static SNOVA_ATTR_NOINLINE __attribute__((zero_call_used_regs("all"))) void name(void) {       \
		__asm__ __volatile__("");                                                                  \
		SNOVA_CLEAR_YMM_UPPER                                                                      \
		SNOVA_CLEAR_ZMM_HIGH                                                                       \
	}
#endif
#endif
#ifndef DEFINE_CLEAR_REGS
#define DEFINE_CLEAR_REGS(name) static inline void name(void) {}
#endif

#endif
