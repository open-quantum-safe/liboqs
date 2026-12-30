# SPDX-License-Identifier: MIT
"""Schedule the 24 rounds of Keccak-f[1600] for eight independent states."""
from pathlib import Path


ROT = (0, 1, 62, 28, 27, 36, 44, 6, 55, 20, 3, 10, 43, 25, 39,
       41, 45, 15, 21, 8, 18, 2, 61, 56, 14)


def code():
    yield "#include <cet.h>"
    yield ".text"
    yield ".globl OQS_pqc_avx512_keccak8"
    yield ".hidden OQS_pqc_avx512_keccak8"
    yield ".type OQS_pqc_avx512_keccak8,@function"
    yield ".p2align 6"
    yield "OQS_pqc_avx512_keccak8:"
    yield "endbr64"
    a = list(range(25))
    for i in range(25):
        yield f"vmovdqu64 {64*i}(%rdi), %zmm{i}"
    for rnd in range(24):
        # Theta: keep the five parities live until the last column.
        for x in range(5):
            yield f"vmovdqa64 %zmm{a[x]}, %zmm{25+x}"
            for j in (5, 15):
                yield f"vpternlogq $0x96, %zmm{a[x+j]}, %zmm{a[x+j+5]}, %zmm{25+x}"
        b = [None] * 25
        for x in range(5):
            yield f"vprolq $1, %zmm{25+(x+1)%5}, %zmm30"
            for y in range(5):
                i = x + 5*y
                yield f"vpternlogq $0x96, %zmm{25+(x+4)%5}, %zmm30, %zmm{a[i]}"
                if ROT[i]:
                    yield f"vprolq ${ROT[i]}, %zmm{a[i]}, %zmm{a[i]}"
                b[y + 5*((2*x+3*y) % 5)] = a[i]
        # Pi is just a register renaming; Chi needs two saved lanes per row.
        a = b
        for j in range(0, 25, 5):
            row = a[j:j+5] + [25, 26]
            yield f"vmovdqa64 %zmm{row[0]}, %zmm25"
            yield f"vmovdqa64 %zmm{row[1]}, %zmm26"
            for k in range(5):
                yield f"vpternlogq $0xd2, %zmm{row[k+2]}, %zmm{row[k+1]}, %zmm{row[k]}"
        yield f"vpxorq {8*rnd}(%rsi){{1to8}}, %zmm0, %zmm0"
    assert a == list(range(25))
    for i in range(25):
        yield f"vmovdqu64 %zmm{i}, {64*i}(%rdi)"
    for i in range(32):
        yield f"vpxord %zmm{i}, %zmm{i}, %zmm{i}"
    yield "vzeroupper"
    yield "ret"
    yield ".size OQS_pqc_avx512_keccak8,.-OQS_pqc_avx512_keccak8"
    yield '.section .note.GNU-stack,"",@progbits'


if __name__ == "__main__":
    Path("keccak8.S").write_text("\n".join(code()) + "\n")
