#!/usr/bin/env python3
"""basegen — base 缺口的差分语料（第十五张网 basediff 的用例侧）。

覆盖 `tonumber`、`warn`（波 1-A）、`require`/`package`（波 1-B）与
`string.format`（波 4）。**format 没有位置参数**（`%5d` 的 5 是宽度=计数，不是下标）
⇒ 这一族也是 sides=1，不需要任何映射。

**require/package 这一族要额外守两条**：

  * **模块文件由本生成器写在语料旁边**（`MODS` 那批），目录的绝对路径作为字面量
    嵌进语料。两侧跑同一份语料、读同一批模块文件 ⇒ 报错消息里的路径天然一致。
    语料**不许用 io 库造文件**（io 还没做；而且那会把"两侧同一份程序"变成
    "两侧各自造一遍"）。
  * **语法错模块的消息里带源码行号**，那是位置参数（参考 1-based / 方言 0-based）。
    映射写在网里（`basediff.py` 的 `norm_our` 把消息**内部**的 `<路径>:<行>: `
    加回参考系），不写在语料里。

另外两条是"两侧同一份程序"的通用纪律（本批又各踩一次）：
  * 收集键名一律 `table.insert` + `table.sort` + `table.concat`（三者都按方言
    映射），**不许 `o[#o + 1] = ...`**——第一版就因此"两侧都跑通、本侧全空"。
  * 要"第 N 个 searcher"就 `ipairs` 数**计数**，不许写 `package.searchers[3]`
    这种字面下标；`select` 只用 `'#'`，不用数字下标。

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
（参考那份是 lauxlib.c 的 static，拿不到），已记 git:docs/长程计划-M6收尾与M8.md §7 债-6c。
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


# 语料旁边的模块目录（require 的 Lua searcher 要真文件）。键是相对路径。
MODS = {
    # 正常模块：把 loader 交进来的 (name, data) 回显出来
    "m1.lua": 'local name, data = ...\nreturn {name = name, data = data, aa = 10}\n',
    # 语法错：测 checkload 的 "error loading module ... :\n\t<消息>" 包壳
    "err.lua": "local x =\n",
    # 不返回值的模块 ⇒ LOADED[name] 存 true
    "noop.lua": 'MODSIDE = "from-module"\n',
    "sub/init.lua": 'return "INIT"\n',
    "sub/inner.lua": 'return "SUB-INNER"\n',
    # 加载期就报错的模块
    "boom.lua": 'error("in-module")\n',
}


def write_mods(dirpath: str) -> None:
    """把模块文件写进 dirpath（幂等：每次跑都重写）。"""
    import os

    for rel, body in MODS.items():
        full = os.path.join(dirpath, rel)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "w", encoding="utf-8") as f:
            f.write(body)
    # 一个**目录**，名字带 .lua：readable() 对目录返回真（glibc 的 fopen 对目录
    # 成功），于是 Lua searcher 会真去读它 ⇒ 测 "cannot read" 那条文案（它**不带**
    # strerror，因为参考 lauxlib.c:855 在查 ferror 之前把 errno 清 0）。
    os.makedirs(os.path.join(dirpath, "adir.lua"), exist_ok=True)


def emit(cases: list[tuple[str, str]]) -> list[str]:
    return [f'p("{name}", function() return {expr} end)' for name, expr in cases]


# ===================== load / loadfile / dofile / string.dump（波 3）=====================
# 文件语料：**字节级** fixture（BOM / shebang / 假二进制），由本生成器写在语料旁边
# （与 require 的模块同一目录，路径用现成的 `D`）。
#
# **二进制 chunk 不能放"某一侧的 dump 产物"**：本侧的字节码版本字节是 0xD5，与参考
# 互斥（ADR-0007，dumpdiff 两个方向都钉着"必报 version mismatch"）。所以这里放
# **假签名**：两侧都必须走 undump 分支、报 "bad binary format (not a binary chunk)"
# 而**不是**语法错。这正是"shebang 之后那个补行号的换行要撤掉"（lauxlib.c:841，
# 官方 files.lua 的 "loading binary file with initial comment"）的判据——撤不掉
# 就会当文本解析，消息变成 unexpected symbol。
FIXTURES: dict[str, bytes | None] = {
    "l_empty.lua": b"",
    "l_sheb_noend.lua": b"#x",
    "l_sheb.lua": b"#x\nreturn 8",
    "l_bom.lua": b"\xef\xbb\xbfreturn 7",
    "l_bom_sheb.lua": b"\xef\xbb\xbf# c\nreturn 234",
    "l_syn.lua": b"return return",
    "l_multi.lua": b"return 1, 2, 3",
    "l_err.lua": b"return error('in-file')",
    "l_env.lua": b"if ... then a = 15; return b else return _ENV end",
    # shebang 之后的行号：参考 1-based 是 2、方言 0-based 是 1（本网剥行号，
    # 这条由 vm_tests 的 V134 用字面量钉）
    "l_line2.lua": b"# a comment\nreturn 111",
    "l_sheb_fakebin.lua": b"#shebang line\n\x1bZZZjunk",
    "l_truncbin.lua": b"\x1bLua",
    "l_fakebin.lua": b"\x1bZZZjunk",
    "l_dir.lua": None,  # 目录：readable() 对目录为真 ⇒ 走到 "cannot read"
}


def write_fixtures(dirpath: str) -> None:
    """写波 3 的文件语料（幂等）。值是 None 的建**目录**。"""
    import os

    for rel, body in FIXTURES.items():
        full = os.path.join(dirpath, rel)
        if body is None:
            os.makedirs(full, exist_ok=True)
            continue
        with open(full, "wb") as f:
            f.write(body)


LOAD_PRELUDE = r"""
-- ---------- 波 3 的格式化助手 ----------
-- 位置前缀里的行号是**位置参数**（参考 1-based / 方言 0-based）。本网**剥掉**它
-- 而不是 +1 映射：要守的是"值的类型 + 消息本体"，行号由 vm_tests 的 V134 那批
-- 用字面量钉死（与 require 模块行号的处理分工一致）。
local function pos(m)
  if type(m) ~= "string" then return tostring(m) end
  return (m:gsub(":%d+: ", ":L: ", 1))
