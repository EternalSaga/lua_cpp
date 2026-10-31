#!/usr/bin/env python3
"""utf8gen — utf8 库差分语料（第十四张网 utf8diff 的用例侧）。

**两侧各生成一份程序**，同源于一份"抽象用例"（一律用**参考坐标系**表达位置）。
渲染时对方言侧做一件事：**正数位置 −1，0 与负数不变**（与 strdiff 同一条映射；
DIALECT §2 的 utf8 行）。区间**保持闭**——`find` 的半开区间是刻意例外，不扩散到
utf8，所以 `utf8.offset` 让出的仍是 (起, 止) 两个闭端点，只是各减一。

输出侧的映射靠**角色标签**（这是这张网与 strdiff 的唯一形状差别）：驱动把每个
返回值按"它是不是位置"打标签，`p` = 位置（比对时 +1 映回参考系）、`c` = 计数、
`i` = 码位、`s` = 串、`n` = 类型名。为什么不用 strdiff 那种"按字段序号映射"：
`utf8.len` 成返回 (计数)，败返回 (nil, 位置)——**同一个字段在两条分支里角色不同**，
按序号映射会把它算错。

刻意覆盖的东西（每条都对应参考里一个分支，缺一条就是"看着绿其实没跑"）：
  * `u_posrelat` 的四支：正数、0、范围内负数、越界负数（越界在参考里返回 0 让
    `1 <= posi` 失败 ⇒ 报参数错，本侧返回 −1 让 `i0 >= 0` 失败，同一件事）；
  * `utf8_decode` 的六支：ASCII、≥0xFE、续字节非法、过长编码（limits[]）、
    >MAXUTF、strict 下的 >MAXUNICODE 与代理对；
  * `utf8.char` 的边界是 **MAXUTF(0x7FFFFFFF) 而不是 MAXUNICODE**（代理对与
    0x110000 都合法，实测）；
  * `utf8.offset` 的 n==0 / n<0 / n>0 三条走法 + "没找到交回 fail" +
    (起,止) 两个端点（单字节字符两者相同）；
  * `utf8.codes` 的迭代器**被手工调用**（官方 utf8.lua:140 就干这事，所以状态
    必须读实参而不是闭包上值）；
  * `charpattern` 本身（参考那个模式串里有真 NUL 与六个十六进制转义）。
"""
import argparse
import random

SEP = "\x01"

# ---------- 被测串（**两侧同一份字面量**：串不是位置，不该被平移） ----------
# 每个都带注释说明它钉的是参考的哪一支。
STRS = [
    ('""', "空串：len=0、codes 零次、offset(1) 是 fail"),
    ('"abc"', "纯 ASCII"),
    ('"\\195\\191"', "U+00FF：两字节上界（\\xC3\\xBF）"),
    ('"\\194\\128"', "U+0080：两字节下界（\\xC2\\x80）"),
    ('"\\224\\160\\128"', "U+0800：三字节下界"),
    ('"\\239\\187\\191"', "U+FFFF"),
    ('"\\240\\166\\167\\186"', "U+269FA 𦧺：合法四字节（官方 utf8.lua 用它测钩子）"),
    ('"\\244\\166\\176\\186"',
     "四字节但码位 0x126D9A > MAXUNICODE：strict 拒、lax 收"),
    ('"\\244\\159\\191\\191"', "U+10FFFF：最大合法码位"),
    ('"\\244\\160\\128\\128"', "U+110000：越界，strict 拒、lax 收"),
    ('"\\237\\160\\128"', "U+D800 代理对：strict 拒、lax 收"),
    ('"\\192\\128"', "过长编码（U+0000 的两字节写法）：两支都拒"),
    ('"\\255"', "0xFF：≥0xFE，压根不是合法首字节"),
    # charpattern 的首字节上界是 **0xFD**（不是 0xF4）：它按"长度上像一整个字符"
    # 来切，不管码位合不合法。所以下面这些串 charpattern 要匹配、而 utf8.len
    # 要拒——两件事必须分开才说明 charpattern 的上界没被"顺手收紧"。
    ('"\\245\\128\\128\\128"', "F5 80 80 80：首字节在 C2-FD 档内、码位越界"),
    ('"\\253\\191\\191\\191\\191\\191"', "FB BF×5：六字节首字节，charpattern 一次吃掉整串"),
    ('"\\253"', "FB 单独一个字节（后面什么都没有）"),
    ('"\\252\\128\\254"', "FA 80 + FE：AA 档续字节 + 六字节上界"),
    ('"\\128"', "单个续字节：codes 的首字节检查、offset 的报错"),
    ('"\\194"', "截断的两字节序列（缺续字节）"),
    ('"\\224\\160"', "截断的三字节序列"),
    ('"a\\128b"', "夹在中间的杂散续字节"),
    ('"a\\000b"', "内嵌 NUL：长度按字节，且 charpattern 要能匹配它"),
    ('"a\\206\\177\\128\\240\\166\\167\\186\\255"', "混合：合法+杂散续字节+四字节+非法"),
]
# 参与随机组合的"合法串"（round-trip 用例要用：char(codepoint(s)) == s）
VALID = ['""', '"abc"', '"\\194\\128"', '"\\224\\160\\128"',
         '"\\240\\166\\167\\186"', '"a\\206\\177\\244\\159\\191\\191b"']

