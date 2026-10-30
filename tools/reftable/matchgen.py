#!/usr/bin/env python3
"""matchgen — 模式匹配器差分语料生成（第十张网 matchdiff 的用例侧）。

产出的**不是**普通 Lua 测试程序，而是一份自带驱动的脚本：CASES 表 + 一个
把每条用例的结果按 DSL 打印出来的循环。两侧各生成一份，只差两处：

  * `SEL0`：`select(i, ...)` 的首个下标（参考 1 / 方言 0）；
  * `init`：位置实参按 `p>0 → p-1`（`p<=0` 原样）平移到各自坐标系——
    **两侧必须指到同一个字符**，否则比的是两个不同输入（第一版漏了这个
    判断，两侧都发平移后的值，假差异一片）。

输出格式（一行一个结果，字段用 \\x01 分隔；gmatch 每次匹配另起一行）：

    <idx> F <start> <end> <cap>*   find 命中（映射到参考系：1-based 闭区间）
    <idx> F -                      未命中
    <idx> M <cap>* | M -           match
    <idx> G <n>                    gmatch 命中数，紧跟 n 行 C
    <idx> C <cap>*                 gmatch 每次匹配的捕获
    <idx> S <result> <n>           gsub：结果串 + 替换次数
    <idx> X <msg>                  报错（chunk:line: 前缀两侧各自剥掉）

    <cap> = h <字符串> | p <位置> | n <空>    （h=文本捕获 p=位置捕获）

**为什么 gsub 不覆盖"替换串引用位置捕获"**：结果串里会混进位置数字，两侧
差 1 且与用户自己写的数字无法区分 ⇒ 不可机械映射。那一格由 vm_tests 的
V108 手工钉（`gsub("()", "%1")` 两侧各按自己的坐标系断言）。
"""
import argparse
import random

SEP = "\x01"

# 主语字母表：刻意含 NUL、高字节、空白、模式特殊字符
ALPHA = "abAB01 .-_<>=\x00\x80%()[]$?*"

# 模式原子（不含后缀）
ATOMS = [
    "a", "b", "A", "0", ".", "%a", "%A", "%d", "%s", "%S", "%w", "%p", "%.",
    "%-", "% ", "[abc]", "[^abc]", "[a-z]", "[A-Z0-9]", "[]a]", "[%]abc]",
    "[%.]", "[%-]", "%f[%a]", "%f[%w]", "%b()", "%b<>", "\\", "-", " ", "%(",
    ")", "[^%s]", "[%d%a]", "x", "%z",
]
SUFFIXES = ["", "", "", "*", "+", "-", "?"]

# 经典模式（官方套件与真实代码里长这样）
CLASSIC = [
    r"(%w+)%s*(=%s*)%s*(%w+)", r"^%s*(.-)%s*$", r"(%d+).(%d+).(%d+)",
    r"[%w_]+@[%w_]+", r"%f[%w]%w+%f[%W]", r"([%w%_]+)%s*=%s*([%w%s]*)",
    r"(.)", r"()", r"()()", r"(%a)(%b)(%c)", r"(%w+)%s+(%w+)", r"(.)(.)(.)",
    r"^(.-)$", r"(.*)", r"(.-)", r"(.+?)", r"a*b", r"a*b*c*", r"(a-)(b*)(c?)",
    r"%b()", r"(%b())", r"%f[%a]%a+", r"[^,]+", r"([^,]*),?()", r"$", r"^",
    r"", r"(%d%d)%d%d%-%d%d", r"(%a)%1", r"(%w)(%w)%1%2", r"%%", r"%%%",
    r"([abc])([def])?", r"(%a+)%s*(%d*)", r"(.)(.)()(%a)", r"%b()<>",
]

