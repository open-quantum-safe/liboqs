/*
 * v20probe: is this a machine where the glibc memchr bug applies?
 *
 * Under the ppc64le ELFv2 ABI, vector registers v20-v31 are callee-saved: a
 * function that uses one must restore it before returning. glibc 2.39's
 * POWER10 memchr uses v20 without restoring it (glibc BZ #33059). glibc only
 * selects that memchr on CPUs implementing Power ISA 3.1 (POWER10 or newer).
 *
 * The probe puts a known pattern in v20, calls a function, and checks
 * whether the pattern survived. Two controls show the method is sound: a
 * function that deliberately zeroes v20 must be caught, and an ordinary C
 * function must not be.
 *
 * Exit status 0 means the bug applies here: the CPU implements ISA 3.1, both
 * controls behave as expected, and libc's memchr does not preserve v20.
 *
 * Build: gcc -O1 -mcpu=power8 v20probe.c -o v20probe
 */
#include <gnu/libc-version.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>

#ifndef PPC_FEATURE2_ARCH_3_1
#define PPC_FEATURE2_ARCH_3_1 0x00040000 /* Power ISA 3.1, i.e. POWER10+ */
#endif

typedef void *(*search_fn)(const void *s, int c, size_t n);

/* Control: breaks the ABI the same way the glibc bug does. */
void *zeroes_v20(const void *s, int c, size_t n);
__asm__(".text\n"
        ".globl zeroes_v20\n"
        ".type zeroes_v20, @function\n"
        "zeroes_v20:\n"
        "  vspltisb 20, 0\n"
        "  li 3, 0\n"
        "  blr\n"
        ".size zeroes_v20, .-zeroes_v20\n");

/* Control: an ordinary function compiled by gcc. */
__attribute__((noinline)) static void *plain_c(const void *s, int c, size_t n)
{
    const unsigned char *p = s;
    for (size_t i = 0; i < n; i++)
        if (p[i] == (unsigned char)c) return (void *)(p + i);
    return NULL;
}

/* 1 if v20 holds the same value after calling fn as before. */
static int keeps_v20(search_fn volatile fn)
{
    static const uint8_t pattern[16] __attribute__((aligned(16))) = {
        0xa5, 0x5a, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
        0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    static uint8_t after[16] __attribute__((aligned(16)));
    static char buf[4096];
    void *volatile r;

    memset(buf, 'a', sizeof buf);
    buf[sizeof buf - 1] = 'b';
    __asm__ volatile("lvx 20, 0, %0" : : "r"(pattern) : "v20");
    r = fn(buf, 'b', sizeof buf); /* volatile pointer: a real call */
    __asm__ volatile("stvx 20, 0, %0" : : "r"(after) : "memory");
    (void)r;
    return memcmp(pattern, after, 16) == 0;
}

static int show(const char *what, int expected, int actual)
{
    printf("  %-48s expected %-3s  got %-3s  %s\n", what, expected ? "yes" : "no",
           actual ? "yes" : "no", expected == actual ? "OK" : "UNEXPECTED");
    return expected == actual;
}

int main(void)
{
    int isa31 = (getauxval(AT_HWCAP2) & PPC_FEATURE2_ARCH_3_1) != 0;
    int ok = 1;

    printf("glibc version: %s\n\n", gnu_get_libc_version());
    ok &= show("CPU implements Power ISA 3.1 (POWER10+)?", 1, isa31);
    ok &= show("control: v20 kept by a function that zeroes it?", 0, keeps_v20(zeroes_v20));
    ok &= show("control: v20 kept by an ordinary C function?", 1, keeps_v20(plain_c));
    ok &= show("v20 kept by this system's memchr?", 0, keeps_v20(memchr));

    printf("\n%s\n", ok ? "RESULT: the glibc memchr bug applies on this machine."
                        : "RESULT: this machine does not match the expected environment.");
    return ok ? 0 : 1;
}
