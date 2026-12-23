#include <stdint.h>
#include <oqs/common.h>
#include <oqs/sha2.h>
#include <oqs/rand.h>
#include "sntrup761.h"

#ifdef OQS_ENABLE_KEM_NTRUPRIME
#define USE_SNTRUP761X25519
#endif

/*
 * crypto_declassify marks a value as safe to make public. Upstream (OpenSSH)
 * defines it as a no-op; in constant-time test builds, forward it to the
 * active checker so the declassification in KeyGen is visible to the tool.
 */
#if defined(OQS_ENABLE_TEST_CONSTANT_TIME_VALGRIND)
#include <valgrind/memcheck.h>
#define crypto_declassify(x, y) VALGRIND_MAKE_MEM_DEFINED((x), (y))
#elif defined(OQS_ENABLE_TEST_CONSTANT_TIME_MEMSAN)
#include <sanitizer/msan_interface.h>
#define crypto_declassify(x, y) __msan_unpoison((x), (y))
#else
#define crypto_declassify(x, y) do {} while (0)
#endif

#ifdef _MSC_VER
/* for alloca stack allocation of variable length arrays */
#include <malloc.h>
#define alloca _alloca
/* drop attributes on MSVC */
#define __attribute__(x)
#elif !defined(alloca)
#define alloca __builtin_alloca
#endif