# **一定会报错**的畸形模式：九条 luaL_error 逐条要有用例走到。
# （随手撒的畸形串常常只是"匹配不上"而不是"报错"——第一版就是这样，
# 2000 例里 X 行为零，错误面完全没测到。）
# 下面的消息是**实测**出来的（不是按字面猜），两条容易记错的：
#   * `%f` 停在串的 NUL 上 ⇒ 报 "missing '['"；`%f[` 过了这一关、死在找不到
#     `]` ⇒ 报 "missing ']'"；
#   * `)` 不在 SPECIALS 里，所以 **find 不报错**（走普通子串查找），只有
#     `match`/`gsub` 恒进匹配器才报 "invalid pattern capture"。
BROKEN = [
    "%f",              # missing '[' after '%f' in pattern
    "%f[",             # malformed pattern (missing ']')
    "%f[a",            # malformed pattern (missing ']')
    "[a",              # malformed pattern (missing ']')
    "[",               # malformed pattern (missing ']')
    "a%",              # malformed pattern (ends with '%')
    "%",               # malformed pattern (ends with '%')
    "%b",              # malformed pattern (missing arguments to '%b')
    ")",               # invalid pattern capture（仅 match/gsub，find 走 plain）
    ")a",              # 同上
    "%9",              # invalid capture index %9
    "%0",              # invalid capture index %0
    "(a",              # unfinished capture（要主语里有 a 才走到）
    "(%a",             # unfinished capture
    "()" * 1 + "(a",   # unfinished capture
    "(((((((((((((((((((((((((((((((((((",  # too many captures
    "(a-)" * 60,       # pattern too complex（回溯深度撞 MAXCCALLS）
    "a" * 250 + "b",
]

# 替换串（含 %0/%%/%n 与三条错误形状）
REPLS = ["X", "", "%0", "%%", "[%1]", "%2%1", "%1%1", "a%", "%z", "%9",
         " ", "%1-", "<%0>", "%1%2%3", "[]"]

SUBJECTS = [
    "", "a", "ab", "abc", "hello world", "key = value", "a,b,,c",
    "2026-10-30", "x" * 20, "  spaced  ", "A1 b2 C3", "aaa", "()()",
    "<a><b></c>", "a\0b\0c", "\x80\x81", "%d%d", "k1=v1,k2=v2",
    "one two three four", "127.0.0.1", "  x", "x  ", "$end", "^start",
    "a\0", "\0", "x(y)z", "abcabcabc", "1,2,3",
]


def lua_str(b: str) -> str:
    """每个字节都写成 `\\ddd`。

    **ddd 是十进制**：5.5 的 `readdecesc`（llex.c:391）读的是 `r = 10*r + d`，
    八进制时代（5.4 及以前）的 `\\045` 在这里是 '-'（45）而不是 '%'（0o45=37）。
    本侧词法器照抄同一支（lua.lex:395），所以两侧一致——写错进制的后果不是
    假差异，而是**语料悄悄变成另一批字符串**：第一版八进制写法让 2000 例里
    九条模式错误一条都没走到（"错误面零覆盖"查了半天是生成器自己的锅）。
    逐字节全写 `\\ddd` 也顺带解决了"转义后紧跟数字会被吞"的歧义。
    """
    return '"' + "".join(f"\\{c:03d}" for c in b.encode("latin-1")) + '"'


def esc_atom(rnd: random.Random, chunk: str) -> str:
    """把主语里的一段变成一个**能匹配上它**的模式片段。"""
    out = []
    for ch in chunk:
        if ch in "^$*+?.([%-" and rnd.random() < 0.8:
            out.append("%" + ch)
        else:
            out.append(ch)
    return "".join(out)


