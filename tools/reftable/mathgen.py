#!/usr/bin/env python3
"""mathgen — math 库差分语料（第十一张网 mathdiff 的用例侧）。

两个事实决定它长这样：

1. **math 没有位置参数**，所以两侧的程序除了 `SEL0` 完全相同。matchdiff 那套
   "位置实参各自平移"在这里**没有对象**——这也是官方 `math.lua` 的表达式可以
   **原样重放**的原因（`string.find` 那些就不行）。
2. **随机数不比值**（git:AGENTS.md §7：本侧引擎与参考不同形）。驱动对
   `math.random`/`math.randomseed` 只打印**与引擎无关的性质**（返回值个数、
   类型、是否落在请求的区间内、重播是否复现），不打印随机值本身；但**错误消息
   照比**（"interval is empty" / "wrong number of arguments" / 参数类型那些
   都是规格，跟引擎无关）。

用例两个来源：

  * 官方抽取（默认 200 条）：从 `math.lua` 里机械抽 `math.<fn>(<实参>)`，
    **只留实参全是字面量/常量的**（带变量的表达式在人家文件里是局部量，重放
    出来读的是本驱动的局部，两侧含义都可能不对，干脆不要）。
  * 随机对抗：从实参池抽 0..4 个实参（±0、inf、nan、mininteger、串、表、函数、
    带 `__lt` 的表、nil、缺席），专撞**结果类型规则**与**错误文案**。

输出 DSL（一行一例，字段以 \\x01 分隔）：

    <idx> R <ret>*        调用返回（**按真实返回个数**打标签）
    <idx> Q <n> <类型> …  随机数性质档（值的性质，不比值）
    <idx> X <msg>         报错
    <ret> = h<串> | d<tostring>,<math.type> | b<布尔> | t<类型名> | n<空>

`d` 里 `tostring` 与 `math.type` 一起打，才分得开 3 / 3.0 / -0.0 / -nan
（结果类型正是这个库的规格之一：`fmod(7,3)` 是整数、`abs("3")` 是浮点）。
"""
import argparse
import os
import random
import re

SEP = "\x01"

# 可调用项。random/randomseed 走"性质档"；四个常量由常量档单独覆盖。
FNS = ["abs", "acos", "asin", "atan", "ceil", "cos", "deg", "exp", "tointeger",
       "floor", "fmod", "frexp", "ult", "ldexp", "log", "max", "min", "modf",
       "rad", "sin", "sqrt", "tan", "type"]
CONSTS = ["pi", "huge", "maxinteger", "mininteger"]

# 实参池：数字覆盖整数/浮点/±0/无穷/NaN/边界整数，非数字覆盖强转与报错
VALUES = [
    "0", "1", "-1", "2", "3", "7", "-4", "0.5", "-0.5", "3.5", "-3.5", "2.5",
    "1e308", "-1e308", "1e-308", "1e308*1e308", "0.0", "-0.0", "0/0", "1/0",
    "-1/0", "math.pi", "-math.pi", "math.huge", "-math.huge",
    "math.maxinteger", "math.mininteger", "math.maxinteger - 1",
    "math.mininteger + 1", "math.maxinteger // 2", "2^52", "2^53", "2^63",
    "0x1p1023", "0x1.8p1", "100", "1000", "1023", "-1023", "1e15", "1e16",
    '"3"', '"3.5"', '" 3 "', '"3 "', '"x"', '""', '"+3"', '"0x10"', '"1e1"',
    '"\\u{e9}"', "nil", "true", "false", "{}", "{1}", "math", "print", "F", "S",
    "(function() return 1 end)", "MT", "0", "1", "-0",
]

# 官方表达式里"除 math.X 与字面量之外不许有别的东西"：先剥掉 math.X 与串，
# 还剩字母就说明引用了变量，丢掉。
_STRIP_OK = [(re.compile(r'math\.[A-Za-z_][A-Za-z_0-9]*'), ""),
             (re.compile(r'"[^"]*"'), ""),
             (re.compile(r"'[^']*'"), "")]

# 驱动自己占用的名字：harvest 官方局部量时避开，别让前置声明把驱动的局部盖掉
_DRIVER_LOCALS = {"SEP", "SEL0", "F", "S", "MT", "tag", "show", "err", "emit",
                  "randprops", "CASES", "idx", "ok", "line", "c", "i", "n",
                  "out", "v", "t", "tv", "a1", "a2", "a3", "a4"}


