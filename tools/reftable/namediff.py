#!/usr/bin/env python3
"""namediff — 第十二张网：报错消息里的**函数名**差分对拍（M6 第七批）。

对像不是某个库，而是 `luaL_argerror` 那条"名字从调用点推出来"的解析链：
`luaL_argerror → lua_getinfo("n") → getfuncname`（回溯调用者字节码：CALL 的 A
寄存器怎么来的）`→ pushglobalfuncname`（到 loaded 里搜函数对象，拼点号名）
`→ "?"`。

语料是**"调用形式 × 触发器"的矩阵**（点号 / 局部别名 / 上值 / 表字段 / 动态键 /
括号 / 尾调用 / pcall / 冒号 / `__call` 转发 / 14 个元方法 / 泛型 for / 调用 nil /
缺席实参 / nil 错误对象），**每格都写成字面量 Lua**——统一走一个 helper 的话名字
全成了它的形参名，网等于没测（第七批的教训，写进 namegen 的注释）。

两侧跑**同一份程序**（`sides=1`：这里没有位置参数要平移），比对前剥
`chunk:line: ` 与地址。别名场景刻意不进网：两侧都靠遍历 loaded 的哈希序，建表
历史不同就不保证同序，写进去只会得到一条追不动的噪声（git:AGENTS.md §7）。

它同时是"缺席实参文案"（`arg_at` 那一族）与 `ipairs` 走不走 `__index` 的判据网；
上线第一天抓出三条既有偏差。

用法：namediff.py [--seeds=1-6] [--per=200] [--keep] [--slow-ok]
环境：LUACPP_BUILD / VMFLAGS（`VMFLAGS="--gc-stress --inv-check=8"` 让名字解析
     走一遍 GC 压力档——第七批那条 xpcall msgh 的 use-after-free 就是这么抓到的）。
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

ADDR = re.compile(r"0x[0-9a-fA-F]+")
LOC = re.compile(r"^[^\x01:]*?:\d+: ")


def norm(line: str) -> str:
    """只归一化**最后一个字段**：前面的字段是编号与标签，不该被剥。

    （libdiff 的默认判据是整行剥，这里不行——消息体在最后一个字段里。）
    """
    parts = line.split(libdiff.SEP)
    if len(parts) > 1:
        parts[-1] = ADDR.sub("ADDR", LOC.sub("", parts[-1], count=1))
    return libdiff.SEP.join(parts)


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="namediff", gen="namegen.py", sides=1,
        seeds_default="1-6", per_default=200,
        norm_ref=norm, norm_our=norm,
        budget_s=60))
