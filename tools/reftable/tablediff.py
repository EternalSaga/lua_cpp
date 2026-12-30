#!/usr/bin/env python3
"""tablediff — 第十三张网：table 库差分对拍（M6 第八批）。

同一批用例生成**两份程序**（参考系 / 方言系），参考侧跑真 ltablib.c，本侧跑
`lua.libs` 的 tablilib，逐字节比对。形状与 matchdiff 不同、与 mathdiff 也不同：

  * matchdiff 是"同一份程序 + 两侧各自的位置实参映射"，映射发生在**生成期**；
  * mathdiff 是"同一份程序"（没有位置参数要平移）；
  * tablediff 是"同一份程序 + **全体整数键 −1**"，映射也在生成期，另外还有一处
    **输出期**映射：报错文案里的 `at index N` 与元方法日志里的键，是库**运行时**
    算出来的下标，靠驱动里的常量 `SH`（参考 0 / 方言 1）加回去。

    为什么不能像 matchdiff 那样在 Python 侧映射：那些下标出现在**错误消息字符串
    内部**，跑出来才知道是哪个数；在 Lua 侧用一个常量加回去，比在 Python 侧再写
    一遍正则映射少一处会腐烂的地方。

判据覆盖面（ADR-0012 §2 那张站点表逐行对应）：`#t` 当末下标用的 5 处、界检查的
无符号技巧、concat 的下标文案、pack.n 不平移、move 的方向与 `__eq` 次数、
sort 的**比较序列**（值对，天然与坐标系无关）与两条 invalid order function、
create 的容量闸门与 **lenhint**（`#table.create(N)` 是第一个能从 Lua 侧稳定
观察 hint 的入口）。

刻意不覆盖（都在 tablegen 的 docstring 与 ADR-0012 里记着）：整数键的 pairs
顺序（git:AGENTS.md §3）、n > 128 的 sort 随机主元（参考每进程随机）、键 minI（无方言
像）、两侧都撑不住的超大容量（内存口径差异）、**让出点**（比较器与元方法都是
纯函数；库回调该不该让出是一条跨库偏差，见 git:docs/长程计划-M6收尾与M8.md §7 债-2）。

**会报错的形状全部点名生成**（131 条必到用例）：matchgen 那条教训第二次应验——
"随手撒的形状常常只是不报错，而不是报错"，第一版 400 例里 `object length is not
an integer`、`table overflow`、`too many results to unpack` 一次都没走到。

用法：tablediff.py [--seeds=1-6] [--per=200] [--keep] [--slow-ok]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传给 vmdriver
     （`VMFLAGS="--gc-stress --inv-check=8"` 把它变成 GC 压力网——第七批证明了
      **只跑常规档会漏 use-after-free**）。
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

# 驱动里的 mapmsg 已经剥过前缀；这里再兜一道，防的是消息**内部**还嵌着位置
# （比如比较器自己 error 出来的串），两侧 chunkname 不同源。
LOC = re.compile(r"^[^\x01:]*?:\d+: ")


def norm(line: str) -> str:
    """只剥 `E`（错误消息）后面那个字段的位置前缀。"""
    parts = line.split(libdiff.SEP)
    for i, p in enumerate(parts):
        if p == "E" and i + 1 < len(parts):
            parts[i + 1] = LOC.sub("", parts[i + 1], count=1)
    return libdiff.SEP.join(parts)


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="tablediff", gen="tablegen.py", sides=2,
        seeds_default="1-6", per_default=200,
        norm_ref=norm, norm_our=norm,
        budget_s=120))