def lua_str(s: str) -> str:
    """逐字节 `\\ddd`（**十进制**，5.5 的 readdecesc，llex.c:391）。

    matchgen 里已经为这个付过学费：写成八进制不会报假差异，只会让语料悄悄变成
    另一批字符串。逐字节全写也顺带避开"转义后紧跟数字被吞"。
    """
    return '"' + "".join(f"\\{c:03d}" for c in s.encode("latin-1")) + '"'


def _literal_only(expr: str, allowed: set) -> bool:
    """表达式里除了 `math.X`、字面量与**已 harvest 的名字**，不许有别的东西。"""
    probe = expr
    for pat, sub in _STRIP_OK:
        probe = pat.sub(sub, probe)
    for name in sorted(allowed, key=len, reverse=True):
        probe = re.sub(r"\b%s\b" % re.escape(name), "", probe)
    return re.search(r"[A-Za-z_]", probe) is None


def _split_top(text: str) -> list:
    """按**顶层逗号**切（括号内/字符串内的不算），用于 `local a, b = e1, e2`。"""
    parts, depth, cur, instr = [], 0, "", None
    for ch in text:
        if instr:
            cur += ch
            if ch == instr:
                instr = None
            continue
        if ch in "\"'":
            instr = ch
            cur += ch
            continue
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append(cur.strip())
            cur = ""
            continue
        cur += ch
    if cur.strip():
        parts.append(cur.strip())
    return parts


def _strip_comment(line: str) -> str:
    """去掉行尾 `--` 注释（字符串里的不算）——否则注释里的字母会让 RHS 过不了筛。"""
    instr = None
    for i, ch in enumerate(line):
        if instr:
            if ch == instr:
                instr = None
            continue
        if ch in "\"'":
            instr = ch
        elif ch == "-" and i + 1 < len(line) and line[i + 1] == "-":
            return line[:i]
    return line