# ---------- 位置池（**参考坐标系**；渲染时方言侧 −1） ----------
# 0 与负数**不平移**，所以它们天然是"两侧同形"的对照格。
# **池子里刻意没有 0**：参考的 `utf8.len(s, 0, …)` 是"位置小于 1"的参数错，
# 而方言的 0 就是首字节（合法）。同一个字面量在两侧不是同一个意图 ⇒ 不属于
# 差分网能表达的东西，改由 vm_tests 直接钉本侧行为。
POS = ["1", "2", "3", "4", "5", "7", "-1", "-2", "-3", "-5", "-9",
       "999999999999", "-999999999999"]
# utf8.offset 的第二参 n 是**第几个字符**（计数），不是位置 ⇒ **两侧不平移**。
# 参考 n=0 是"取 i 所在的那个字符"，n=1 是"第一个字符"；本侧同义（实测
# `utf8.offset("abc", 1)` 参考交回 1、本侧交回 0，正是差一的位置映射）。
OFFN = ["0", "1", "2", "3", "4", "-1", "-2", "-4", "-9", "999999999999",
        "-999999999999"]
# 码位池（utf8.char）：边界全在 MAXUTF 附近，**不在 MAXUNICODE**
CODES = ["0", "1", "0x7F", "0x80", "0x7FF", "0x800", "0xFFFF", "0xD7FF",
         "0xD800", "0xDFFF", "0x10FFFF", "0x110000", "0x7FFFFFFE",
         "0x7FFFFFFF", "0x80000000", "-1", "math.mininteger",
         "math.maxinteger"]
NONNUM = ['"3"', '"3.5"', '"x"', "nil", "true", "false", "{}", "print",
          "3.0", "3.5", "0/0", "1/0"]
LAX = ["true", "false", "nil", "0", '""', "{}"]


class Side:
    """把"参考坐标系的位置"渲染成某一侧的字面量。"""

    def __init__(self, dialect: bool):
        self.d = 1 if dialect else 0

    def p(self, ref_pos: str) -> str:
        """位置实参：正数 −1，0 与负数不变（与 strdiff 同一条映射）。"""
        if self.d == 0:
            return ref_pos
        try:
            v = int(ref_pos)
        except ValueError:
            return ref_pos  # 表达式（不是字面量）不渲染，语料里不该有
        return str(v - 1 if v > 0 else v)

    def cur(self, ref_ctl: str) -> str:
        """`utf8.codes` 迭代器的**控制变量**：一律 −1（与 `p` 不同！）。
        参考让出的是"本字符的 1-based 起点"，下一轮把它**当 0-based 下标**用；
        本侧让出 0-based 起点，迭代器内部要 +1 才走到下一个字符（见 lua.libs 的
        c_codes_aux）。于是参考的初值 0 对应本侧的 −1——`p` 那条"0 不变"在这里
        会把它留在原地，实测 `f("abc", 0)` 参考交回首字符、本侧交回第二个字符。
        """
        if self.d == 0:
            return ref_ctl
        return str(int(ref_ctl) - 1)

    @property
    def sel0(self) -> int:
        """`select(i, ...)` 取首个的下标（参考 1 / 方言 0）。"""
        return 1 - self.d


# ---------- 用例 ----------
def case_len(side: Side, s: str, i: str, j: str, lax: str) -> str:
    return (f'case("L", function() local a, b = utf8.len({s}, '
            f'{side.p(i)}, {side.p(j)}, {lax}) F("c", a) F("p", b) end)')


def case_cp(side: Side, s: str, i: str, j: str, lax: str) -> str:
    return (f'case("C", function() all_i(utf8.codepoint({s}, '
            f'{side.p(i)}, {side.p(j)}, {lax})) end)')


def case_off(side: Side, s: str, n: str, i: str) -> str:
    # n 是**计数**（第几个字符），不平移；i 才是位置
    return (f'case("O", function() local a, b = utf8.offset({s}, '
            f'{n}, {side.p(i)}) F("p", a) F("p", b) end)')


