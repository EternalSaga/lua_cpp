#!/usr/bin/env python3
"""packgen — string.pack/packsize/unpack 差分语料（第十五张网 packdiff 的用例侧）。

**位置面只有一处**：`string.unpack` 的第三个实参，与它返回的"下一位置"。
DIALECT §2 把两者都定成 **0-based 偏移**（= 已消费字节数），也就是各比参考少一：
参考的 `posrelatI(...)-1` 换算完正好是本侧的 `str::posrelat0`，而末尾那句
`lua_pushinteger(L, pos + 1)` 在本侧直接写成 `pos`。其余一切（格式串、宽度、
对齐、端序、字节内容）**两侧同形**，不该有任何差别。

所以输出侧的角色标签就两条：unpack 的**最后一个**返回值是位置（`p`，比对时 +1
映回参考系），其余是普通值（`v`/`s`）。这一点由驱动保证，不靠生成器数下标。

覆盖的分支（每条都对应参考里一处，缺一条就是"看着绿其实没跑"）：
  * 全部选项 b B h H l L j J T f n d i I s c z x X 与端序/对齐 < > = ! ；
  * 宽度的边界：i0/i16 合法、i17 报 "integral size (17) out of limits [1,16]"；
  * 整数溢出两套：`integer overflow`（有符号）与 `unsigned overflow`，
    以及 size > 8 时的符号扩展（packint 的 neg 支）与
    "17-byte integer does not fit into Lua Integer"（unpackint 的查字节支）；
  * 对齐：`!N` 改 maxalign、`X` 从**下一个**选项取对齐（'c' 与 0 尺寸要报错）、
    非 2 的幂对齐报错；
  * 变长格式在 packsize 里报错（"variable-length format"），在 pack 里合法；
  * 'z' 的两条："string contains zeros"（打包侧）与
    "unfinished string for format 'z'"（解包侧）；
  * 'c' 缺尺寸、非法选项、"result too long"、"format result too large"；
  * 端序：'<' '>' '=' 与 native 的比较（本侧 native 是小端，见 init_header）。

**两条到不了的错误路径**（认下来，不留假格子；同 git:AGENTS.md §5"等价变异要报名"）：
  * `"result too long"`（pack 侧）：要 totalsize 逼近 2^63，而 pack 会**先把这些
    字节真的写进缓冲** ⇒ 先 OOM 才到那句检查。getnum 的夹取上限
    `(MAX_SIZE-9)/10 ≈ 9.2e17` 决定了单个选项也越不过去。
  * `"too many results"`（unpack 侧）：要结果数超过栈上限，而两侧上限本来就不同
    （参考 MAXSTACK = 1000000，本侧 `state::kMaxStack` = 1<<20 = 1048576）。
    这条与 table.unpack 的同一档是**同一条已登记偏差**（见 PLAN），
    语料只保证"合法的大结果数两侧同形"。
"""
import argparse
import random

SEP = "\x01"

