# SPDX-License-Identifier: MIT
"""Emit fixed register pairs and Montgomery twiddles in native coefficient order."""
from pathlib import Path


def center(x, q):
    return (x + q // 2) % q - q // 2


def roots(q, root, width, depth):
    return [center(pow(root, int(f"{i:0{depth}b}"[::-1], 2), q) << width, q)
            for i in range(1 << depth)]


def number(bits, value):
    return sum(((value >> i) & 1) << bit for i, bit in enumerate(reversed(bits)))


def pairs(reg, bit):
    step = 1 << reg[::-1].index(bit)
    return [(i, i + step) for i in range(1 << len(reg)) if not i & step]


def emit(name, q, root, width, depth, reg, lane, moves, halves):
    table, lines = {}, []
    twiddles = roots(q, root, width, depth)
    rinv = pow(q, -1, 1 << width)

    def layer(bit, vectors, offsets):
        lines.append(f"  /* len = {1 << bit} */")
        for lo, hi in pairs(vectors, bit):
            idx = [(128 + pos // 2) >> bit for pos in offsets(lo)]
            z = tuple(twiddles[i] for i in idx)
            num = table.setdefault(z, len(table))
            lines.append(f"  {name}_bfly(&a[{lo}], &a[{hi}], {name}_w[{num}]);")

    if halves:
        layer(7, [7], lambda _: [0] * 8)
        lines[1] = lines[1].replace("&a[0], &a[1]", "&lo, &hi")
        lines.insert(0, "  for(int i = 0; i < 128; i += 8) {\n"
                        "    vec lo = widen(r + i), hi = widen(r + i + 128);")
        lines.append("    narrow(r + i, lo);\n    narrow(r + i + 128, hi);\n  }")
    for base in range(0, 256, 128 if halves else 256):
        if halves:
            # Commit the previous stage to r instead of spilling live vectors.
            lines.append('  __asm__ volatile("" ::: "memory");')
        regs, lanes = list(reg), list(lane)
        n = 1 << len(regs)
        stride = 1 << len(lanes)
        load, store = ("widen", "narrow") if halves else ("load", "put")
        for i in range(n):
            lines.append(f"  a[{i}] = {load}(r + {base + stride * i});")
        for bit in range(6 if halves else 7, 7 - depth, -1):
            layer(bit, regs, lambda i: [base + number(regs, i) + number(lanes, j)
                                         for j in range(stride)])
            if bit in moves:
                out, order, op = moves[bit]
                into, = set(lanes) - set(order)
                assert set(order) - set(lanes) == {out}
                for i, j in pairs(regs, out):
                    lines.append(f"  {op}(&a[{i}], &a[{j}]);")
                regs[regs.index(out)] = into
                lanes = order
        assert regs + lanes == ([6, 2, 1, 0, 5, 4, 3] if halves else
                                [7, 2, 1, 0, 6, 5, 4, 3])
        for i in range(n):
            lines.append(f"  {store}(r + {base + stride * i}, a[{i}]);")
    ctype = "int64_t" if halves else "int16_t"
    data = [f"_Alignas(64) static const {ctype} {name}_w[][2][{stride}] = {{"]
    for zs in table:
        data.append("  {{" + ", ".join(map(str, zs)) + "},")
        data.append("   {" + ", ".join(str(center(z * rinv, 1 << width)) for z in zs) + "}},")
    Path(f"{name}_w.h").write_text("\n".join(data) + "\n};\n")
    Path(f"{name}.inc").write_text("\n".join(lines) + "\n")


if __name__ == "__main__":
    emit("kem", 3329, 17, 16, 7, [7, 6, 5], [4, 3, 2, 1, 0], {
        6: (6, [6, 3, 2, 1, 0], "halves"),
        5: (5, [5, 6, 2, 1, 0], "quarters"),
        4: (4, [5, 6, 4, 1, 0], "interleave"),
        3: (3, [0, 6, 5, 4, 3], "kem_finish"),
    }, False)
    emit("dsa", 8380417, 1753, 32, 8, [6, 5, 4, 3], [2, 1, 0], {
        5: (5, [5, 1, 0], "halves"),
        4: (4, [5, 4, 0], "dsa_middle"),
        3: (3, [5, 4, 3], "interleave"),
    }, True)
