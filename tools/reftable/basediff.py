#!/usr/bin/env python3
"""basediff — 第十五张网：base 缺口的差分对拍（M6 波 1-A）。

现在覆盖 `tonumber` 与 `warn`；`require`/`package` 落地后往 `basegen.py` 里加，
不再另开网。两侧同一份程序（`sides=1`：这些函数没有位置参数）。

判据覆盖面（`basegen.py` 的 docstring 里有每条的来源）：
  * `tonumber` 标准档 = `lua_stringtonumber` 的"整串吃完"判据（`"3\\0"` 不是数字）；
  * 带 base 档 = `b_str2int` 的**回绕**（`"99999999999999999999"` 不报错）、
    两端空格、显式 base **不认** `0x` 前缀；
  * 失败返回 **nil 且只有一个值**（`luaL_pushfail`），不是返回 0 个值；
  * 检查顺序 `checkinteger(2) → checktype(1,STRING) → 范围`（三条文案各不相同）；
  * `warn` 的"先查完全部实参再合成"（数字可以、nil/布尔/表报错）。

用法：basediff.py [--seeds=1] [--per=0] [--keep] [--slow-ok]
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
        name="basediff", gen="basegen.py", sides=1,
        seeds_default="1-1", per_default=0,
        norm_ref=norm, norm_our=norm,
        budget_s=60))
