#!/usr/bin/env python3
"""opgen — 差分 harness 的操作日志生成器（确定性：同 --seed 同日志）。

模式（对拍协议见 refdriver.c 头注释 / ADR-0009）：
  order : 只用串/bool/非整浮点键——方言平移不触碰其哈希，跨侧逐字节可比；
  mixed : 加整数键（含负数与大数）——只对拍 len/成员/取值（k→k-1 映射）。
整数键刻意密集于数组边界带（-3..12）并高比例删除，专打 rehash/computesizes。
"""
import argparse
import random


def gen(seed: int, nops: int, mode: str) -> list[str]:
    rnd = random.Random(seed)
    strs = [f"s{i}" for i in range(14)] + ["", "x" * 40, "y" * 41]  # 短/边界/长串
    bools = ["b:0", "b:1"]
    floats = ["f:0x1.8p+0", "f:0x1.4p+0", "f:-0x1.aaaaaaaaaaaabp+1",
              "f:0x1.fffffffffffffp+1023"]  # 全为非整浮点（0.5 型整数 float 会归一为 int 键）
    ints = [str(i) for i in range(-3, 13)] + ["100", "1000", "-97"]
    keys = ([f"s:{s}" for s in strs] + bools + floats)
    if mode == "mixed":
        keys += [f"i:{i}" for i in ints]
    vals = [f"s:{s}" for s in strs] + bools + [f"i:{i}" for i in ints] + ["n"]

    out = ["new"]
    for _ in range(nops):
        r = rnd.random()
        if r < 0.50:
            out.append(f"s {rnd.choice(keys)} {rnd.choice(vals)}")
        elif r < 0.60:
            out.append(f"g {rnd.choice(keys)}")
        elif r < 0.74:
            out.append("pairs")
        elif r < 0.86:
            out.append("len")
        elif r < 0.90:
            out.append("new")  # 重置，制造多代小表（rehash 起点多样）
        else:
            out.append(f"s {rnd.choice(keys)} n")  # 定向删除（洞）
    return out


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, required=True)
    ap.add_argument("--nops", type=int, default=140)
    ap.add_argument("--mode", choices=["order", "mixed"], default="order")
    a = ap.parse_args()
    print("\n".join(gen(a.seed, a.nops, a.mode)))
