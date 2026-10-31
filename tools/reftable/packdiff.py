#!/usr/bin/env python3
"""packdiff — string.pack/packsize/unpack 差分对拍（第十五张网，M6 波 5）。

映射只有一条：`string.unpack` 的第三个实参与它返回的"下一位置"是 0-based 偏移
（各比参考少一），其余全部两侧同值。见 packgen.py 顶部的分支清单。

用法：packdiff.py [--seeds=1-6] [--per=400] [--keep] [--slow-ok]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传给 vmdriver。
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

POS_FIELD = re.compile(r"^p(-?\d+)$")


def norm(line: str) -> str:
    """本侧的位置字段 +1 映回参考系（角色 p 只出现在 unpack 的末位）。"""
    out = []
    for f in line.split(libdiff.SEP):
        m = POS_FIELD.match(f)
        out.append(f"p{int(m.group(1)) + 1}" if m else f)
    return libdiff.SEP.join(out)


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="packdiff", gen="packgen.py", sides=2,
        seeds_default="1-6", per_default=400,
        norm_ref=libdiff.default_norm, norm_our=norm,
        budget_s=120))
