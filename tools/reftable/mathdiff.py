#!/usr/bin/env python3
"""mathdiff — 第十一张网：math 库差分对拍（M6 第六批）。

同一批用例生成两份程序（两侧只差 `SEL0`：`select` 的首个下标参考 1 / 方言 0），
参考跑真 math 库，本侧跑 `lua.libs` 的 mathlib，逐字节比对输出。**没有位置映射**：
math 库一个位置参数都没有，所以 matchdiff 那套"起点 +1 / 尾端点不动"在这里没有
对象——这也是官方 `math.lua` 的表达式能原样重放的原因。

**随机数不比值**（git:AGENTS.md §7 的决策）：`math.random`/`randomseed` 走"性质档"
（返回个数、类型、区间、重播、逐位均衡），错误消息照比。

用法：mathdiff.py [--seeds=1-6] [--per=400] [--official=200] [--keep] [--slow-ok]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传给 vmdriver
     （`VMFLAGS=--gc-gen` 就把这张网变成分代语料——上一批的加载期屏障正是
      这种档抓出来的，别只跑常规档）。
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

ADDR = re.compile(r"0x[0-9a-fA-F]+")
LOC = re.compile(r"^[^\x01:]*?:\d+: ")


def norm(line: str) -> str:
    """只归一化 `X` 标签后面的那个字段（错误消息体）。

    兜底剥地址：万一某条消息里带了对象地址，两侧必然不同。
    """
    parts = line.split(libdiff.SEP)
    tag = parts[1] if len(parts) > 1 else ""
    if tag == "X" and len(parts) > 2:
        parts[2] = ADDR.sub("ADDR", LOC.sub("", parts[2], count=1))
    return libdiff.SEP.join(parts)


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="mathdiff", gen="mathgen.py", sides=2,
        seeds_default="1-6", per_default=400,
        norm_ref=norm, norm_our=norm,
        extra_defaults={"official": 200},
        gen_extra=lambda seed, n, side, extra: ["--official", str(extra["official"])],
        budget_s=120))