# ---------- 格式串池 ----------
FMTS = [
    "", " ", "<", ">", "=", "!4", "!8", "!16", "!17", "!0", "!1", "!3", "!9",
    "b", "B", "h", "H", "l", "L", "j", "J", "T", "f", "n", "d",
    "i", "I", "i1", "i2", "i3", "i4", "i7", "i8", "i9", "i16", "i17", "i0",
    "I1", "I2", "I4", "I8", "I9", "I16", "I17",
    "c", "c0", "c1", "c3", "c8", "c255", "z", "s", "s1", "s2", "s4", "s8", "s17",
    "x", "xx", "X", "Xx", "Xc1", "Xi4", "Xs1",
    "q", "y", "Q", "i4q",
    "i4i4", "i1i1i1i1", "<i4f", ">i4f", "=d", "d d", "i4x", "xi4", "biBhH",
    "!4i1i4", "!8d", "!2h", "!1i4", ">I8I8", "<i2i2i2", "zab", "bz",
    "<z", ">z", "s2ab", "s4abcd", "c3ab", "c8abc", "ni4", "in", "nj", "Tj",
    "ii", "Ii", "ii1", "i1i", "ji", "ij",
    "i8i8i8", "i16", "I16", "i16i16",
    # 长尾：对齐不是 2 的幂、宽度数字大到溢出（这两条的文案有各自的坑，
    # 见 get_num_limit 与 get_details 的注释）
    "!3i4", "!9i4", "!5d", "!3i4i4", "!3", "!6", "!7i2",
    "i18446744073709551614", "I18446744073709551614", "i1i18446744073709551614",
    "c18446744073709551615", "i1i99999999999999999999",
]
# 打包实参池（整数边界 + 浮点 + 串 + 非数）
VALS = [
    "0", "1", "-1", "2", "127", "128", "-128", "-129", "255", "256", "257",
    "32767", "32768", "-32768", "-32769", "65535", "65536",
    "2147483647", "2147483648", "-2147483648", "-2147483649",
    "4294967295", "4294967296", "math.maxinteger", "math.mininteger",
    "math.maxinteger // 2", "math.mininteger // 2", "-(2^62)", "2^62",
    "3.5", "-3.5", "0.0", "-0.0", "1/0", "-1/0", "0/0", "1e300", "2^52",
    "1e19", "1e-19", "0.1",
    '""', '"a"', '"abc"', '"abcdefgh"', '"\\000"', '"a\\000b"', '"\\255\\000\\001"',
    '"12"', "nil", "true", "false", "{}", "print", "math",
]
# 解包用的原始字节（**故意与格式不匹配**，专撞"数据太短"那几条）
DATA = [
    '""', '"\\000"', '"\\001\\002"', '"\\000\\000\\000\\000"',
    '"\\255\\255\\255\\255\\255\\255\\255\\255"', '"\\255\\255\\255\\255\\255\\255\\255\\255\\255"',
    '"abcdef"', '"a\\000b"', '"\\003\\000\\000\\000abc"', '"\\003abc"',
    '"\\000\\000\\000\\000\\000\\000\\000\\000"', '"\\001\\002\\003\\004\\005\\006\\007\\008\\009\\010"',
    '"\\127\\127\\127\\127\\127\\127\\127\\127"',
    '"\\128\\128\\128\\128\\128\\128\\128\\128"',
    # 撞 unpackint 的"多出来的字节必须是符号扩展"那一支（size > 8）
    '"\\255\\000\\000\\000\\000\\000\\000\\000\\128"',
    '"\\001\\000\\000\\000\\000\\000\\000\\000\\255"',
    '"\\255\\255\\255\\255\\255\\255\\255\\127\\000\\000\\000\\000\\000\\000\\000\\000"',
    '"\\255\\255\\255\\255\\255\\255\\255\\128\\000\\000\\000\\000\\000\\000\\000\\000"',
    '"\\255\\255\\255\\255\\255\\255\\255\\255\\255\\255\\255\\255\\255\\255\\255\\255"',
    '"\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\128"',
]
# unpack 的起始位置（**参考坐标系**）：0 是"位置小于 1"的参数错，方言里
# 对应"位置是越界负数"，两侧都到不了 ⇒ 不进池子（改由 vm_tests 钉本侧行为）
POS = ["1", "2", "3", "5", "9", "-1", "-2", "-5", "999999999999",
       "-999999999999"]


class Side:
    def __init__(self, dialect: bool):
        self.d = 1 if dialect else 0

    def p(self, ref_pos: str) -> str:
        """unpack 的起始位置：正数 −1，0 与负数不变（strdiff 同一条映射）。"""
        if self.d == 0:
            return ref_pos
        v = int(ref_pos)
        return str(v - 1 if v > 0 else v)

    @property
    def sel0(self) -> int:
        return 1 - self.d


def lit(s: str) -> str:
    return '"' + s + '"'


