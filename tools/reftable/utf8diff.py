#!/usr/bin/env python3
"""utf8diff — utf8 库差分对拍（第十四张网，M6 波 5）。

映射：**正数位置 −1、0 与负数不变**（输入侧，由生成器渲染）；输出侧靠角色标签
`p` 一律 +1 映回参考系（见 utf8gen.py 的注释：`utf8.len` 的同一个字段在成功/
失败两条分支里分别是计数与位置，按字段序号映射会算错）。

区间**保持闭**：`utf8.offset` 让出 (起, 止) 两个闭端点，`utf8.len`/`codepoint`
吃闭区间——`find` 的半开区间是刻意例外，不扩散到 utf8。

用法：utf8diff.py [--seeds=1-6] [--per=300] [--keep] [--slow-ok]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传给 vmdriver。
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

# 角色 p 的字段：位置（比对时 +1 映回参考系）。允许负号——utf8.codes 的初始
# 控制变量在方言里是 −1（参考是 0），它同样是"位置"。
POS_FIELD = re.compile(r"^p(-?\d+)$")


def norm(line: str) -> str:
    """把本侧的位置字段 +1 映回参考系；参考侧跑同一个函数（幂等：它没有 p 字段
    需要动——生成器已经把输入平移过了）。"""
    parts = line.split(libdiff.SEP)
    out = []
    for f in parts:
        m = POS_FIELD.match(f)
        out.append(f"p{int(m.group(1)) + 1}" if m else f)
    return libdiff.SEP.join(out)


def norm_ref(line: str) -> str:
    """参考侧只剥位置前缀与地址（消息体已由驱动剥过 chunk:line:）。"""
    return libdiff.default_norm(line)


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="utf8diff", gen="utf8gen.py", sides=2,
        seeds_default="1-6", per_default=300,
        norm_ref=norm_ref, norm_our=norm,
        budget_s=90))
