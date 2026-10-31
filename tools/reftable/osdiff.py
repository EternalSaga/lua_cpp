#!/usr/bin/env python3
"""osdiff — 第十二张网：os 库差分对拍（M6 第七批）。

**两侧程序只差 `SEL0` 一个字节**（0-based 方言 / 1-based 参考）。os 库没有
位置参数，所以不需要任何位置映射——但**渲染仍要数对返回个数**，而数个数用的是
`select`，它跟着索引基变。所以这一张网照 `mathgen` 的约定走 `sides=2` +
`SEL0`：两侧唯一不同的字节就是它。

用例侧在 `osgen.py`，那里写了四条"只比性质不比 value"的纪律
（clock / tmpname / execute / exit），以及每个函数钉的是哪条规格。

一个**必须记住的缺口**：`os.exit` 不进这张网——它会结束进程，比出来的是"谁先
退出"。它的两档语义（布尔 / 数字）用子进程覆盖，不以"网里没报错"当已验。

用法：osdiff.py [--seeds=…] [--per=…] [--keep] [--slow-ok]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传给 vmdriver。
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

ADDR = re.compile(r"0x[0-9a-fA-F]+")
LOC = re.compile(r"^[^\x01:]*?:\d+: ")


def norm(line: str) -> str:
    """归一化错误消息体：剥地址、剥 `chunkname:line: ` 前缀。

    两侧的 chunk 名都是驱动给的临时文件名，行号前缀也由各自的加载器加，
    留着比会把"文件名不同"报成差异。**只动 `X` 那一格**，别碰 `R` 的渲染
    （那里的字面量就是被测输出）。
    """
    parts = line.split(libdiff.SEP)
    tag = parts[1] if len(parts) > 1 else ""
    if tag == "X" and len(parts) > 2:
        parts[2] = ADDR.sub("ADDR", LOC.sub("", parts[2], count=1))
    return libdiff.SEP.join(parts)


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="osdiff", gen="osgen.py", sides=2,
        seeds_default="1-1", per_default=0,
        norm_ref=norm, norm_our=norm,
        budget_s=60))