end
-- 把 (f, err) 这一对压成一个串，并带上**返回了几个值**（load 失败恒 2 个值，
-- 少一个就是 load_aux 抄错了）。
-- **取第 N 个返回值必须用多赋值 `local a, b = ...`**：`select(2, ...)` 是位置参数，
-- 方言 0-based 下它取的是第三个值（本网第一版就因此把消息全打成 nil）。
-- `select("#", ...)` 是**计数**，不受基影响，可以用。
local function res2(...)
  local n = select("#", ...)
  local a, b = ...
  return type(a) .. "/n" .. n .. "|" .. pos(b)
end
-- pcall(f, ...) 的形状：ok | f 的第一个返回 | f 的第二个返回
local function res3(...)
  local ok, a, b = ...
  return tostring(ok) .. "|" .. type(a) .. "|" .. pos(b)
end
local function callres(f, ...)
  if f == nil then return "nofn" end
  local ok, e = pcall(f, ...)
  return tostring(ok) .. "|" .. pos(e)
end
local function lf2(...)   -- loadfile 同理
  local n = select("#", ...)
  local a, b = ...
  return type(a) .. "/n" .. n .. "|" .. pos(b)
end
"""

def q(s: str) -> str:
    """Lua 的单引号串字面量（用例表达式里嵌 Python 字符串时用，免得引号打架）。"""
    return "'" + s + "'"


LOAD: list[tuple[str, str]] = [
    # ---- mode 的判据（strchr(mode,'b'/'t')，NULL ⇒ "bt"）----
    ("md-absent", 'res2(load("return 1"))'),
    ("md-nil", 'res2(load("return 1", "c", nil))'),
    ("md-t", 'res2(load("return 1", "c", "t"))'),
    ("md-b", 'res2(load("return 1", "c", "b"))'),
    ("md-empty", 'res2(load("return 1", "c", ""))'),
    ("md-T", 'res2(load("return 1", "c", "T"))'),
    ("md-tb", 'res2(load("return 1", "c", "tb"))'),
    ("md-btx", 'res2(load("return 1", "c", "btx"))'),
    ("md-num", 'res2(load("return 1", "c", 239))'),
    # BOM **只在读文件时跳**：load 的串里带 BOM 是语法错（实测参考
    # `[string "c"]:1: unexpected symbol near '<\239>'`）。
    ("md-bom-in-load", 'res2(load("\\xEF\\xBB\\xBFreturn 1", "c"))'),
    ("md-B", 'res3(pcall(load, "return 1", "c", "B"))'),
    ("md-B-binary", 'res3(pcall(load, "return 1", "c", "xbX"))'),
    # ---- 参数类型与检查顺序 ----
    ("ty-noarg", 'res3(pcall(load))'),
    ("ty-nil", 'res3(pcall(load, nil))'),
    ("ty-table", 'res3(pcall(load, {}))'),
    ("ty-bool", 'res3(pcall(load, true))'),
    # mode 的类型检查**先于**"arg1 不是函数"（参考先算 getMode 再 checktype）
    ("ty-order", 'res3(pcall(load, nil, nil, "B"))'),
    ("ty-name-table", 'res3(pcall(load, "return 1", {}))'),
    ("ty-num-source", 'res2(load(42))'),
    ("ty-num-source-named", 'res2(load(42, "CN"))'),
    # ---- chunkname 的默认值与渲染 ----
    ("cn-default-is-source", 'res2(load("return error(' + q('x') + ')"))'),
    ("cn-named", 'callres(load("return error(' + q('y') + ')", "MYCHK"))'),
    ("cn-eq", 'callres(load("return 1", "=eq"))'),
    ("cn-at", 'callres(load("return error(' + q('z') + ')", "@at.lua"))'),
    ("cn-bracket", 'callres(load("return error(' + q('z') + ')", "[bracket]"))'),
    ("cn-eqparen", 'callres(load("return error(' + q('z') + ')", "=(x)"))'),
    ("cn-bare-at", 'callres(load("return error(' + q('z') + ')", "@"))'),
    ("cn-bare-eq", 'callres(load("return error(' + q('z') + ')", "="))'),
    ("cn-plain-long", 'callres(load("return error(' + q('z') + ')", string.rep("L", 80)))'),
    ("cn-eq-long", 'callres(load("return 1", "=" .. string.rep("M", 70)))'),
    ("cn-at-long", 'callres(load("return error(' + q('z') + ')", "@" .. string.rep("M", 70) .. ".m1"))'),
    ("cn-reader-default", 'res2(load(function() return nil end))'),
    # ---- reader 函数 ----
    # 阶段用**局部计数器 + 显式分支**，不用表下标（下标跟着索引基变）。
    ("rd-basic", 'callres(load((function() local stage = 0 return function() '
                 'stage = stage + 1 if stage == 1 then return "return " end '
                 'if stage == 2 then return "1+1" end return nil end end)()))'),
    # **EOF 判据的两格要"摘掉之后会走到下一步"**：nil 那格第三跳返回表
    # （坏类型 ⇒ 有消息、会终止），空串那格第二跳返回真代码（不终止判据就变成
    # "chunk 里多了一条 return"）。写成"reader 永远返回 nil/空串"的话，判据被摘
    # 之后是**死循环**，negctl 要等 1800s 超时才算抓到。
    ("rd-nil-eof", 'callres(load((function() local k = 0 return function() '
                   'k = k + 1 if k == 1 then return "return 6" end '
                   'if k == 2 then return nil end return {} end end)()))'),
    ("rd-empty-eof", 'callres(load((function() local k = 0 return function() '
                     'k = k + 1 if k == 1 then return "" end '
                     'if k == 2 then return "return 7" end return {} end end)()))'),
    ("rd-num-ok", 'res2(load((function() local n = 0 return function() '
                  'n = n + 1 if n < 5 then return 42 end return nil end end)()))'),
    ("rd-badtype", 'res2(load(function() return {} end))'),
    ("rd-badtype-pcall", 'res3(pcall(load, function() return {} end))'),
    ("rd-err-string", 'res2(load(function() error("boom-in-reader") end))'),
    ("rd-err-table", 'res2(load(function() error({code = 1}) end))'),
    ("rd-err-nil", 'res2(load(function() error(nil) end))'),
    # 返回 0 个值的 reader：lua_call(L,0,1) 把槽填成 nil ⇒ 等价 EOF
    ("rd-zero-returns", 'res2(load(function() end))'),
    # ---- env 实参：在场判据（nil 也算在场）----
    ("ev-table", 'callres(load("return _MY", "c", "bt", {_MY = 5}))'),
    ("ev-nil-present", 'callres(load("return _ENV", "c", "bt", nil))'),
    ("ev-absent", 'callres(load("return _G ~= nil", "c"))'),
    ("ev-string", 'callres(load("return 1", "c", "bt", "notatable"))'),
    ("ev-number", 'callres(load("return 1", "c", "bt", 42))'),
    ("ev-is-env", '(function() local e = {} local f = load("return _ENV", "c", "bt", e) return tostring(f() == e) end)()'),
    # ---- 文件面 ----
    ("fl-empty", 'lf2(loadfile(D .. "l_empty.lua"))'),
    ("fl-sheb-noend", 'lf2(loadfile(D .. "l_sheb_noend.lua"))'),
    ("fl-sheb", 'callres(loadfile(D .. "l_sheb.lua"))'),
    ("fl-bom", 'callres(loadfile(D .. "l_bom.lua"))'),
    ("fl-bom-sheb", 'callres(loadfile(D .. "l_bom_sheb.lua"))'),
    ("fl-syn", 'lf2(loadfile(D .. "l_syn.lua"))'),
    ("fl-line2", 'callres(loadfile(D .. "l_line2.lua"))'),
    ("fl-fakebin", 'lf2(loadfile(D .. "l_fakebin.lua"))'),
    ("fl-truncbin", 'lf2(loadfile(D .. "l_truncbin.lua"))'),
    ("fl-sheb-fakebin", 'lf2(loadfile(D .. "l_sheb_fakebin.lua"))'),
    ("fl-sheb-fakebin-b", 'lf2(loadfile(D .. "l_sheb_fakebin.lua", "b"))'),
    ("fl-missing", 'lf2(loadfile(D .. "nope.lua"))'),
    ("fl-dir", 'lf2(loadfile(D .. "l_dir.lua"))'),
    ("fl-mode-t", 'lf2(loadfile(D .. "l_empty.lua", "t"))'),
    ("fl-mode-b", 'lf2(loadfile(D .. "l_empty.lua", "b"))'),
    ("fl-mode-B", 'res3(pcall(loadfile, D .. "l_empty.lua", "B"))'),
    ("fl-name-num", 'lf2(loadfile(42))'),
    ("fl-name-table", 'res3(pcall(loadfile, {}))'),
    ("fl-name-nil", 'lf2(loadfile(nil, "bt"))'),
    # 不传文件名 ⇒ 读 stdin，chunkname 是 **"=stdin"**（lauxlib.c:828）。
    # 驱动已把 stdin 接成 DEVNULL（libdiff 的 run_side），两侧都是空输入 ⇒
    # 得到一个空 chunk，名字从 getinfo 的 source 看（这是它唯一可观察的地方）。
    ("fl-stdin-source",
     '(function() local f = loadfile(nil, "bt") return f and debug.getinfo(f, "S").source or "nil" end)()'),
    # chunkname 里的 NUL：参考的 C 串 API 会截断（source 长度 1）。basediff 也要有
    # 一格 —— 只挂 dbgdiff 的话，negctl 那条变异在 base-plain 上是"部分漏"，
    # 而 base 网才是这一族的主判据。
    ("cn-nul-cut",
     '(function() local f = load("return 1", "a\\0b") return f and #debug.getinfo(f, "S").source or "nil" end)()'),
    # ---- dofile ----
    ("df-multi", 'select("#", dofile(D .. "l_multi.lua"))'),
    ("df-sheb", 'dofile(D .. "l_sheb.lua")'),
    ("df-err", 'res3(pcall(dofile, D .. "l_err.lua"))'),
    ("df-missing", 'res3(pcall(dofile, D .. "nope.lua"))'),
    ("df-dir", 'res3(pcall(dofile, D .. "l_dir.lua"))'),
    ("df-table", 'res3(pcall(dofile, {}))'),
    ("df-extra-args", 'select("#", dofile(D .. "l_multi.lua", 1, 2))'),
    # ---- string.dump ----
    ("dp-type", 'type(string.dump(load("return 1", "c")))'),
    ("dp-len", '#string.dump(load("local a = 1 return a", "c"))'),
    ("dp-strip-len", '#string.dump(load("local a = 1 return a", "c"), true)'),
    ("dp-strip-false", '#string.dump(load("local a = 1 return a", "c"), false)'),
    ("dp-roundtrip", 'callres(load(string.dump(load("return 7", "c"))))'),
    ("dp-strip-roundtrip", 'callres(load(string.dump(load("return 8", "c"), true), "rt"))'),
    ("dp-mode-t", 'res2(load(string.dump(load("return 1", "c")), "n", "t"))'),
    ("dp-mode-b", 'res2(load(string.dump(load("return 1", "c")), "n", "b"))'),
    ("dp-cfn", 'res3(pcall(string.dump, print))'),
    ("dp-nonfn", 'res3(pcall(string.dump, 1))'),
    ("dp-noarg", 'res3(pcall(string.dump))'),
    # dump 一个**值上值**的闭包再加载：undump 把第 1 个上值（参考系）一律接成
    # _ENV ⇒ 原来读的那个变量变成了全局表（实测参考返回 table，不是原值）。
    ("dp-upval-lossy", '(function() local UP = 1 local function inner() return UP end local re = load(string.dump(inner)) return type(re()) end)()'),
    # dump 一个读全局的闭包再加载：_ENV 是**新的**全局表，所以看得见现在的全局。
    # （语料顶部是 `global <const> *` ⇒ 写全局要走 rawset，不能直接赋值。）
    ("dp-env-rebound", '(function() rawset(_G, "W3MARK", 77) local f = load("return W3MARK", "c") local re = load(string.dump(f)) return tostring(re()) end)()'),
    ("dp-cfn-name", 'res3(pcall(string.dump, string.dump))'),
]


# ===================== require / package（波 1-B）=====================
# 约定：`D` 是模块目录的绝对路径（生成期插值），`p(标签, 函数)` 由驱动提供。
# 每条**改过 package 字段的用例都自己改回来**（改在 pcall 之前，所以不会漏）。
PKG_PRELUDE = """
local D = "@@DIR@@"   -- 生成期插值，**结尾带斜杠**（D .. "?.lua" 直接拼）
local function keys(t)
  local o = {}
  for k in pairs(t) do table.insert(o, tostring(k)) end
  table.sort(o)
  return table.concat(o, ",")
