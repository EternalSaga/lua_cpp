#!/usr/bin/env python3
"""dbggen.py —— 给 debug 内省网写语料（dbgdiff.py 的生成器）。

**语料是一份静态程序**（`dbgprobe.lua`），本脚本只做一件事：把索引基 `IDX`
按侧填好。参考侧是 1，本侧是 0——这一处替换就是 M8 转换器要做的机械平移
（DIALECT §3"debug.getlocal/setlocal 变量索引 0-based"，本网把上值索引也
归进同一族，见 DIALECT 的那一行）。

**为什么语料是静态的**：debug 库的判据面是"给定程序 → 给定文本"，没有随机
维度；随机化只会让失败不可复现。种子在这里的唯一作用是配合 `VMFLAGS` 换档
（`--gc-stress` / `--gc-gen` / asan 跑同一份程序，压的是不同的 GC 时机）。
"""
import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
CORPUS = os.path.join(HERE, "dbgprobe.lua")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--side", default="our", choices=["ref", "our"])
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=0)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    src = open(CORPUS, encoding="utf-8").read()
    idx = 1 if a.side == "ref" else 0
    marker = "local IDX = "
    head, _, tail = src.partition(marker)
    assert tail, "语料里找不到 `local IDX = `（生成器与语料脱钩了）"
    # 只换数字，保留后面的注释
    num_len = len(tail) - len(tail.lstrip("0123456789"))
    assert num_len, repr(tail[:12])
    src = head + marker + str(idx) + tail[num_len:]
    open(a.out, "w", encoding="utf-8").write(src)
    return 0


if __name__ == "__main__":
    sys.exit(main())