def gen_pattern(rnd: random.Random, s: str) -> str:
    r = rnd.random()
    if r < 0.12:
        return rnd.choice(BROKEN)
    if r < 0.60 and s:  # 主语派生：保证命中率（纯随机模式几乎全是"未命中"）
        a = rnd.randrange(0, len(s) + 1)
        b = min(len(s), a + rnd.randrange(0, 4))
        chunk = esc_atom(rnd, s[a:b])
        style = rnd.randrange(6)
        if style == 0:
            return f"({chunk})"
        if style == 1:
            return "^" + chunk
        if style == 2:
            return chunk + "$"
        if style == 3:
            return f"({chunk})({chunk})" if chunk else "()"
        if style == 4:
            return chunk + rnd.choice(SUFFIXES)
        return chunk
    if r < 0.80:
        return rnd.choice(CLASSIC)
    out = []
    if rnd.random() < 0.15:
        out.append("^")
    for _ in range(rnd.randrange(1, 5)):
        if rnd.random() < 0.25:  # 捕获组
            inner = "".join(rnd.choice(ATOMS) + rnd.choice(SUFFIXES)
                            for _ in range(rnd.randrange(1, 3)))
            out.append("(" + ("" if rnd.random() < 0.2 else inner) + ")")
        else:
            out.append(rnd.choice(ATOMS) + rnd.choice(SUFFIXES))
    if rnd.random() < 0.1:
        out.append("$")
    return "".join(out)


def gen_subject(rnd: random.Random) -> str:
    if rnd.random() < 0.3:
        return rnd.choice(SUBJECTS)
    return "".join(rnd.choice(ALPHA) for _ in range(rnd.randrange(0, 11)))


def shift(p):
    """参考系位置 → 方言系（strdiff 的同一对换算）。None 透传。"""
    if p is None:
        return "nil"
    return str(p - 1 if p > 0 else p)


def pos(p, dialect: bool):
    """位置实参落到**哪一侧**：参考侧原样，本侧平移到方言系。"""
    return shift(p) if dialect else ("nil" if p is None else str(p))


def gen(seed: int, n: int, side: str, pick=None) -> str:
    rnd = random.Random(seed)
    dialect = side == "our"  # 只有位置实参随侧别平移
    cases = []
    for _ in range(n):
        s = gen_subject(rnd)
        p = gen_pattern(rnd, s)
        op = rnd.choice("ffmgssss")  # gsub 权重高：它是 add_value 那条支路
        # init 的分布决定这张网的成色：全给"越界大数"的话，find 一律直接
        # 返回未命中，匹配器根本没跑（第一版命中率 6% 就是这么来的）。
        if rnd.random() < 0.45:
            init = None
        elif rnd.random() < 0.75:  # 落在主语范围内（参考系）
            init = rnd.randrange(1, max(2, len(s) + 2))
        else:                      # 边界与越界
            init = rnd.choice([-9, -2, -1, 0, len(s) + 1, len(s) + 5, 7])
        f = [f'{{op="{op}"', f"s={lua_str(s)}", f"p={lua_str(p)}",
             f"init={pos(init, dialect)}"]
        if op == "s":
            kind = rnd.choice(["s", "s", "s", "n", "fn", "tb"])
            repl = rnd.choice(REPLS)
            # **模式里有 `()` 就整体退回安全形状**：位置捕获会混进结果串
            # （fn/tb 把捕获当值返回、%N 引用它，都一样不可映射），只留
            # %0/%%/字面量这三种不含捕获引用的替换。
            if "()" in p:
                kind = "s"
                repl = rnd.choice(["%0", "%%", "X", "", " "])
            f.append(f'rk="{kind}"')
            f.append(f"repl={lua_str(repl)}")
            f.append(f"numv={rnd.choice(['7', '-2', '0', '3.5'])}")
            # maxn 是**计数**不是位置，两侧同形，不映射
            maxn = rnd.choice([None, None, 0, 1, 2, 3, 99, -1])
            f.append(f"maxn={'nil' if maxn is None else maxn}")
        cases.append(", ".join(f) + "}")
    if pick:  # 归约用：只留指定编号（1-based，按完整序列生成后再挑）
        cases = [cases[i - 1] for i in pick if 0 < i <= len(cases)]
    body = ",\n  ".join(cases) if cases else ""
    return DRIVER.replace("@@SEL0@@", "0" if dialect else "1").replace(
        "@@CASES@@", body)