def case_char(side: Side, codes: list) -> str:
    args = ", ".join(codes)
    # 第二个字段顺手验"char 的结果能被 len 读回去"（位置按两侧各自渲染）
    return (f'case("H", function() F("s", utf8.char({args})) '
            f'F("c", utf8.len(utf8.char({args}), {side.p("1")}, -1, true)) end)')


def case_codes(side: Side, s: str, lax: str) -> str:
    # 迭代器**手工调**（官方 utf8.lua:140 的形状）+ 正常 for 循环各一遍。
    # 控制变量用 side.cur()（一律 −1），不是 side.p()：见 Side.cur 的注释。
    return f"""case("S", function()
  local n = 0
  for p, c in utf8.codes({s}, {lax}) do F("p", p) F("i", c) n = n + 1 end
  F("c", n)
  local f = utf8.codes({s}, {lax})
  F("t", type(f)) F("p", select({side.p("3")}, f({s}, {lax})))
  local x, y = f({s}, {side.cur("0")})
  F("p", x) F("i", y)
  local x2 = f({s}, {side.cur("999999999999")})
  F("p", x2)
  local x3 = f({s}, {side.cur("1")})
  F("p", x3)
end)"""


def case_pat(side: Side, s: str) -> str:
    return (f'case("A", function() '
            f'F("c", select("#", string.gsub({s}, utf8.charpattern, "."))) '
            f'F("s", string.gsub({s}, utf8.charpattern, ".")) '
            f'F("s", string.match({s}, "^" .. utf8.charpattern .. "$")) '
            f'F("c", string.len(utf8.charpattern)) end)')


def case_rt(side: Side, s: str) -> str:
    """round-trip：char(codepoint(s)) 要等于 s（只挑合法串，否则两边都报错）。"""
    return (f'case("R", function() '
            f'local ok, r = pcall(function() return utf8.char('
            f'all_ret(utf8.codepoint({s}))) end) '
            f'F("b", ok) if ok then F("s", r == {s}) end end)')


def case_mixed(side: Side, s: str, lax: str) -> str:
    """把三个函数串起来：len 报的位置要能被 offset/codepoint 认出来。"""
    return f"""case("M", function()
  local ok, n, pos = pcall(function() local a, b = utf8.len({s}, {side.p("1")}, -1, {lax}) return a, b end)
  F("b", ok) F("c", n) F("p", pos)
  if ok and n then
    for k = 0, n - 1 do
      -- k + 1 是**第几个字符**（计数），两侧同形，不平移
      local i, e = utf8.offset({s}, k + 1)
      F("p", i) F("p", e)
      if i then F("c", utf8.len({s}, i, e, {lax})) end
    end
  end
end)"""


def pinned(side: Side) -> list:
    """固定用例：每条对应参考里一个分支，随机档撞不到就得靠它们。"""
    out = []
    # 位置换算的各支（1↔0 的对应、闭区间反向、越界正数、范围内负数、越界负数）
    for i, j in [("1", "-1"), ("1", "1"), ("2", "2"), ("1", "2"), ("2", "1"),
                 ("-1", "-1"), ("-2", "-1"), ("-9", "-1"), ("1", "999999999999"),
                 ("999999999999", "-1"), ("-999999999999", "-1"),
                 ("3", "2"), ("4", "3"), ("4", "4"), ("5", "-1")]:
        out.append(case_len(side, '"a\\206\\177\\240\\166\\167\\186"', i, j,
                            "false"))
    # 每个串的 len/codepoint/offset（strict 与 lax 各一遍）
    for lit, _why in STRS:
        for lax in ("false", "true"):
            out.append(case_len(side, lit, "1", "-1", lax))
            out.append(case_cp(side, lit, "1", "-1", lax))
            for n in ("0", "1", "2", "-1", "-2"):
                out.append(case_off(side, lit, n, "1"))
    # char 的边界（MAXUTF 而不是 MAXUNICODE）
    for c in CODES:
        out.append(case_char(side, [c]))
    out.append(case_char(side, []))
    out.append(case_char(side, ["0x41", "0x42"]))
    out.append(case_char(side, ["0x10FFFF", "0x7F", "0x80"]))
    # char 的非数实参（报错文案是规格）
    for c in NONNUM:
        out.append(case_char(side, [c]))
    # codes 的三种调用形状 + 首字节是续字节
    for lit, _why in STRS:
        for lax in ("false", "true"):
            out.append(case_codes(side, lit, lax))
    for lit, _why in STRS:
        out.append(case_pat(side, lit))
    for lit in VALID:
        out.append(case_rt(side, lit))
        for lax in ("false", "true"):
            out.append(case_mixed(side, lit, lax))
    # 非串实参（checklstring 的文案）
    for v in ("nil", "3", "{}", "true"):
        out.append(case_len(side, v, "1", "-1", "false"))
        out.append(case_off(side, v, "1", "1"))
    return out