end
local function vals(t)   -- 只走值与类型：整数键是位置参数，两侧不同
  local o = {}
  for _, v in ipairs(t) do table.insert(o, type(v)) end
  return table.concat(o, ",")
end
local function second(f)  -- 取第二个返回值（不用 select 的数字下标，那也是位置参数）
  local a, b = f()
  return tostring(b)
end
local function with_path(path, f)
  local old = package.path
  package.path = path
  local ok, a, b = pcall(f)
  package.path = old
  if not ok then return "ERR|" .. tostring(a) end
  return tostring(a) .. "|" .. tostring(b)
end
local function with_searchers(se, f)
  local old = package.searchers
  package.searchers = se
  local ok, a, b = pcall(f)
  package.searchers = old
  if not ok then return "ERR|" .. tostring(a) end
  return tostring(a) .. "|" .. tostring(b)
end
local function nth_searcher(n)   -- 数**计数**拿第 n 个，不写死下标
  local i = 0
  for _, f in ipairs(package.searchers) do
    i = i + 1
    if i == n then return f end
  end
end
"""

PKG: list[tuple[str, str]] = [
    # ---- 注册面 ----
    ("pkg-type", "type(package)"),
    ("pkg-keys", "keys(package)"),
    ("pkg-config", 'string.gsub(package.config, "' + chr(92) + 'n", "|")'),
    ("pkg-path", "package.path"),
    ("pkg-cpath", "package.cpath"),
    ("pkg-nsearchers", "#package.searchers"),
    ("pkg-searcher-types", "vals(package.searchers)"),
    ("pkg-loaded-type", "type(package.loaded)"),
    ("pkg-preload-type", "type(package.preload)"),
    # **只查本侧已实现的六个**：io/os/debug/utf8 还没做，那是登记在
    # tools/reftable/gaps.json 的缺口（git:docs/长程计划-M6收尾与M8.md §1 的三类口子），不是网要报的差异。
    # 等对应库落地，把名字加进这张表就是"过期登记"的机器判据。
    ("pkg-loaded-has", "(function() local o = {}"
     " for _, n in ipairs({'_G', 'coroutine', 'math', 'package', 'string', 'table'}) do"
     " table.insert(o, n .. '=' .. tostring(package.loaded[n] ~= nil)) end"
     " return table.concat(o, ',') end)()"),
    # ---- require 的内建库（走 loaded 缓存，不碰文件系统）----
    ("req-string", "tostring(require('string') == string)"),
    ("req-math", "tostring(require('math') == math)"),
    ("req-table", "tostring(require('table') == table)"),
    ("req-coroutine", "tostring(require('coroutine') == coroutine)"),
    ("req-G", "tostring(require('_G') == _G)"),
    ("req-package", "tostring(require('package') == package)"),
    ("req-twice", "tostring(require('string') == require('string'))"),
    # 缓存命中时**只有一个返回值**（参考：ll_require 提前 return 1）
    ("req-cached-nvals", "select('#', require('string'))"),
    ("req-cached-2nd", "second(function() return require('string') end)"),
    # ---- 实参检查 ----
    ("req-nil", "require(nil)"),
    ("req-none", "require()"),
    ("req-bool", "require(true)"),
    ("req-tab", "require({})"),
    ("req-num-coerces", "tostring(pcall(require, 1))"),
    ("req-extra-args", "select('#', require('string', 1, 2))"),
    # ---- not found 的文案（findloader 的前缀簿记 + 四个 searcher 的消息）----
    ("req-missing", "require('nosuchmod')"),
    ("req-dotted", "require('a.b')"),
    ("req-slash", "require('a/b')"),
    ("req-empty", "require('')"),
    ("req-nul-name", "require('n" + chr(92) + "0ul')"),
    ("req-nosearchers",
     "with_searchers({}, function() return require('zz') end)"),
    ("req-searchers-false",
     "with_searchers(false, function() return require('zz') end)"),
    # ---- searcher 的返回值形状（数字算错误消息；表两个都不算）----
    ("req-ret-number",
     "with_searchers({function(n) return 42 end},"
     " function() return require('zz') end)"),
    ("req-ret-nothing",
     "with_searchers({function(n) end}, function() return require('zz') end)"),
    ("req-ret-table",
     "with_searchers({function(n) return {}, 'x' end},"
     " function() return require('zz') end)"),
    ("req-ret-two-msgs",
     "with_searchers({function(n) return 'MSG1' end, function(n) return 'MSG2' end},"
     " function() return require('zz') end)"),
    ("req-msg-then-loader",
     "with_searchers({function(n) return nil, 'ignored' end,"
     " function(n) return 'LOADED-V' end}, function() return require('zz2') end)"),
    # ---- 第 4 个 searcher（searcher_Croot）：名字没有 '.' 时返回 0 个值 ----
    ("croot-nodot-nvals", "select('#', nth_searcher(4)('nodot'))"),
    ("croot-dot", "tostring(nth_searcher(4)('a.b'))"),
    ("croot-nul", "tostring(nth_searcher(4)('a" + chr(92) + "0.b'))"),
    # ---- package.searchpath ----
    ("sp-hit", "tostring(package.searchpath('m1', D .. '?.lua'))"),
    ("sp-hit-2nd", "second(function() return package.searchpath('m1', D .. '?.lua') end)"),
    ("sp-miss", "second(function() return package.searchpath('x',"
     " D .. '?.lua;' .. D .. '?/?.lua') end)"),
    ("sp-empty-path", "second(function() return package.searchpath('x', '') end)"),
    ("sp-trailing-sep", "second(function() return package.searchpath('x', 'a.;') end)"),
    ("sp-mid-empty", "second(function() return package.searchpath('x', 'a.;.;;b') end)"),
    ("sp-sep-rep", "second(function() return package.searchpath('a.b', '?;?', '-', '/') end)"),
    ("sp-sep-empty", "second(function() return package.searchpath('a.b', '?', '') end)"),
    ("sp-nul-path", "second(function() return package.searchpath('x', '"
     + chr(92) + "0?.lua') end)"),
    ("sp-dir-is-readable", "tostring(package.searchpath('ad', D .. '?.lua'))"),
    ("sp-none", "package.searchpath()"),
    ("sp-both-nil", "package.searchpath(nil, nil)"),
    ("sp-first-table", "package.searchpath({}, 1)"),
    ("sp-second-table", "package.searchpath(1, {})"),
    ("sp-third-table", "package.searchpath('a', 'b', {}, 1)"),
    ("sp-fourth-table", "package.searchpath('a', 'b', 1, {})"),
    ("sp-two-tables", "package.searchpath('a', 'b', {}, {})"),
    ("sp-num-args", "tostring(package.searchpath(1, 2))"),
    # ---- package 字段的类型闸门 ----
    ("pkg-path-table", "with_path({}, function() return require('zz') end)"),
    ("pkg-path-num", "with_path(5, function() return require('zz') end)"),
    ("pkg-path-nil", "with_path(nil, function() return require('zz') end)"),
    # ---- preload 的形状 ----
    ("pre-ret", "(function() package.preload.pp1 = function(n, d)"
     " return 'LOADED:' .. tostring(n) .. '/' .. tostring(d) end"
     " local a, b = require('pp1') return tostring(a) .. '|' .. tostring(b) end)()"),
    ("pre-cached", "(function() package.preload.pp1b = function() return 'X' end"
     " require('pp1b') return tostring(package.loaded.pp1b) end)()"),
    ("pre-nilret", "(function() package.preload.pp2 = function() end"
     " return tostring(require('pp2')) .. '|' .. tostring(package.loaded.pp2) end)()"),
    ("pre-nilerr", "(function() package.preload.pp3 = function() return nil, 'boom' end"
     " return tostring(require('pp3')) end)()"),
    ("pre-notfunc", "(function() package.preload.pp5 = 'notafunc'"
     " return tostring(pcall(require, 'pp5')) end)()"),
    ("pre-setself", "(function() package.preload.pp6 = function()"
     " package.loaded.pp6 = 'setinit' end"
     " local a, b = require('pp6') return tostring(a) .. '|' .. tostring(b) end)()"),
    ("pre-error", "(function() package.preload.pp4 = function() error('inloader') end"
     " return require('pp4') end)()"),
    ("pre-false", "(function() package.preload.pf = function() return false end"
     " local a = require('pf')"
     " return tostring(a) .. '|' .. tostring(package.loaded.pf) end)()"),
    # ---- loaded 的语义 ----
    ("loaded-num", "(function() package.loaded.man = 42"
     " local ok, r = pcall(require, 'man')"
     " return tostring(ok) .. '|' .. tostring(r) end)()"),
    ("loaded-false-reloads", "(function() package.loaded.man = false"
     " return tostring(pcall(require, 'man')) end)()"),
    ("loaded-nil-reloads", "(function() package.loaded.man = nil"
     " return tostring(pcall(require, 'man')) end)()"),
    # ---- 真文件（Lua searcher）----
    ("file-m1", "with_path(D .. '?.lua', function() local m = require('m1')"
     " return tostring(m.aa) end)"),
    ("file-m1-data", "with_path(D .. '?.lua', function() local m, d = require('m1')"
     " return tostring(d) end)"),
    ("file-sub-dot", "with_path(D .. '?.lua', function()"
     " return require('sub.inner') end)"),
    ("file-sub-init", "with_path(D .. '?/init.lua', function()"
     " return require('sub') end)"),
    ("file-noop", "with_path(D .. '?.lua', function()"
     " return tostring(require('noop')) end)"),
    ("file-boom", "with_path(D .. '?.lua', function() return require('boom') end)"),
    ("file-err", "with_path(D .. '?.lua', function() return require('err') end)"),
    ("file-adir", "with_path(D .. '?.lua', function() return require('adir') end)"),
    ("file-cached", "with_path(D .. '?.lua', function() require('m1')"
     " return tostring(require('m1') == package.loaded.m1) end)"),
    ("file-twice-after-fail", "with_path(D .. '?.lua', function()"
     " pcall(require, 'err') pcall(require, 'err') return 'twice ok' end)"),
    # ---- 循环 require：参考与本侧都是 C 栈溢出（消息不带深度）----
    ("req-cycle", "(function() package.preload.c1 = function() return require('c2') end"
     " package.preload.c2 = function() return require('c1') end"
     " return require('c1') end)()"),
    # ---- require 在协程里 ----
    ("req-in-coroutine", "(function()"
     " local co = coroutine.create(function(n)"
     " local old2 = package.path"
     " package.path = D .. '?.lua'"
     " local r = require(n)"
     " package.path = old2"
     " return r end)"
     " local ok, r = coroutine.resume(co, 'm1')"
     " return tostring(ok) .. '|' .. tostring(r and r.aa) end)()"),
    # ---- package.loadlib（HOST 口子：形状照参考，消息是自家的）----
    ("loadlib-none", "package.loadlib()"),
    ("loadlib-one", "package.loadlib(1)"),
    ("loadlib-vals", "(function() local a, b, c = package.loadlib('x.so', 'y')"
     " return tostring(a) .. '|' .. tostring(c) end)()"),
]


# ===================== string.format（波 4）=====================
# 全部是**纯函数**：同一份程序、同一份输入 ⇒ 输出必须逐字节同。
# `%p` 只对 nil/数字/串（lua_topointer 返回 NULL 的那几类）测 "(null)" 分支，
# 指针值本身是地址 ⇒ 非确定性，不进网（C 档）。
FORMAT: list[tuple[str, str]] = [
    # ---- 整数族：d i u o x X × flags/宽度/精度 ----
    ("fm-int-plain", 'string.format("[%d][%i][%u][%o][%x][%X]", 42, 42, 42, 8, 255, 255)'),
    ("fm-int-neg", 'string.format("[%d][%i][%u][%o][%x]", -42, -42, -42, -8, -1)'),
    ("fm-int-min", 'string.format("[%d][%u][%x]", math.mininteger, math.mininteger, math.mininteger)'),
    ("fm-int-max", 'string.format("[%d][%u][%x]", math.maxinteger, math.maxinteger, math.maxinteger)'),
    ("fm-int-zero", 'string.format("[%d][%x][%o]", 0, 0, 0)'),
    ("fm-int-width", 'string.format("[%5d][%-5d][%05d][%+d][% d]", 42, 42, 42, 42, 42)'),
    ("fm-int-prec", 'string.format("[%.3d][%5.3d][%05.3d][%#x][%#o]", 42, 42, 42, 255, 8)'),
    ("fm-int-prec0", 'string.format("[%.0d][%.0x][%5.0o]", 0, 0, 0)'),
    ("fm-int-hash", 'string.format("[%#x][%#X][%#o][%#.0x]", 255, 255, 8, 0)'),
    ("fm-int-str", 'string.format("[%d][%x]", "42", "0x1f")'),
    ("fm-int-floatarg", 'string.format("[%d]", 42.9)'),
    ("fm-int-negzero", 'string.format("[%d][%x]", -0, -0)'),
    # ---- 浮点族：e E f g G ----
    ("fm-flt-plain", 'string.format("[%f][%e][%E][%g][%G]", 3.5, 3.5, 3.5, 3.5, 3.5)'),
    ("fm-flt-prec", 'string.format("[%.0f][%.3f][%.10f][%.2e][%.0g]", 3.14159, 3.14159, 3.14159, 3.14159, 3.14159)'),
    ("fm-flt-width", 'string.format("[%12.4f][%-12.4f][%012.4f][%+8.2e][% 8.2e]", 3.5, 3.5, 3.5, 3.5, 3.5)'),
    ("fm-flt-g-bound", 'string.format("[%g][%g][%g][%g][%g]", 0.0001, 0.00001, 100000, 1000000, 1e21)'),
    ("fm-flt-zero", 'string.format("[%f][%g][%e][%.0f]", 0, 0, 0, 0)'),
    ("fm-flt-negzero", 'string.format("[%f][%g][%a]", -0.0, -0.0, -0.0)'),
    ("fm-flt-inf", 'string.format("[%f][%g][%e][%x]", 1/0, 1/0, 1/0, 1/0)'),
    ("fm-flt-ninf", 'string.format("[%f][%g][%e]", -1/0, -1/0, -1/0)'),
    ("fm-flt-nan", 'string.format("[%f][%g][%e]", 0/0, 0/0, 0/0)'),
    ("fm-flt-big", 'string.format("[%.99f]", 1e308)'),
    ("fm-flt-99", 'string.format("[%.99f][%.99e][%.99g]", 0.1, 0.1, 0.1)'),
    ("fm-flt-round", 'string.format("[%.17g][%.0f][%.1f]", 1/3, 2.5, 2.5)'),
    ("fm-flt-hash", 'string.format("[%#.6g][%#.4e][%#8.3g]", 100, 100, 100)'),
    ("fm-flt-str", 'string.format("[%f]", "1e3")'),
    # ---- %a / %A（手写十六进制出码，不走 libc）----
    ("fm-hex-plain", 'string.format("[%a][%A]", 1, 1)'),
    ("fm-hex-frac", 'string.format("[%a]", 0.5) .. "|" .. string.format("[%a]", 1.25)'),
    ("fm-hex-neg", 'string.format("[%a][%A]", -27.5, -27.5)'),
    ("fm-hex-pow", 'string.format("[%a]", 2^100)'),
    ("fm-hex-inf", 'string.format("[%a]", 1/0)'),
    ("fm-hex-nan", 'string.format("[%a]", 0/0)'),
    ("fm-hex-mod", 'string.format("%5a", 1)'),
    # ---- %c ----
    ("fm-char-plain", 'string.format("[%c][%c]", 65, 97)'),
    ("fm-char-width", 'string.format("[%5c][%-5c]", 65, 65)'),
    ("fm-char-wrap", 'string.format("[%c]", 256)'),
    ("fm-char-neg", 'string.format("[%c]", -1)'),
    ("fm-char-str", 'string.format("[%c]", "66")'),
    ("fm-char-float", 'string.format("[%c]", 67.9)'),
    # ---- %q ----
    # 特殊字节一律用 string.char 拼：语料里少一层转义，就少一处会错的地方
    ("fm-quote-str", 'string.format("[%q]", string.char(34, 92, 78, 10, 13, 9, 7, 32, 127))'),
    ("fm-quote-ctl", 'string.format("[%q]", "x" .. string.char(1) .. "y" .. string.char(12) .. "z")'),
    ("fm-quote-digit", 'string.format("[%q]", "a" .. string.char(1) .. "2b")'),
    ("fm-quote-nul", 'string.format("[%q]", "a" .. string.char(0) .. "b")'),
    ("fm-quote-utf8", 'string.format("[%q]", string.char(0xE4, 0xB8, 0xAD))'),
    ("fm-quote-num", 'string.format("[%q %q %q]", 3, 3.5, -0.0)'),
    ("fm-quote-int-corner", 'string.format("[%q]", math.mininteger)'),
    ("fm-quote-inf", 'string.format("[%q %q %q]", 1/0, -1/0, 0/0)'),
    ("fm-quote-big", 'string.format("[%q]", 1e308)'),
    ("fm-quote-nil", 'string.format("[%q %q %q]", nil, true, false)'),
    ("fm-quote-tab", 'string.format("%q", {})'),
    ("fm-quote-mod", 'string.format("%5q", 1)'),
    # ---- %s ----
    ("fm-str-plain", 'string.format("[%s][%s]", "abc", "def")'),
    ("fm-str-width", 'string.format("[%10s][%-10s][%.2s]", "abc", "abc", "abc")'),
    ("fm-str-num", 'string.format("[%s][%s]", 42, 3.5)'),
    ("fm-str-nil", 'string.format("[%s]", nil)'),
    ("fm-str-bool", 'string.format("[%s]", true)'),
    ("fm-str-long", 'string.format("[%s]", string.rep("x", 200))'),
    ("fm-str-long-mod", 'string.format("[%250s]", string.rep("y", 200))'),
    ("fm-str-100", 'string.format("[%100s]", string.rep("z", 100))'),
    ("fm-str-99", 'string.format("[%s]", string.rep("w", 99))'),
    # **第二道逃生门的判据是内容而不是长度**：串长 5000 远超腾出的缓冲，摘掉
    # "无精度且 ≥100 就原样拼"那道门之后，snprintf 只写满缓冲、**返回值却是 5000**
    # ⇒ 长度照样对，尾巴却是补出来的 0。所以这一格必须比**整条相等**，
    # 光测 # 抓不到（波 4 负对照实测：只测长度时这条变异是盲区）。
    ("fm-str-hatch-content",
     'tostring(string.format("%99s", string.rep("q", 5000)) == string.rep("q", 5000))'),
    ("fm-str-hatch-tail",
     'tostring(string.format("%50s", string.rep("z", 3000)):sub(-8) == string.rep("z", 8))'),
    ("fm-str-nul", 'string.format("[%s]", "a" .. string.char(0) .. "b")'),
    ("fm-str-nul-mod", 'string.format("[%10s]", "a" .. string.char(0) .. "b")'),
    ("fm-str-meta", 'string.format("[%s]", setmetatable({}, {__tostring = function() return "MT" end}))'),
    ("fm-str-meta-num", 'string.format("[%s]", setmetatable({}, {__tostring = function() return 7 end}))'),
    ("fm-str-meta-bad", 'string.format("%s", setmetatable({}, {__tostring = function() return {} end}))'),
    # ---- %% 与字面量 ----
    ("fm-pct-pct", 'string.format("100%%")'),
    ("fm-pct-pct2", 'string.format("%%%%")'),
    ("fm-plain", 'string.format("no specs here")'),
    ("fm-empty", 'string.format("")'),
    ("fm-trailing-pct", 'string.format("x%%")'),
    # ---- 报错面 ----
    ("fm-bad-spec", 'string.format("%z", 1)'),
    ("fm-bad-spec-L", 'string.format("%L", 1)'),
    ("fm-bad-spec-n", 'string.format("%n", 1)'),
    ("fm-bad-spec-h", 'string.format("%h", 1)'),
    ("fm-no-value", 'string.format("%d %d", 1)'),
    ("fm-no-value-1", 'string.format("%d")'),
    ("fm-arg-type", 'string.format("%d", {})'),
    ("fm-arg-num-type", 'string.format("%f", {})'),
    ("fm-width-lead0", 'string.format("%099d", 1)'),
    # "宽度不许以 0 开头"这条规则**只有两位宽度的形状才分得出**：`%099s` 摘掉规则后
    # get2digits 吃掉 "09"、停在 '9' 上，照样报 invalid（两种实现同形）；
    # `%09s` 摘掉规则后停在 's' 上 ⇒ **放行**。波 4 负对照实测补的格子。
    ("fm-width-lead0-two", 'string.format("%09s", "x")'),
    ("fm-width-lead0-c", 'string.format("%05c", 65)'),
    ("fm-too-long", 'string.format("%" .. string.rep("9", 40) .. "d", 1)'),
    ("fm-bad-conv-spec", 'string.format("%.5d", 1)'),
    ("fm-bad-c-prec", 'string.format("%.5c", 65)'),
    # precision 闸门要**带宽度**的形状才分得出"跳过 . 与数字"和"只跳一个字符"：
    # `%.5c` 两种实现都报错（前者因精度、后者因停在 '5'），`%5.3c` 只有正确实现报。
    ("fm-bad-c-prec2", 'string.format("%5.3c", 65)'),
    # %% 的转义：`%%d` 必须出字面 "%d"，**不许**被读成一个真规格（那会去要实参）
    # Lua 源码里要写四个 %（两层转义：Lua 的 %%%% → 两个字符 %% → format 出字面 %）
    ("fm-pct-d", 'string.format("%%%%%%d|%%%%%%s|%%%%%%q", 7, "x", 8)'),
    ("fm-bad-s-flag", 'string.format("%+5s", "x")'),
    ("fm-bad-u-flag", 'string.format("%+5u", 5)'),
    ("fm-bad-x-flag", 'string.format("%+5x", 5)'),
    ("fm-bad-p-flag", 'string.format("%+5p", nil)'),
    # **%p 不进网**：串也是可回收对象 ⇒ `lua_topointer` 给的是**地址**，
    # 每次进程都不同（实测两侧只差地址）。只测它走 "(null)" 的那条分支
    # （nil/数/布尔），以及"修饰符作用在字符串上"的形状。
    ("fm-pct-nil", 'string.format("[%p][%p][%10p][%-10p]", nil, 1, nil, nil)'),
    ("fm-extra-args", 'string.format("[%d]", 1, 2, 3)'),
]


# ===================== string.rep 的上界（波 8：修 abort 时补的）=====================
# 这条以前**没有任何网**，于是进程 abort 也全绿：`string.rep('a', math.maxinteger, ',')`
# 把 `std::length_error` 抛穿 C 函数边界 ⇒ `std::terminate`。成因是上界判据写错，
# 而错法只在"恰好等号"那一格露出来（旧式 `n > (SIZE_MAX - l) / (l + sl)` 放行了
# l=1、sl=1、n=MAXINTEGER）。
#
# 参考的判据有**两道**，来自两个不同的地方，文案相同但**触发条件差一**：
#   ① str_rep 自己的 `(len + lsep) > MAX_SIZE / n`；
#   ② luaL 缓冲区增长（lauxlib.c newbuffsize）的 `sz >= MAX_SIZE - B->n`，
#      新缓冲 B->n == 0 ⇒ `total >= MAX_SIZE`。
# 所以下面按"哪一道挡的"分格点名生成：
#   rep-max      ②（total == MAX_SIZE）
#   rep-max-sep  ①（(1+1) > MAX_SIZE/n == 1）
#   rep-max-sep3 ①且**会回绕**（3*(MAXINT) 溢出 64 位）——摘掉 ① 之后 total 变成
#                一个"合法"的小值，落到分配失败 ⇒ 消息变 not enough memory，抓得住
#   rep-half     两条判据的**等号边界**：MAX_SIZE/(1<<62) == 1，`>` 放行、`>=` 报错
#   rep-max-1    两道都不挡 ⇒ 真去分配 8EB ⇒ not enough memory（原先 abort 的那格）
STRREP: list[tuple[str, str]] = [
    ("rep-max", 'string.rep("a", math.maxinteger)'),
    ("rep-max-sep", 'string.rep("a", math.maxinteger, "b")'),
    ("rep-max-sep3", 'string.rep("aa", math.maxinteger, "b")'),
    ("rep-half", 'string.rep("a", 1 << 62)'),
    ("rep-max-1", 'string.rep("a", math.maxinteger - 1)'),
    ("rep-min", 'string.rep("a", math.mininteger)'),
    ("rep-0", 'string.rep("a", 0)'),
    ("rep-empty-sep", 'string.rep("", 10, ".")'),
    ("rep-nul", '#string.rep("a", 5, string.char(0))'),
    ("rep-str-n", 'string.rep("a", "3")'),
]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=0)
    ap.add_argument("--side", default="ref")   # 收下但忽略（sides=1）
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    import os

    dirpath = os.path.dirname(os.path.abspath(a.out))
    write_mods(dirpath)
    write_fixtures(dirpath)
    prelude = PKG_PRELUDE.replace("@@DIR@@", dirpath + "/")
    body = prelude + LOAD_PRELUDE + "\n" + "\n".join(
        emit(TONUMBER) + emit(WARN) + emit(PKG) + emit(FORMAT) + emit(LOAD)
        + emit(STRREP))
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(DRIVER.replace("@@CASES@@", body))


if __name__ == "__main__":
    main()
