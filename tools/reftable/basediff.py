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
# 语料**自己**的位置前缀：参考侧是 `<临时目录>/cases.lua:NN: `，本侧是 `vm:NN: `
# （vmdriver 用 "@vm" 当 chunkname）。两侧各自剥自己的，且要剥**任意位置**——
# require 的用例把消息拼进 `ERR|<消息>`，前缀就不在行首了。
# 参考侧的模式**要求以 `/` 开头且不含 `|`**：写成 `[^\x01:]*?cases\.lua:\d+: `
# 会把 `ERR|` 一起吞掉（`ERR|` 同样满足"非冒号非分隔符"），于是"本侧多一个
# ERR|"被报成差异——判据自己造出来的假差异（波 1-B 实测）。
# `\d+|L`：波 3 的语料**自己**就把消息里的行号换成大写 L（`basegen.py` 的 `pos()`，
# 因为 load 家族的消息里那个位置是位置参数，剥掉比映射稳），于是这里要认得
# 已经剥过的形状。行号本身由 vm_tests 的 V134 那批用字面量钉死。
CORPUS_REF = re.compile(r"/[^\x01:|]*cases\.lua:(?:\d+|L): ")
CORPUS_OUR = re.compile(r"\bvm:(?:\d+|L): ")
# 消息**内部**引用的另一个源的位置（require 加载的模块报语法错时，checkload 会把
# 它拼进自己的消息）。那是位置参数：参考 1-based、方言 0-based ⇒ 本侧 +1 回参考系。
# 只认 `<路径>.lua:<行>: ` 这个形状，免得误伤普通数字。
MODLINE = re.compile(r"(\.lua):(\d+): ")
# 地址（`tostring(表)` / 错误对象是表时的输出）。两侧必然不同 ⇒ 掩掉。
# 波 3 的 rd-err-table 那格就是它：reader 里 `error({code=1})`，交回的是**表本身**。
ADDR = re.compile(r"0x[0-9a-fA-F]+")


def _bump(m: re.Match) -> str:
    return f"{m.group(1)}:{int(m.group(2)) + 1}: "


def norm_ref(line: str) -> str:
    """参考侧：剥掉语料自己的位置前缀（任意位置）+ 兜一道行首前缀 + 掩地址。"""
    line = LOC.sub("", CORPUS_REF.sub("", line), count=1)
    return ADDR.sub("ADDR", line)


def norm_our(line: str) -> str:
    """本侧：剥自己的前缀，再把消息**内部**引用的模块行号 +1 回参考系。

    为什么两处都要处理：require 的用例把错误消息拼进 `ERR|<消息>`，位置前缀不在
    行首；而 checkload 的包壳会把模块的语法错消息整条嵌进来（那是**另一个源**的
    位置，是位置参数 ⇒ 要映射而不是剥掉）。
    行首那一处仍然剥掉：模块加载错误的行号由 vm_tests 的 V129 用字面量钉死，
    这里剥掉不会漏掉"行号算错"的偏差，只是不在网上重复表达。
    """
    line = LOC.sub("", CORPUS_OUR.sub("", line), count=1)
    return ADDR.sub("ADDR", MODLINE.sub(_bump, line))


if __name__ == "__main__":
    sys.exit(libdiff.run_net(
        name="basediff", gen="basegen.py", sides=1,
        seeds_default="1-1", per_default=0,
        norm_ref=norm_ref, norm_our=norm_our,
        budget_s=60))
