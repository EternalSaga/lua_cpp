#!/usr/bin/env python3
"""matchdiff — 第十张网：模式匹配器差分对拍（M6 第五批）。

同一批用例生成两份程序（参考侧发原始位置实参、本侧发**映射后**的位置实参，两侧
必须指到同一个字符），参考侧跑**真 `string.find/match/gmatch/gsub`**，本侧跑
`lua.str` 的匹配器 + `lua.libs` 的胶水，逐字节比对。位置按机械映射换算：

    输入 init：p>0 → p-1；p<=0 原样（ADR-0009 站点 #1，与 strdiff 同一对）
    find 起点：本侧 +1 == 参考（方言去掉了那个 +1）
    find 终点：数值相同（参考的 1-based 闭区间端点 == 方言的半开区间尾端点）
    位置捕获 `()`：本侧 +1 == 参考（站点 #718）
    文本捕获 / gsub 结果 / 错误消息：原样比

**为什么专门一张网**：匹配器是一台带回溯的状态机，ADR-0009 剩下的两个出口站点
（#718、#814/815）都在它身上；PLAN §4 明确"必须配一张专门的差分网才敢下手"。
strdiff 只覆盖非匹配器面。

**语料是"一个大程序"**（几千个常量 + 若干嵌套函数），不是很多小程序：加载期的
分代周期只有大程序才踩得进去——加载期屏障那条真 bug 正是这个形状先抓到的
（git:AGENTS.md §2 的网表里专门标了这条，别拿小程序替代）。

用法：matchdiff.py [--seeds=1-6] [--per=400] [--keep] [--slow-ok]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传给 vmdriver
     （`VMFLAGS=--gc-stress` 就把这张网变成 GC 压力网）。
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

SEP = libdiff.SEP
# 错误消息的 chunk:line: 前缀（两侧 chunkname 不同、行号差 1，剥掉再比）
LOC = re.compile(r"^[^\x01:]*?:\d+: ")


def _map_line(parts: list[str], bump: bool) -> str:
    """常规行是 `<编号> <标签> ...`；gmatch 中途报错的那条续行没有编号
    （它挂在上一条 G/C 之后），标签就在 parts[0]。两种都要认。"""
    if parts[0] == "X":  # 续行：X SEP msg SEP
        if len(parts) > 1:
            parts[1] = LOC.sub("", parts[1], count=1)
        return SEP.join(parts)
    tag = parts[1] if len(parts) > 1 else ""
    if bump and tag == "F" and len(parts) > 3 and parts[2] != "-":
        parts[2] = str(int(parts[2]) + 1)  # 起点：方言 0-based → 参考 1-based
    if tag == "X" and len(parts) > 2:
        parts[2] = LOC.sub("", parts[2], count=1)
        return SEP.join(parts)
    for i, p in enumerate(parts):
        # 位置捕获：'p' 后面那个字段是位置数字（find 的两个位置是纯数字字段，
        # 上面已经处理，不会走到这里）
        if bump and p == "p" and i + 1 < len(parts):
            try:
                parts[i + 1] = str(int(parts[i + 1]) + 1)
            except ValueError:
                pass
    return SEP.join(parts)


def map_our(line: str) -> str:
    """本侧（方言）输出 → 参考系，逐字段机械映射。"""
    return _map_line(line.split(SEP), bump=True)


def strip_ref(line: str) -> str:
    """参考侧只做一件事：剥错误消息的 chunk:line: 前缀（无需映射）。"""
    return _map_line(line.split(SEP), bump=False)


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="matchdiff", gen="matchgen.py", sides=2,
        seeds_default="1-6", per_default=400,
        norm_ref=strip_ref, norm_our=map_our,
        budget_s=180))
