#!/usr/bin/env python3
"""strgen — 字符串位置 fuzz 用例生成（参考系 1-based，确定性）。

约束：j 非 n 时 i 必须非 n（省略位不得跳号）；**j 恒避开 0**——参考的
"j=0 表空区间"在方言里是"只取首字符"（ADR-0009 转换工具特判项，不在
机械映射面内，另由 num 侧方言用例覆盖）。
字符串含内嵌 NUL（hex 编码传输）；模式取子串/随机/空串/超长。
"""
import random


def gen(seed: int, n: int) -> list[str]:
    rnd = random.Random(seed)
    out = []
    POS = [str(x) for x in range(-9, 10)] + ["n"]        # i/init：0 映射干净
    POSJ = [x for x in POS if x != "0"]                  # j：0 是方言特判项

    def pos(j=False):
        return rnd.choice(POSJ if j else POS)

    def sgen() -> bytes:
        ln = rnd.randrange(0, 9)
        alpha = b"abcXY\x00\x01 "
        return bytes(rnd.choice(alpha) for _ in range(ln))

    for _ in range(n):
        s = sgen()
        op = rnd.choice("uubbf")
        if op in "ub":
            i = pos()
            if op == "u" and i == "n":
                i = "1"  # sub 的 i 必填（luaL_checkinteger），byte 可省
            j = pos(j=True)
            if j != "n" and i == "n":
                i = "1"  # 参考系默认 i=1（省略位不得跳号）
            if op == "b" and i == "0" and j == "n":
                i = "1"  # 已知方言分歧（quirk 消除）：参考 byte(s,0) 空区间
                # （j 默认取原始 i=0），方言 0=首字符返回 1 字节——见 DIALECT §2
            out.append(f"{op} {s.hex() or '-'} {i} {j}")
        elif op == "f":
            if s and rnd.random() < 0.5:
                a, b = sorted(rnd.sample(range(len(s) + 1), 2))
                p = s[a:b]
            else:
                p = sgen()
            init = rnd.choice(POS)
            out.append(f"f {s.hex() or '-'} {p.hex() or '-'} {init}")
    return out


if __name__ == "__main__":
    import argparse
    import sys
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=5)
    ap.add_argument("--n", type=int, default=800)
    a = ap.parse_args()
    sys.stdout.write("\n".join(gen(a.seed, a.n)) + "\n")