def case_pack(side: Side, fmt: str, args: list) -> str:
    a = (", " + ", ".join(args)) if args else ""
    return f'case("K", function() F("s", string.pack({lit(fmt)}{a})) end)'


def case_size(side: Side, fmt: str) -> str:
    return f'case("P", function() F("c", string.packsize({lit(fmt)})) end)'


def case_round(side: Side, fmt: str, args: list) -> str:
    """pack 之后再 unpack：既验字节布局，也验"下一位置"= 已消费字节数。"""
    a = (", " + ", ".join(args)) if args else ""
    return f"""case("Q", function()
  local s = string.pack({lit(fmt)}{a})
  F("c", string.len(s)) F("s", s)
  all_u(string.unpack({lit(fmt)}, s))
  all_u(string.unpack({lit(fmt)}, s, {side.p("1")}))
  all_u(string.unpack({lit(fmt)}, s, -1))
end)"""


def case_unpack(side: Side, fmt: str, data: str, pos: str) -> str:
    return (f'case("U", function() all_u(string.unpack({lit(fmt)}, {data}, '
            f'{side.p(pos)})) end)')


def case_sizecmp(side: Side, fmt: str, args: list) -> str:
    """packsize 与 #pack 必须一致（定长格式）；变长格式两边都该报错。"""
    a = (", " + ", ".join(args)) if args else ""
    return f"""case("D", function()
  local ok1, n1 = pcall(string.packsize, {lit(fmt)})
  local ok2, s2 = pcall(string.pack, {lit(fmt)}{a})
  F("b", ok1) F("b", ok2)
  if ok1 and ok2 then F("b", n1 == string.len(s2)) end
end)"""


