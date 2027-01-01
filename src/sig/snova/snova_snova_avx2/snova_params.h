/**
 * SNOVA parameters [v, o, q, l, r, m1] of the recommended parameter sets
 *
 * Select a set by defining SNOVA_NAME, e.g. -DSNOVA_NAME=SNOVA_I_B or make PARAM=SNOVA_I_B.
 * The public key is expanded with AES-CTR if the name ends in _AES, and with SHAKE otherwise.
 */

#ifndef SNOVA_NAME
#define SNOVA_NAME SNOVA_I_S_AES
#endif

// The preprocessor can only compare numbers, so temporarily number the names. An unknown name evaluates to 0.
#define SNOVA_I_K 1
#define SNOVA_I_B 2
#define SNOVA_I_S 3
#define SNOVA_III_K 4
#define SNOVA_III_B 5
#define SNOVA_III_S 6
#define SNOVA_V_K 7
#define SNOVA_V_B 8
#define SNOVA_V_S 9
#define SNOVA_I_K_AES 101
#define SNOVA_I_B_AES 102
#define SNOVA_I_S_AES 103
#define SNOVA_III_K_AES 104
#define SNOVA_III_B_AES 105
#define SNOVA_III_S_AES 106
#define SNOVA_V_K_AES 107
#define SNOVA_V_B_AES 108
#define SNOVA_V_S_AES 109

#if SNOVA_NAME > 100
#ifndef AESCTR
#define AESCTR
#endif
#endif

#if SNOVA_NAME % 100 == 1 // SNOVA_I_K
#define SNOVA_v 29
#define SNOVA_o 3
#define SNOVA_l 4
#define SNOVA_r 8
#define SNOVA_m1 5
#elif SNOVA_NAME % 100 == 2 // SNOVA_I_B
#define SNOVA_v 27
#define SNOVA_o 4
#define SNOVA_l 4
#define SNOVA_r 6
#define SNOVA_m1 5
#elif SNOVA_NAME % 100 == 3 // SNOVA_I_S
#define SNOVA_v 27
#define SNOVA_o 5
#define SNOVA_l 4
#define SNOVA_r 4
#define SNOVA_m1 5
#elif SNOVA_NAME % 100 == 4 // SNOVA_III_K
#define SNOVA_v 38
#define SNOVA_o 4
#define SNOVA_l 4
#define SNOVA_r 8
#define SNOVA_m1 7
#elif SNOVA_NAME % 100 == 5 // SNOVA_III_B
#define SNOVA_v 38
#define SNOVA_o 5
#define SNOVA_l 4
#define SNOVA_r 6
#define SNOVA_m1 7
#elif SNOVA_NAME % 100 == 6 // SNOVA_III_S
#define SNOVA_v 38
#define SNOVA_o 6
#define SNOVA_l 4
#define SNOVA_r 5
#define SNOVA_m1 7
#elif SNOVA_NAME % 100 == 7 // SNOVA_V_K
#define SNOVA_v 40
#define SNOVA_o 4
#define SNOVA_l 5
#define SNOVA_r 8
#define SNOVA_m1 6
#elif SNOVA_NAME % 100 == 8 // SNOVA_V_B
#define SNOVA_v 40
#define SNOVA_o 5
#define SNOVA_l 5
#define SNOVA_r 6
#define SNOVA_m1 6
#elif SNOVA_NAME % 100 == 9 // SNOVA_V_S
#define SNOVA_v 40
#define SNOVA_o 6
#define SNOVA_l 5
#define SNOVA_r 5
#define SNOVA_m1 6
#else
#error "Unknown SNOVA_NAME"
// Compilers continue after #error, but a missing include file is fatal
#include "unknown_SNOVA_NAME"
#endif

#define SNOVA_q 16

// SNOVA_NAME is also used in function and file names, where it must not be replaced by a number
#undef SNOVA_I_K
#undef SNOVA_I_K_AES
#undef SNOVA_I_B
#undef SNOVA_I_B_AES
#undef SNOVA_I_S
#undef SNOVA_I_S_AES
#undef SNOVA_III_K
#undef SNOVA_III_K_AES
#undef SNOVA_III_B
#undef SNOVA_III_B_AES
#undef SNOVA_III_S
#undef SNOVA_III_S_AES
#undef SNOVA_V_K
#undef SNOVA_V_K_AES
#undef SNOVA_V_B
#undef SNOVA_V_B_AES
#undef SNOVA_V_S
#undef SNOVA_V_S_AES