def harvest_locals(testsdir: str) -> list:
    """把官方 math.lua 顶部 `local X = <字面量表达式>` 那批搬进驱动当前置声明。

    为什么值得搬：官方 128 处 `math.*` 调用里，被"实参全是字面量"这条筛掉的
    几乎都引用 `maxint`/`minint`/`e50`/`floatbits` 这类**文件顶部就用字面量定义
    的局部量**——而 `minint`/`maxint` 正是边界值用例（`math.modf(minint)` 这种）。
    要处理的形状：`local<const> minint, maxint = math.mininteger, math.maxinteger`
    （`local` 与 `<const>` 之间可以没空格，且是多变量赋值）。
    只搬 RHS 也只依赖已搬名字的（按出现顺序，逐步放宽）。
    """
    src = open(os.path.join(testsdir, "math.lua"), encoding="utf-8",
               errors="replace").read()
    # 被**重新赋值过**的名字不许搬：官方文件里 `a,b = math.modf(minint)` 这种
    # 会改写早先的 `local a, b`，静态搬初值就等于拿错输入重放（两侧都错得一样，
    # 不会假差异，但那一条测的已经不是它测过的东西了）。
    assigned = {}
    for am in re.finditer(r"^\s*([A-Za-z_][A-Za-z_0-9]*(?:\s*,\s*[A-Za-z_][A-Za-z_0-9]*)*)\s*[^=<>~]",
                          src, re.M):
        for nm in _split_top(am.group(1)):
            assigned[nm] = assigned.get(nm, 0) + 1
    out, allowed = [], set()
    for m in re.finditer(
            r"^local\s*(?:<\w+>)?\s*([^=<>\n]+?)\s*(?:<\w+>)?\s*=\s*(.+)$", src, re.M):
        names = [n.strip() for n in _split_top(m.group(1))]
        values = _split_top(_strip_comment(m.group(2)))
        if not names or len(names) != len(values):
            continue  # 多对少（函数返回值）之类，形状不确定，丢掉
        ok = all(v not in _DRIVER_LOCALS and v not in allowed and
                 re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", v) for v in names)
        if not ok:
            continue
        # 名字被赋值过两次以上 ⇒ 文件里会改写它，搬初值会拿错输入（见上）
        if any(assigned.get(n, 0) > 1 for n in names):
            continue
        # 值是**函数引用**（`local random = math.random`）的不搬：本生成器只重放
        # `math.*` 调用，搬来用不上，还多占一个驱动局部
        if any(re.fullmatch(r"math\.(?!pi|huge|maxinteger|mininteger)[A-Za-z_]+",
                            v) for v in values):
            continue
        if not all(_literal_only(v, allowed) for v in values):
            continue
        for name, value in zip(names, values):
            allowed.add(name)
            out.append((name, value))
    return out


def official_cases(testsdir: str, limit: int, allowed: set) -> list:
    """从官方 math.lua 抽可重放的 `math.<fn>(...)` 表达式。

    括号自己数（正则不认嵌套）；跨行的调用实参多半带变量，直接放弃。
    **宁可少抽，也不要抽出两侧含义不同的东西。**
    """
    path = os.path.join(testsdir, "math.lua")
    src = open(path, encoding="utf-8", errors="replace").read()
    out, seen = [], set()
    for m in re.finditer(r"math\.[A-Za-z_][A-Za-z_0-9]*\(", src):
        expr_name = m.group(0)[5:-1]
        if expr_name in ("random", "randomseed"):
            continue  # 随机数不比值
        i, depth, j = m.end() - 1, 0, m.end() - 1
        while j < len(src):
            ch = src[j]
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0:
                    break
            elif ch == "\n":
                break
            j += 1
        if depth != 0:
            continue
        expr = src[m.start():j + 1]
        if not _literal_only(expr, allowed):
            continue
        if expr in seen:
            continue
        seen.add(expr)
        out.append(expr)
        if len(out) >= limit:
            break
    return out


def gen(seed: int, n: int, official: list, side: str = "our",
        prelude: list = ()) -> str:
    rnd = random.Random(seed)
    cases = []
    for expr in official:
        cases.append("{e=function() return " + expr + " end}")
    for _ in range(n):
        fn = rnd.choice(FNS)
        k = rnd.choice([0, 1, 1, 1, 2, 2, 2, 3, 4])
        args = [rnd.choice(VALUES) for _ in range(k)]
        cases.append('{' + 'f=math.%s, n=%d, %s}' %
                     (fn, k, ", ".join("a%d=%s" % (i + 1, a)
                                       for i, a in enumerate(args))))
    for c in CONSTS:  # 常量：值与类型都要对（huge 是浮点、maxinteger 是整数）
        cases.append("{e=function() return math.%s end}" % c)
    # 随机数性质档：实参形状照样要覆盖（区间、单 0、越界、非数、多参）
    for _ in range(max(16, n // 6)):
        fn = rnd.choice(["random", "randomseed"])
        k = rnd.choice([0, 1, 1, 1, 2, 2, 3])
        args = [rnd.choice(VALUES) for _ in range(k)]
        cases.append('{' + 'r=math.%s, n=%d, %s}' %
                     (fn, k, ", ".join("a%d=%s" % (i + 1, a)
                                       for i, a in enumerate(args))))
    for name, _value in prelude:
        # 每个搬来的定义都顺手当用例跑一遍：定义本身两侧不一致时，驱动会在
        # 构造期就死掉（两侧都死 = 网变瞎），有了这条就变成"某一行差异"。
        cases.append("{e=function() return " + name + " end}")
    body = ",\n  ".join(cases)
    head = "\n".join("local %s = %s  -- 搬自官方 math.lua" % (k, v)
                     for k, v in prelude)
    # 两侧唯一的差别就是 SEL0：math 没有位置实参，不需要 matchdiff 那套平移
    return DRIVER.replace("@@SEL0@@", "0" if side == "our" else "1").replace(
        "@@PRELUDE@@", head).replace("@@CASES@@", body)


DRIVER = r"""-- mathdiff 驱动（由 mathgen.py 生成，勿手改）。两侧只差 SEL0。
local SEP = "\001"
local SEL0 = @@SEL0@@
-- 实参池里的非数字符号：F/S 是函数与串，MT 是带 __lt 的表（max/min 会比较它）
local F = function() return 1 end
local S = "s"
local MT = setmetatable({}, {__lt = function() return true end,
                             __le = function() return true end})
@@PRELUDE@@

local function tag(v)
  local tv = type(v)
  if tv == "string" then
    return "h" .. SEP .. v .. SEP
  elseif tv == "number" then
    return "d" .. SEP .. tostring(v) .. "," .. tostring(math.type(v)) .. SEP
  elseif tv == "boolean" then
    return "b" .. SEP .. tostring(v) .. SEP
  elseif v == nil then
    return "n" .. SEP .. SEP
  else
    return "t" .. SEP .. tv .. SEP
  end
end

-- **按真实返回个数**打标签：把 pcall 的多返回值原样透传进来（`show(...)` 的
-- 参数就是它），否则"返回 1 个值"与"返回 2 个值且第二个是 nil"就分不开。
local function show(...)
  local out, n = "", select("#", ...)
  for i = SEL0, SEL0 + n - 1 do out = out .. tag(select(i, ...)) end
  return out
end

local function err(m) return "X" .. SEP .. tostring(m) .. SEP end

-- emit 的用法是 `emit(pcall(...))`：pcall 展开成 (ok, 全部返回值)，
-- 于是这里能数到真实的返回个数。
local function emit(ok, ...)
  if not ok then return err((...)) end
  return "R" .. SEP .. show(...)
end

-- 随机数：**不比值**，只比与引擎无关的性质（git:AGENTS.md §7）
local function randprops(ok, ...)
  if not ok then return err((...)) end
  local n = select("#", ...)
  local v = (...)
  local out = "Q" .. SEP .. tostring(n) .. SEP
  if v == nil then return out .. "nil" .. SEP end
  local t = math.type(v)
  out = out .. tostring(t) .. SEP
  if t == "float" then
    out = out .. tostring(v >= 0 and v < 1) .. SEP
  elseif t == "integer" then
    out = out .. "int" .. SEP
  else
    out = out .. tostring(type(v)) .. SEP
  end
  return out
end

local CASES = {
  @@CASES@@
}

local function run_one(c)
  if c.e then return emit(pcall(c.e)) end
  if c.r then
    if c.n == 0 then return randprops(pcall(c.r)) end
    if c.n == 1 then return randprops(pcall(c.r, c.a1)) end
    if c.n == 2 then return randprops(pcall(c.r, c.a1, c.a2)) end
    return randprops(pcall(c.r, c.a1, c.a2, c.a3))
  end
  if c.n == 0 then return emit(pcall(c.f)) end
  if c.n == 1 then return emit(pcall(c.f, c.a1)) end
  if c.n == 2 then return emit(pcall(c.f, c.a1, c.a2)) end
  if c.n == 3 then return emit(pcall(c.f, c.a1, c.a2, c.a3)) end
  return emit(pcall(c.f, c.a1, c.a2, c.a3, c.a4))
end

local idx = 0
for i = SEL0, SEL0 + #CASES - 1 do
  local c = CASES[i]
  idx = idx + 1
  -- 兜底：任何一条用例都不许把驱动弄死（两侧同时死在一处不是"一致"）
  local ok, line = pcall(run_one, c)
  print(tostring(idx) .. SEP .. (ok and line or err(line)))
end

-- 重播性（引擎无关的那条性质）：同种子必须给同序列
local x, y = math.randomseed(7)
local a1, a2, a3 = math.random(0), math.random(), math.random(1, 100)
math.randomseed(x, y)
print("REPLAY" .. SEP ..
      tostring(a1 == math.random(0) and a2 == math.random() and
               a3 == math.random(1, 100)) .. SEP .. tostring(math.type(x)) ..
      SEP .. tostring(math.type(y)) .. SEP)
-- 区间端点必须取到（拒绝采样写错会漏端点）
local okiv = true
for _, iv in ipairs({{a=1,b=1}, {a=0,b=0}, {a=-3,b=-1}, {a=1,b=2},
                     {a=-2,b=2}, {a=7,b=9}, {a=-1,b=0}}) do
  local seen = {}
  for _ = 1, 4000 do
    local r = math.random(iv.a, iv.b)
    if r < iv.a or r > iv.b then okiv = false end
    seen[r] = true
  end
  for v = iv.a, iv.b do if not seen[v] then okiv = false end end
end
print("INTERVALS" .. SEP .. tostring(okiv) .. SEP)
-- 逐位均衡（官方那组检验的简化版）
math.randomseed(12345)
local bits, N = 0, 20000
for _ = 1, N do
  local v = math.random(0)
  for b = 0, 62 do if v & (1 << b) ~= 0 then bits = bits + 1 end end
end
local rate = bits / (N * 63)
print("BITRATE" .. SEP .. tostring(rate > 0.48 and rate < 0.52) .. SEP)
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=5)
    ap.add_argument("--n", type=int, default=400)
    ap.add_argument("--out", required=True)
    ap.add_argument("--side", choices=["ref", "our"], required=True)
    ap.add_argument("--official", type=int, default=200,
                    help="从官方 math.lua 抽多少条表达式（0 = 不抽）")
    ap.add_argument("--testsdir", default="")
    a = ap.parse_args()
    tests = a.testsdir
    if not tests:
        here = os.path.dirname(os.path.abspath(__file__))
        p = os.path.join(here, "..", ".testsdir")
        tests = open(p).read().strip() if os.path.exists(p) else ""
    prelude, off = [], []
    if a.official and tests:
        prelude = harvest_locals(tests)
        off = official_cases(tests, a.official,
                             {k for k, _ in prelude})
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(gen(a.seed, a.n, off, a.side, prelude))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