def pinned(side: Side) -> list:
    out = []
    for f in FMTS:
        out.append(case_size(side, f))
    # 每个单选项配一个"形状合适"的实参
    one_arg = {"b": "1", "B": "1", "h": "1", "H": "1", "l": "1", "L": "1",
               "j": "1", "J": "1", "T": "1", "f": "1", "n": "1", "d": "1",
               "i": "1", "I": "1", "s": '"ab"', "c": '"ab"', "z": '"ab"',
               "x": "", "X": "", "": ""}
    for f in FMTS:
        args = []
        if f in one_arg and one_arg[f]:
            args = [one_arg[f]]
        elif f in ("i4i4", "i1i1i1i1", "biBhH", "d d", "ii", "Ii", "ii1",
                   "i1i", "ji", "ij", "ni4", "in", "nj", "Tj", "i8i8i8",
                   "i16i16", ">I8I8", "<i2i2i2", "!4i1i4", "<i4f", ">i4f"):
            args = ["1"] * 8
        elif f in ("zab", "bz", "<z", ">z"):
            args = ['"ab"', '"b"']
        elif f in ("s2ab", "s4abcd", "c3ab", "c8abc"):
            args = ['"abcd"']
        elif f in ("i4x", "xi4"):
            args = ["1"]
        elif f in ("i16", "I16"):
            args = ["1"]
        out.append(case_pack(side, f, args))
        out.append(case_sizecmp(side, f, args))
    # 整数边界：每个宽度 × 该宽度的溢出点
    for f in ("b", "B", "h", "H", "i1", "I1", "i2", "I2", "i4", "I4",
              "i8", "I8", "i16", "I16", "j", "J", "l", "L", "T", "x"):
        for v in ("0", "1", "-1", "127", "128", "-128", "-129", "255", "256",
                  "math.maxinteger", "math.mininteger", "2^63", "-2^63",
                  "2^64", "1.5", '"3"', "nil"):
            out.append(case_pack(side, f, [v]))
    # 解包：每个宽度 × 每份原始数据 × 几个位置
    for f in ("b", "B", "h", "i4", "I4", "i8", "I8", "i16", "I16", "j", "J",
              "f", "d", "n", "c3", "z", "s1", "s4", "i1i1i1i1", "i4i4", ">i4",
              "<i4", "!4i1i4", "xx", "X"):
        for d in DATA:
            for p in ("1", "-1", "2", "999999999999"):
                out.append(case_unpack(side, f, d, p))
    # 端序与对齐的组合（同一批字节在 '>' 下必须反着读）
    for f in ("<i4", ">i4", "=i4", "i4", "<I8", ">I8", "<d", ">d", "<n", ">n",
              "!4i1i4", "!8i1i4", "!1i4", "!2i4", ">i2i2", "<i2i2"):
        for v in ("1", "-1", "2147483647", "-2147483648", "math.maxinteger",
                  "math.mininteger", "3.5", "0.0", "-0.0"):
            out.append(case_pack(side, f, [v]))
            out.append(case_size(side, f))
    # 'c'/'z'/'s' 的串长边界
    for f in ("c0", "c1", "c3", "c8", "z", "<z", "s1", "s2", "s4", "s8"):
        for v in ('""', '"a"', '"abc"', '"abcdefgh"', '"\\000"', '"a\\000b"'):
            out.append(case_pack(side, f, [v]))
            out.append(case_sizecmp(side, f, [v]))
    # 's' 的长度前缀装不下（"string length does not fit in given size"）：
    # 要 len >= 2^(size*8)，所以 s1 得喂 256 字节、s2 得喂 65536 字节
    for f, n in (("s1", 255), ("s1", 256), ("s1", 257), ("s2", 65535),
                 ("s2", 65536), ("s4", 1), ("I1", 3)):
        out.append(case_pack(side, f, [f"string.rep(\"a\", {n})"]))
        out.append(case_round(side, f, [f"string.rep(\"a\", {n})"]))
    # 宽度 > 8 的整数：packint 的符号扩展支 + unpackint 的"查多读字节"支
    for f in ("i9", "i16", "I9", "I16", "j9", "i9i9", "!16i16", ">i16", "<i16"):
        for v in ("0", "1", "-1", "math.maxinteger", "math.mininteger",
                  "2^63", "-2^63", "2^62"):
            out.append(case_pack(side, f, [v]))
            out.append(case_size(side, f))
    for f in ("i9", "i16", "I9", "I16", ">i16", "<i16", "i9i9"):
        for d in DATA:
            out.append(case_unpack(side, f, d, "1"))
    # 对齐与端序混排（'X' 从下一个选项取对齐）
    for f in ("X", "Xi4", "Xc1", "Xs1", "Xx", "i1X", "i1Xi4", "!4i1Xi4",
              "!8i1Xi4", "i4Xi4", "i1xi4Xi4", ">i1Xi4", "!1Xi4"):
        out.append(case_size(side, f))
        out.append(case_pack(side, f, ["1", "2", "3", "4"]))
        out.append(case_sizecmp(side, f, ["1", "2", "3", "4"]))
    # "format result too large"：getnum 的夹取上限是 (MAX_SIZE-9)/10 ≈ 9.2e17，
    # 所以单个 c 选项到不了 2^63；铺 11 个就翻过了 MAX_SIZE（2^63−1）。
    # 10 个是**合法**的边界对照（9223372036854775800），只算数不分配 ⇒ 跑得完。
    for n in (1, 9, 10, 11, 12):
        big = f"string.rep({lit('c922337203685477580')}, {n})"
        out.append(f'case("P", function() F("c", string.packsize({big})) end)')
    # **真去分配**的那几格（pack 侧、不是 packsize）：上界判据挡住了
    # packsize，但 pack 的路径是先算 total 再建缓冲 ⇒ 落到分配失败。
    # 参考报 `not enough memory`（**没有位置前缀**，与 luaL_error 那一族不同：
    # 它走的是 luaD_throw 的 memerrmsg）。本侧曾经在这里 abort
    # （`std::bad_alloc` 穿出 C 函数边界），所以这几格是"分配失败必须变成
    # Lua 错误"这条机制的判据，别删。
    for f in ("c922337203685477580", "c9223372036854775807",
              "c" + "9" * 18, "c4611686018427387904"):
        out.append(f'case("P", function() F({lit(f)}, string.pack({lit(f)}, "")) end)')
        out.append(f'case("P", function() F({lit(f)}, string.pack({lit(f)}, "a")) end)')
    return out


