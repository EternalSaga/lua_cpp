#!/usr/bin/env python3
"""dbgdiff.py —— debug 库内省面的差分网（M6 波 2a）。

**为什么给 debug 补一张合成网**（git:docs/长程计划-M6收尾与M8.md §3 原本把它划到 B 档"以官方套件为
语料"）：官方套件要等 M8 转换器才能跑，而 debug 的**输出面是纯文本**——
`getinfo` 的字段、`traceback` 的整段、报错文案。B 档的理由是"io/os 需要真文件、
真进程"，那条理由对 debug 不成立，所以这里给它一张合成网。官方套件（db.lua /
locals.lua / events.lua）之后仍然要跑，那是**覆盖面**，不是替代。

判据 = 两侧同一份程序（索引基按侧填，见 dbggen.py）+ 下面这份**声明式的方言
映射**。映射只有四条，全部来自 DIALECT：

  * `CHUNK:<行号>` → +1（报错位置与 traceback 里的行号，方言 0-based）
  * `linedefined=` / `lastlinedefined=` → **+1，-1 也跟**（本侧主 chunk 的哨兵
    是 -1、参考是 0，跟着 +1 正好对上）
  * `currentline=` → +1，但 **-1 不动**（那是"没有行号"：C 函数与剥了行号的帧，
    参考同样用 -1。DIALECT §3 行号域 `[-1, ∞)`）
  * `ftransfer=` → +1（波 2c：它是"局部变量索引"那一族，DIALECT §3 明写
    0-based）；同一行的 `ntransfer=` 是**计数**，不跟

  后两条**看着像一条、其实不是一条**：两个 -1 的语义不同（"主 chunk" vs
  "无行号"）。本网第一版把它们合成一条规则，主 chunk 那格就永远对不上。
  * chunk 名两侧不同源（参考是临时文件路径、本侧驱动恒 `@vm`）⇒ 一律掩成
    `CHUNK`；地址同理掩成 `ADDR`

用法：`dbgdiff.py [--seeds=1-1] [--keep] [--slow-ok]`
档：`VMFLAGS="--gc-stress --inv-check=8"`、`VMFLAGS="--gc-gen"`、
    `LUACPP_BUILD=build-asan`（`setlocal` 写的是**别的线程**的栈槽，asan 是
    那条路唯一的越界探测器）。

**曾经的盲区（波 3 已补，记着是怎么补上的）**：`luaO_chunkid` 的三条**截断**分支
（`=` 取前 59、`@` 取后 56 冠 "..."、字符串包 `[string "…"]` 并保 45 字符）在这张网里
**一度跑不到**——本侧驱动的 chunkname 写死 `@vm`，参考侧是临时文件路径，两边都短，
全部走"不截断"那一支（实测：把 45 改成 46，这张网一格都不翻脸）。当时它只由
`lex_tests` 的 L8 钉住（期望值来自**直接链 liblua.a 调 luaO_chunkid** 的实测）。
波 3 有了 `load(src, chunkname)`，就能**从 Lua 侧造出任意名字** ⇒ 探针段
`cs-*`（21 格）把三条分支与 45/46、59/60、56/57 三个边界全部钉住，顺带抓到一条
真偏差：**chunkname 走的是 C 串 API，名字里的 NUL 会截断**（参考 source 长度 1）。
`chunk-id-*` 那几条变异现在**同时**挂 lex_tests 与 dbg-plain（两条独立判据）。
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import libdiff  # noqa: E402

# 参考侧的 chunk 名是语料的临时路径（…/ref.lua）；本侧是驱动写死的 `vm`。
REF_CHUNK = re.compile(r"[\w./+-]*\.lua")
OUR_CHUNK = re.compile(r"\bvm\b")
ADDR = re.compile(r"0x[0-9a-fA-F]+")
# 需要映射的行号面。`CHUNK:` 覆盖报错前缀与 traceback 里的两种位置；
# 另三个是 debug.getinfo 的字段——语料里一律以 `键=值` 的形式输出，就是为了
# 让这里能**按名字**施加映射，而不是猜位置。
ALL_SHIFT = re.compile(r"(CHUNK:|linedefined=|lastlinedefined=|currentline=)(-?\d+)")
# 波 2c 新增：钩子事件的 `ftransfer` 是**局部变量索引**（DIALECT §3 那一族），
# 所以它跟 +1；而 `ntransfer` 是**计数**，不跟。语料把两者都摊出来，
# 这样"少平移一个"这种错不会静默通过。
HOOK_SHIFT = re.compile(r"(ftransfer=)(-?\d+)")


# 语料里 `load(src, "TB0LINE")` 造的**合成 chunk 名**（钉"第 0 行的帧"那一格）。
# 两侧都归一成 CHUNK，这样它后面的行号走**既有的** +1 映射——映射仍然只有
# DIALECT 那四条，不因为加一格语料就长出一条新映射。
SYNTH_CHUNK = re.compile(r"TB0LINE")


def norm_ref(line: str) -> str:
    line = SYNTH_CHUNK.sub("CHUNK", line)
    return ADDR.sub("ADDR", REF_CHUNK.sub("CHUNK", line))


def norm_our(line: str) -> str:
    """本侧输出 → 参考系。规则全部写在这里，语料只负责把字段摊出来。

    **`-1` 有三个不同的意思**，所以不能一律 +1、也不能一律不动：

      * `currentline=-1` = "没有行号"（C 函数、剥了行号的帧）⇒ 参考也是 -1，
        **不动**（DIALECT §3：行号域 `[-1, \u221e)`）；
      * `linedefined=-1` 且 `what=C` = C 函数 ⇒ 参考也是 -1，**不动**；
      * `linedefined=-1` 且 `what=main` = 主 chunk ⇒ 参考是 **0**，**跟 +1**。

    本方言把"没有行号"和"主 chunk"合成了同一个 -1，所以 our→ref 不是单值
    函数，必须借 `what` 这一个上下文位。语料因此保证：**凡出现 linedefined=
    的行都带 what=**，缺了就当场炸网，而不是悄悄少映射一格。
    """
    s = SYNTH_CHUNK.sub("CHUNK", line)
    s = ADDR.sub("ADDR", OUR_CHUNK.sub("CHUNK", s))
    s = HOOK_SHIFT.sub(lambda m: f"{m.group(1)}{int(m.group(2)) + 1}", s)
    is_c = "what=C" in s
    if "linedefined=" in s and not re.search(r"what=\w+", s):
        raise AssertionError(f"语料某行有 linedefined= 却没有 what=：{line}")

    def fix(m: re.Match) -> str:
        key, num = m.group(1), int(m.group(2))
        if num == -1 and key != "CHUNK:" and (key == "currentline=" or is_c):
            return f"{key}-1"
        return f"{key}{num + 1}"

    return ALL_SHIFT.sub(fix, s)


def main() -> int:
    return libdiff.run_net(
        name="dbgdiff", gen="dbggen.py", sides=2,
        seeds_default="1-1", per_default=0,
        norm_ref=norm_ref, norm_our=norm_our,
        budget_s=60.0,
    )


if __name__ == "__main__":
    sys.exit(main())
