// SPDX-License-Identifier: MIT

#include "pqc_avx512.h"
#include "../common/x86_64_helpers.h"

static int detect_avx512(void) {
	cpuid_out regs;
	cpuid(&regs, 0);
	if (regs.eax < 7) {
		return 0;
	}
	cpuid(&regs, 1);
	/* XSAVE, OSXSAVE and AVX must precede XGETBV. */
	if (!has_mask(regs.ecx, (1U << 26) | (1U << 27) | (1U << 28)) ||
	    !has_mask(xgetbv_eax(0), MASK_XMM | MASK_YMM | MASK_MASKREG | MASK_ZMM0_15 | MASK_ZMM16_31)) {
		return 0;
	}
	cpuid(&regs, 7);
	/* F, BW, VL and VBMI, VBMI2, BITALG. */
	return has_mask(regs.ebx, (1U << 16) | (1U << 30) | (1U << 31)) &&
	       has_mask(regs.ecx, (1U << 1) | (1U << 6) | (1U << 12));
}

int OQS_pqc_avx512_supported(void) {
	static int cached = -1;
	int supported = __atomic_load_n(&cached, __ATOMIC_RELAXED);
	if (supported < 0) {
		supported = detect_avx512();
		__atomic_store_n(&cached, supported, __ATOMIC_RELAXED);
	}
	return supported;
}
