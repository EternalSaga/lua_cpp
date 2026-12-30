#!/usr/bin/env python3
"""weakdiff — 第十四张网：弱表（`__mode`）差分对拍（M6 波 1.5）。

**这张网的存在理由**：弱表的机器件（`allweak_`/`weak_`/`ephemeron_` 三条名单与
`clear_by_keys`/`clear_by_values`）从 M1 就写完了，`gc_tests` 的 T11-T17 也一直全绿
——因为它们直接 `set_mode` 喂字段。而**没有任何人写过那个字段**，于是 Lua 侧的弱表
从来没生效过：`closure.lua` 的 `while x[1] do 造垃圾 end` 在本侧两百万次不退出
（参考侧若干次之后退出）。这是 git:AGENTS.md §1.3"不可能失败的检查比没有检查更糟"的
一个标准样本：**机器件被测过 ≠ 接线存在**。

所以这张网的每条用例都必须**从 Lua 侧造元表**，判据是"整轮回收之后条目还剩几个"。
两侧同一份程序（`sides=1`：弱表没有位置参数要平移），预言机是参考。

分档：常规 / `--gc-gen`（分代是另一套生死判据：age + 屏障 + sweepgen，弱表在
分代下走的是 `traverse_table` 的同一分支，但清理时机不同）/ asan。

用法：weakdiff.py [--seeds=1] [--per=0] [--keep] [--slow-ok]
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

LOC = re.compile(r"^[^\x01:]*?:\d+: ")


def norm(line: str) -> str:
    """剥 ERR 字段里的位置前缀（两侧 chunkname 不同源）。"""
    parts = line.split(libdiff.SEP)
    for i, p in enumerate(parts):
        if p == "ERR" and i + 1 < len(parts):
            parts[i + 1] = LOC.sub("", parts[i + 1], count=1)
    return libdiff.SEP.join(parts)


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="weakdiff", gen="weakgen.py", sides=1,
        seeds_default="1-1", per_default=0,
        norm_ref=norm, norm_our=norm,
        budget_s=60))
