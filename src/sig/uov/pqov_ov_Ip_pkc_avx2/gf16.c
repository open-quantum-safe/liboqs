// SPDX-License-Identifier: CC0 OR Apache-2.0
/// @file gf16.c
/// @brief The volatile global behind the non-asm value barrier of gf16.h.
///

#include "gf16.h"

#if !defined(PQOV_USE_ASM_VALUE_BARRIER)

// Defined here, not in gf16.h, so no caller can see the value.  A compiler may
// never drop a volatile load, so it cannot fold the XOR away.
volatile uint64_t pqov_ct_opt_blocker_u64 = 0;

#endif
