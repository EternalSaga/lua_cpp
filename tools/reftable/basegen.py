#!/usr/bin/env python3
"""basegen — base 缺口的差分语料（第十五张网 basediff 的用例侧）。

现在覆盖 `tonumber` 与 `warn`（波 1-A）；`require`/`package`（波 1-B）落地之后
往这里加，不再另开一张网。

**sides=1（两侧同一份程序）**：`tonumber` 的实参是**值**不是位置，`warn` 同理
⇒ 没有任何下标要映射。但**驱动与用例的写法必须与下标基无关**（第八批的教训），
所以：

  * 用例一律写成 `p("标签", function() ... end)` 的**平铺调用**，不用
    `cases[i]` 这种整数索引——第一版就是拿 `{{"10", nil}, …}` + `c[1]` 写的，
    在方言侧 `c[1]` 是第二个元素，整份语料直接炸在拼接上。
  * 需要"可选第二参"的地方用 `nil` 显式占位（`tonumber(x, nil)` 走标准档，
    与 `tonumber(x)` 同形，实测）。
  * **Python 的转义与 Lua 的转义是两回事**：写 `"\t"` 会让 Python 吐出**裸制表符**，
    Lua 源码里就是"unfinished string"。要的是反斜杠本身 ⇒ 用 `chr(92)` 拼。
    （同一个坑在 weakgen 上栽过两次：`"\0"` 变成裸 NUL 字节。）
  * **两条检查都该报错时要点名**。`tonumber(1, 2)` 分不出"先查类型还是先查范围"
    （base 2 本来就合法），要 `tonumber(1, 37)` 这种"两个都坏"的形状才分得出。
    这是"会报错的形状必须点名生成"那条纪律的第三种形态：前两种是"随机撒不出错误"，
    这一种是"撒出了错误、但撒不出**那一条**错误"（波 1-A 负对照实测：
    `tonumber-base-check-order` 首跑双探针全漏）。

**`warn` 的可观察面只有报错检查**：参考的 `luaL_newstate` 会装 `warnfon`，
但我们的参考侧驱动 `refrun` 走的是 `lua_newstate`（**不装 sink**），CLI 本身还会
发一条 `"@off"` 关掉警告 ⇒ 两侧默认都不出声。本侧的 sink 是 `VM::warn_fn`
（函数指针，默认 nullptr = 静默丢弃，与参考 `G->warnf == NULL` 同语义），
**两个驱动都没装**，所以"分段合成"（前缀、换行、`@on`/`@off` 控制消息）
在两侧都不可观察 ⇒ 它不进判据，那条变异也刻意不做（negctl 里记着原因）。
要把它变成可测面，得给 refrun 与 vmdriver **各**装一份 warnfon 等价物
（参考那份是 lauxlib.c 的 static，拿不到），已记长程计划 §7 债-6c。
"""
import argparse

DRIVER = r"""-- basediff 驱动（由 basegen.py 生成，勿手改）。两侧同一份程序。
global <const> *
local done = 0
local function p(name, f)
  local ok, a = pcall(f)
  done = done + 1
  print(done .. "\x01" .. name .. "\x01" .. (ok and tostring(a) or "ERR\x01" .. tostring(a)))
end
@@CASES@@
print("01cases" .. "\x01" .. done)
"""

