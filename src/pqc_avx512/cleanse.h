// SPDX-License-Identifier: MIT

#ifndef OQS_PQC_AVX512_CLEANSE_H
#define OQS_PQC_AVX512_CLEANSE_H

/* vzeroupper leaves the low lanes and all of zmm16..31 intact. */
static inline __attribute__((always_inline)) void clear_zmm(void) {
	__asm__ volatile(
	    ".irp i,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n\t"
	    "vpxord %%zmm\\i, %%zmm\\i, %%zmm\\i\n\t"
	    ".endr\n\t"
	    "vzeroupper"
	    :
	    :
	    : "memory", "zmm0", "zmm1", "zmm2", "zmm3", "zmm4", "zmm5", "zmm6", "zmm7",
	      "zmm8", "zmm9", "zmm10", "zmm11", "zmm12", "zmm13", "zmm14", "zmm15",
	      "zmm16", "zmm17", "zmm18", "zmm19", "zmm20", "zmm21", "zmm22", "zmm23",
	      "zmm24", "zmm25", "zmm26", "zmm27", "zmm28", "zmm29", "zmm30", "zmm31");
}

#endif
