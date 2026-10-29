#!/usr/bin/env python3
"""floatgen — 浮点 I/O 差分用例生成（确定性）。

f 用例（tostring float）：特殊位型（±0/inf/nan/次正规/DBL_MAX）+
%g 阈值带（1e-4/1e6/1e16/1e17，7g 读回成败分界）+ 指数扫描 + 随机位型。
i 用例（tostring int）：0/±1/±2^63 边界 + 随机位型。
p 用例（tonumber）：手写解析器全谱——空白/符号/十六进制（含回绕）/
溢出落浮点/inf-nan 拒绝（5.5 语义）/尾随垃圾/内嵌 NUL/长数字串/非 ASCII。
"""
import random
import struct

SPECIAL_F = [
    0x0000000000000000, 0x8000000000000000,  # ±0
    0x7FF0000000000000, 0xFFF0000000000000,  # ±inf
    0x7FF8000000000000, 0xFFF8000000000000, 0x7FF0000000000001,  # NaN 族
    0x000FFFFFFFFFFFFF, 0x0000000000000001,  # 次正规边界
    0x0010000000000000, 0x7FEFFFFFFFFFFFFF,  # 最小正规 / DBL_MAX
]
INTERESTING = [1/3, 0.1, 2.0**53, 1e15, 1e16, 1e17, 999999.9, 1e6, 1e-4,
               1e-5, 123456.75, 1e308, 1e-308, 3.14159265358979, 1e100,
               0.5, 100.0, -1234567890.0, 1e21, 123456789012345678901234567890.0,
               1234567.0, 12345678.0, 0.000123456, 1e-21, 2.5, 1e22]

SPECIAL_I = [0, 1, (1 << 64) - 1, (1 << 63) - 1, 1 << 63, 1 << 53,
             (1 << 63) - 10, 10**18, 2**62]

CURATED_P = [
    b"", b" ", b"  \t\n", b"1", b"-0", b"+1.5", b"1e", b"1e+", b".5", b"5.",
    b"0x1p3", b"-0x10", b"+0x10", b"0x", b"0Xab", b"inf", b"-inf", b"nan",
    b"NAN", b"Infinity", b"infinity", b"n", b"N.5", b"1_0", b" 42  ",
    b"\t7\n", b"1.5x", b"1e999", b"1e-999", b"1E5", b"9007199254740993",
    b"9223372036854775807", b"9223372036854775808", b"-9223372036854775808",
    b"-9223372036854775809", b"0x1.8p+1", b"1.2.3", b"e5", b"+-1", b"12 34",
    b"0xg", b"1e--2", b"00", b"007", b"0.0000001", b"1.e3", b"18446744073709551616",
    b"0xFFFFFFFFFFFFFFFFF", b"  0x10  ", b"\xef\xbb\xbf1", b"\xd9\xa3",  # BOM/阿拉伯-印度数字
    b"1e5 ", b" 1e5", b"0x_", b"0x1p", b"0x1p+", b"0x.8p2", b"1e0x5",
    b"9" * 25, b"1" + b"0" * 400, b"0." + b"1" * 30 + b"e-500",
]


def gen(seed: int, n_rand: int) -> list[str]:
    rnd = random.Random(seed)
    out = []

    def bits_of(x: float) -> int:
        return struct.unpack("<Q", struct.pack("<d", x))[0]

    for b in SPECIAL_F:
        out.append(f"f {b}")
    for x in INTERESTING:
        out.append(f"f {bits_of(x)}")
    for _ in range(n_rand):  # 均匀随机位型
        out.append(f"f {rnd.getrandbits(64)}")
    for _ in range(n_rand // 2):  # 指数扫描（含次正规与上溢带）
        e = rnd.randrange(0, 2048)
        m = rnd.getrandbits(52)
        out.append(f"f {(e << 52) | m}")
    for _ in range(n_rand // 2):  # 短十进制小数的位型（7g 读回成败带）
        x = rnd.randrange(-10**9, 10**9) / 10 ** rnd.randrange(0, 12)
        out.append(f"f {bits_of(x)}")

    for b in SPECIAL_I:
        out.append(f"i {b % (1 << 64)}")
    for _ in range(n_rand):
        out.append(f"i {rnd.getrandbits(64)}")

    pool = CURATED_P + [bytes(rnd.choice(
        b"0123456789.eExX+- \t\nabcdefnNinf_"
    ) for _ in range(rnd.randrange(0, 13))) for _ in range(n_rand)]
    for s in pool:
        out.append(f"p {s.hex() or '-'}")  # '-' 哨兵 = 空串（hex 为空行会被 sscanf 吞）
    return out


if __name__ == "__main__":
    import argparse
    import sys
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--n", type=int, default=400)
    a = ap.parse_args()
    sys.stdout.write("\n".join(gen(a.seed, a.n)) + "\n")