# (标签, 求值表达式)。**表达式里不许出现整数下标**，理由见模块 docstring。
TONUMBER: list[tuple[str, str]] = [
    # ---- 标准档：整数 / 浮点 / 十六进制 / 幂 / 边界 ----
    ("std-int", 'tostring(tonumber("10"))'),
    ("std-neg", 'tostring(tonumber("-10"))'),
    ("std-plus", 'tostring(tonumber("+10"))'),
    ("std-sp", 'tostring(tonumber(" 10 "))'),
    ("std-tab", 'tostring(tonumber("' + chr(92) + 't 42 ' + chr(92) + 'n"))'),
    ("std-hex", 'tostring(tonumber("0x10"))'),
    ("std-HEX", 'tostring(tonumber("0X1a"))'),
    ("std-hex0", 'tostring(tonumber("0x"))'),
    ("std-flt", 'tostring(tonumber("1.5"))'),
    ("std-dot5", 'tostring(tonumber(".5"))'),
    ("std-1dot", 'tostring(tonumber("1."))'),
    ("std-exp", 'tostring(tonumber("1e3"))'),
    ("std-badexp", 'tostring(tonumber("1e"))'),
    ("std-nan", 'tostring(tonumber("nan"))'),
    ("std-inf", 'tostring(tonumber("inf"))'),
    ("std-ninf", 'tostring(tonumber("-inf"))'),
    ("std-over", 'tostring(tonumber("1e400"))'),
    ("std-huge", 'tostring(tonumber("1e308"))'),
    ("std-huge2", 'tostring(tonumber("1e309"))'),
    ("std-tiny", 'tostring(tonumber("0.0000001"))'),
    ("std-maxi", 'tostring(tonumber("9223372036854775807"))'),
    ("std-maxi1", 'tostring(tonumber("9223372036854775808"))'),
    ("std-mini", 'tostring(tonumber("-9223372036854775808"))'),
    ("std-mini1", 'tostring(tonumber("-9223372036854775809"))'),
    ("std-empty", 'tostring(tonumber(""))'),
    ("std-space", 'tostring(tonumber(" "))'),
    ("std-nul", 'tostring(tonumber("3" .. "\\0" .. ""))'),
    # ---- 非串输入 ----
    ("num-int", "tostring(tonumber(12))"),
    ("num-flt", "tostring(tonumber(1.5))"),
    ("num-bool", "tostring(tonumber(true))"),
    ("num-nil", "tostring(tonumber(nil))"),
    ("num-none", "tostring(tonumber())"),
    ("num-tab", "tostring(tonumber({}))"),
    ("num-fn", "tostring(tonumber(print))"),
    # 失败返回 **nil 且只有一个值**（luaL_pushfail），不是返回 0 个值
    ("fail-nvals", "select('#', tonumber(nil))"),
    ("fail-nvals2", "select('#', tonumber('x'))"),
    ("ok-nvals", "select('#', tonumber(3))"),
    ("ok-nvals2", "select('#', tonumber('3'))"),
    # ---- 带 base 档 ----
    ("b2", 'tostring(tonumber("1010", 2))'),
    ("b36", 'tostring(tonumber("zz", 36))'),
    ("b36Z", 'tostring(tonumber("Z", 36))'),
    ("b36-0z", 'tostring(tonumber("0z", 36))'),
    ("b10", 'tostring(tonumber("10", 10))'),
    ("b16", 'tostring(tonumber("10", 16))'),
    ("b16-ff", 'tostring(tonumber("ff", 16))'),
    ("b15-ff", 'tostring(tonumber("ff", 15))'),
    ("b16-hexprefix", 'tostring(tonumber("0x10", 16))'),  # 显式 base **不认** 0x
    ("b16-neg", 'tostring(tonumber("-10", 16))'),
    ("b16-plus", 'tostring(tonumber("+10", 16))'),
    ("b-sp-both", 'tostring(tonumber(" 10 ", 2))'),
    ("b-sp-mid", 'tostring(tonumber(" - 10 ", 10))'),     # 空格只能在两端
    ("b-under", 'tostring(tonumber("1_0", 2))'),
    ("b-empty", 'tostring(tonumber("", 10))'),
    ("b-zero", 'tostring(tonumber("0", 2))'),
    ("b-base1", 'tostring(tonumber("10", 1))'),
    ("b-base37", 'tostring(tonumber("10", 37))'),
    ("b-base0", 'tostring(tonumber("10", 0))'),
    ("b-baseneg", 'tostring(tonumber("10", -1))'),
    ("b-maxi", 'tostring(tonumber("7fffffffffffffff", 16))'),
    ("b-wrap", 'tostring(tonumber("8000000000000000", 16))'),
    ("b-wrap2", 'tostring(tonumber("99999999999999999999", 10))'),
    ("b-wrap3", 'tostring(tonumber("9223372036854775808", 10))'),
    ("b-wrap4", 'tostring(tonumber("-9223372036854775809", 10))'),
    # 第二参是 nil ⇒ 走标准档（实测）
    ("b-nilbase", 'tostring(tonumber("10", nil))'),
    ("b-floatbase", 'tostring(tonumber("10", 2.0))'),
    ("b-strbase", 'tostring(tonumber("10", "2"))'),
    ("b-badbase", 'tostring(tonumber("10", "x"))'),
    # 检查顺序：checkinteger(2) → checktype(1,STRING) → 范围
    ("b-numfirst", 'tostring(tonumber(1, 2))'),           # 数字**不**当串用
    ("b-tabfirst", 'tostring(tonumber({}, 2))'),
    ("b-firstbad", 'tostring(tonumber("x", "y"))'),
    # **两条检查都该报错时谁先**：第一参不是串 + base 越界。少了这两格，
    # "把范围检查提到 checktype 之前"的变异一个都响（波 1-A 负对照实测：
    # tonumber-base-check-order 首跑双探针全漏）。
    ("b-order-num-badbase", 'tostring(tonumber(1, 37))'),      # 报 #1 的类型
    ("b-order-tab-badbase", 'tostring(tonumber({}, 1))'),      # 同上
    ("b-order-nil-zerobase", 'tostring(tonumber(nil, 0))'),    # 同上
    ("b-order-str-badbase", 'tostring(tonumber("x", 37))'),    # 这格才轮到 base
    ("b-none", "tostring(tonumber())"),
]

WARN: list[tuple[str, str]] = [
    # warn 返回 0 个值 ⇒ 不能套 tostring(...)（那会变成 tostring() 的报错）
    ("w-none", "warn()"),
    ("w-nil", "warn(nil)"),
    ("w-bool", "warn(true)"),
    ("w-tab", "warn({})"),
    ("w-num-ok", 'warn(1)'),                 # 数字**可以**（luaL_checkstring 强转）
    ("w-mixed-ok", "warn('a', 2)"),
    ("w-bad2", "warn('a', {})"),
    ("w-many", "warn('a', 'b', 'c')"),
    ("w-empty", "warn('')"),
    ("w-control", "warn('@on')"),
    ("w-control2", "warn('@off')"),
    ("w-store", "warn('@store')"),           # 未知控制消息：被吞，不报错
    ("w-mid-at", "warn('@a', '@b')"),        # tocont=1 时不算控制消息
    ("w-extra", "warn('x', 1, 2)"),
    ("w-retvals", "select('#', warn('a'))"),
]


def emit(cases: list[tuple[str, str]]) -> list[str]:
    return [f'p("{name}", function() return {expr} end)' for name, expr in cases]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=0)
    ap.add_argument("--side", default="ref")   # 收下但忽略（sides=1）
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    body = "\n".join(emit(TONUMBER) + emit(WARN))
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(DRIVER.replace("@@CASES@@", body))


if __name__ == "__main__":
    main()