def rand_case(side: Side, rnd: random.Random) -> str:
    lit = rnd.choice(STRS)[0]
    kind = rnd.randrange(9)
    if kind == 0:
        return case_len(side, lit, rnd.choice(POS), rnd.choice(POS),
                        rnd.choice(LAX))
    if kind == 1:
        return case_cp(side, lit, rnd.choice(POS), rnd.choice(POS),
                       rnd.choice(LAX))
    if kind == 2:
        return case_off(side, lit, rnd.choice(OFFN), rnd.choice(POS))
    if kind == 3:
        k = rnd.randrange(0, 4)
        codes = [rnd.choice(CODES + NONNUM) for _ in range(k)]
        return case_char(side, codes)
    if kind == 4:
        return case_codes(side, lit, rnd.choice(LAX))
    if kind == 5:
        return case_pat(side, lit)
    if kind == 6:
        return case_rt(side, rnd.choice(VALID))
    if kind == 7:
        return case_mixed(side, lit, rnd.choice(LAX))
    # 位置是"别的函数的返回值"：本侧库已经返回 0-based，直接喂给下一个位置参数
    # （这正是转换器"只平移键不平移值"那条规则的运行时对照）
    return f"""case("V", function()
  local p = utf8.offset({lit}, 1)
  F("p", p)
  if p then F("c", utf8.len({lit}, p, p, true)) F("i", utf8.codepoint({lit}, p)) end
  local q = utf8.offset({lit}, -1)
  F("p", q)
  if q then F("c", utf8.len({lit}, q, -1, true)) end
end)"""


DRIVER = r"""-- utf8diff 驱动（由 utf8gen.py 生成，勿手改）。两侧只差位置字面量与 SEL0。
local SEP = "\1"
local SEL0 = @@SEL0@@
local idx = 0
local buf

local function esc(s)
  return (s:gsub("[\0-\31\128-\255]", function(c)
    return "\\" .. c:byte() .. ";" end))
end

-- F(角色, 值)：角色 p=位置（比对时 +1 映回参考系）、c=计数、i=码位、
-- s=串、b=布尔、t=类型名。nil/false 一律打 "z"：于是 utf8.len 失败时的
-- (nil, 位置) 打成 "cz p<n>"，成功时打成 "c<n> pz"——**同一字段两条分支角色
-- 不同**，这正是 strdiff 那种"按字段序号映射"办不到的地方。
local function F(role, v)
  if v == nil or v == false then
    buf = buf .. SEP .. role .. "z"
  elseif role == "s" then
    buf = buf .. SEP .. "s" .. esc(tostring(v))
  elseif role == "b" then
    buf = buf .. SEP .. "b" .. (v and "1" or "0")
  elseif role == "t" then
    buf = buf .. SEP .. "t" .. tostring(v)
  else
    buf = buf .. SEP .. role .. tostring(v)
  end
end

local function case(tag, f)
  idx = idx + 1
  buf = ""
  local ok, msg = pcall(f)
  if not ok then
    -- 报错文案里的 chunkname:行号 由网统一剥掉；这里只留消息本体
    local m = tostring(msg)
    buf = buf .. SEP .. "X" .. esc(m:gsub("^[^:]*:%-?%d+: ", ""))
  end
  print(idx .. SEP .. tag .. buf)
end

-- 把所有返回值摊开打码位（utf8.codepoint 的返回个数是规格的一部分）
local function all_i(...)
  local n = select("#", ...)
  F("c", n)
  for k = 0, n - 1 do F("i", select(SEL0 + k, ...)) end
end
-- 同上，但把结果**当一个串**返回（round-trip 用）
local function all_ret(...) return ... end
"""


def render(side: Side, cases: list) -> str:
    head = DRIVER.replace("@@SEL0@@", str(side.sel0))
    return head + "\n".join(cases) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=5)
    ap.add_argument("--n", type=int, default=300)
    ap.add_argument("--out", required=True)
    ap.add_argument("--side", choices=["ref", "our"], required=True)
    a = ap.parse_args()
    side = Side(a.side == "our")
    # **两侧同一个种子**：随机的必须是"抽象用例"，只有渲染不同。第一版给种子
    # 加了 side 偏移，于是两侧跑的根本不是同一批用例，行数都对不上。
    rnd = random.Random(a.seed * 7919)
    cases = pinned(side)
    while len(cases) < a.n:
        cases.append(rand_case(side, rnd))
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(render(side, cases[:max(a.n, len(cases))]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