DRIVER = r"""-- matchdiff 驱动（由 matchgen.py 生成，勿手改）。两侧只差 SEL0 与位置实参。
local SEP = "\001"
local SEL0 = @@SEL0@@

local function fmt(...)
  local out = ""
  local n = select("#", ...)
  for i = SEL0, SEL0 + n - 1 do
    local v = select(i, ...)
    if type(v) == "string" then
      out = out .. "h" .. SEP .. v .. SEP
    elseif v == nil then
      out = out .. "n" .. SEP .. SEP
    else
      out = out .. "p" .. SEP .. tostring(v) .. SEP
    end
  end
  return out
end

local function err(m) return "X" .. SEP .. tostring(m) .. SEP end
local function first(a) return a end

local function findrest(ok, a, b, ...)
  if not ok then return err(a) end
  if a == nil then return "F" .. SEP .. "-" .. SEP end
  return "F" .. SEP .. tostring(a) .. SEP .. tostring(b) .. SEP .. fmt(...)
end

local function matchrest(ok, a, ...)
  if not ok then return err(a) end
  if a == nil and select("#", ...) == 0 then return "M" .. SEP .. "-" .. SEP end
  return "M" .. SEP .. fmt(a, ...)
end

local function dogmatch(c)
  local ok, it = pcall(string.gmatch, c.s, c.p, c.init)
  if not ok then return err(it) end
  local out, n, done = "", 0, false
  local function emit(...)
    if select("#", ...) == 0 then done = true return end
    n = n + 1
    out = out .. "\nC" .. SEP .. fmt(...)
    if n > 200 then done = true end  -- 本侧迭代器有 bug 时别把网拖死
  end
  while not done do
    -- 迭代**中途**也会报错（unfinished capture 之类），不包 pcall 的话
    -- 整个驱动就死了：两侧都死在同一处看着像"一致"，其实是网没张开。
    local okr, em = pcall(function() emit(it()) end)
    if not okr then  -- 中途报错也要把消息交出去比对（吞掉就是网自己漏了）
      return "G" .. SEP .. tostring(n) .. SEP .. out .. "\n" .. err(em)
    end
  end
  return "G" .. SEP .. tostring(n) .. SEP .. out
end

local function repl_of(c)
  if c.rk == "s" then
    return c.repl
  elseif c.rk == "n" then
    return c.numv
  elseif c.rk == "fn" then
    return function(...) return first(...) end
  else
    return {a = "A", b = "B", hello = "bye", [""] = "empty"}
  end
end

local function dogsub(c)
  local ok, r, n = pcall(string.gsub, c.s, c.p, repl_of(c), c.maxn)
  if not ok then return err(r) end
  return "S" .. SEP .. tostring(r) .. SEP .. tostring(n) .. SEP
end

local CASES = {
  @@CASES@@
}

local function run_one(c)
  if c.op == "f" then
    return findrest(pcall(string.find, c.s, c.p, c.init))
  elseif c.op == "m" then
    return matchrest(pcall(string.match, c.s, c.p, c.init))
  elseif c.op == "g" then
    return dogmatch(c)
  else
    return dogsub(c)
  end
end

local idx = 0
for i = SEL0, SEL0 + #CASES - 1 do
  local c = CASES[i]
  idx = idx + 1
  -- 兜底：任何一条用例都不许把驱动弄死（死了两侧都死，网就成了空的）
  local ok, line = pcall(run_one, c)
  print(tostring(idx) .. SEP .. (ok and line or err(line)))
end
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=5)
    ap.add_argument("--n", type=int, default=400)
    ap.add_argument("--side", choices=["ref", "our"], required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--pick", default="", help="逗号分隔的用例编号，归约用")
    a = ap.parse_args()
    pick = [int(x) for x in a.pick.split(",") if x]
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(gen(a.seed, a.n, a.side, pick))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