def rand_case(side: Side, rnd: random.Random) -> str:
    f = rnd.choice(FMTS)
    kind = rnd.randrange(6)
    if kind == 0:
        return case_pack(side, f, [rnd.choice(VALS) for _ in
                                   range(rnd.randrange(0, 5))])
    if kind == 1:
        return case_size(side, f)
    if kind == 2:
        return case_round(side, f, [rnd.choice(VALS) for _ in
                                    range(rnd.randrange(0, 4))])
    if kind == 3:
        return case_unpack(side, f, rnd.choice(DATA), rnd.choice(POS))
    if kind == 4:
        return case_sizecmp(side, f, [rnd.choice(VALS) for _ in
                                      range(rnd.randrange(0, 3))])
    # 先 pack 再拿那份字节去 unpack **别的**格式（撞"数据太短"与端序错读）
    g = rnd.choice(FMTS)
    a = ", ".join(rnd.choice(VALS) for _ in range(rnd.randrange(0, 3)))
    pre = f"local s = string.pack({lit(f)}{', ' + a if a else ''})\n  "
    return (f'case("W", function() {pre}'
            f'if string.len(s) > 0 then '
            f'all_u(string.unpack({lit(g)}, s, {side.p("1")})) end end)')


DRIVER = r"""-- packdiff 驱动（由 packgen.py 生成，勿手改）。两侧只差 unpack 的位置实参。
local SEP = "\1"
local SEL0 = @@SEL0@@
local idx = 0
local buf

local function esc(s)
  return (s:gsub("[\0-\31\128-\255]", function(c)
    return "\\" .. c:byte() .. ";" end))
end

-- 角色：p=位置（比对时 +1 映回参考系）、v=普通值、s=串（转义后）、
-- c=计数、b=布尔、t=类型名。nil/false 一律 "z"。
local function F(role, v)
  if v == nil or v == false then
    buf = buf .. SEP .. role .. "z"
  elseif role == "v" then
    if type(v) == "string" then buf = buf .. SEP .. "s" .. esc(v)
    else buf = buf .. SEP .. "v" .. tostring(v) end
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
    local m = tostring(msg)
    buf = buf .. SEP .. "X" .. esc(m:gsub("^[^:]*:%-?%d+: ", ""))
  end
  print(idx .. SEP .. tag .. buf)
end

-- unpack 的全部返回值：**最后一个数是"下一位置"**（角色 p），其余是普通值。
-- 这一点由位置决定而不是由格式决定，正是参考 str_unpack 的形状（它总把
-- pos 追加在末尾）。浮点结果永远是浮点（lua_pushnumber），所以 3 与 3.0
-- 分得开：tostring 在两侧都是 "3.0"。
local function all_u(...)
  local n = select("#", ...)
  F("c", n)
  for k = 0, n - 1 do
    local v = select(SEL0 + k, ...)
    F(k == n - 1 and "p" or "v", v)
  end
end
"""


def render(side: Side, cases: list) -> str:
    return DRIVER.replace("@@SEL0@@", str(side.sel0)) + "\n".join(cases) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=5)
    ap.add_argument("--n", type=int, default=400)
    ap.add_argument("--out", required=True)
    ap.add_argument("--side", choices=["ref", "our"], required=True)
    a = ap.parse_args()
    side = Side(a.side == "our")
    rnd = random.Random(a.seed * 6151)   # **两侧同一个种子**（见 utf8gen 注释）
    cases = pinned(side)
    while len(cases) < a.n:
        cases.append(rand_case(side, rnd))
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(render(side, cases[:max(a.n, len(cases))]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
