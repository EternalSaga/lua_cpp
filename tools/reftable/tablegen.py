#!/usr/bin/env python3
"""tablegen — table 库差分语料生成（第十三张网 tablediff 的用例侧）。

**两侧各生成一份程序**，同源于"抽象用例"（一律用**参考坐标系**表达：序列就是
`t[1..n]`）。渲染时对方言侧做一件事：**所有整数键 −1**（ADR-0012 §1——表键平移
对全体整数成立，含负数与 0，这一点与字符串库的 `p>0` 条件式映射不同）。

输出侧的映射靠一个常量 `SH`（参考 0 / 方言 1）：
  * 报错文案里的 "at index N" 是**表下标**（站点 #10）⇒ 加回 SH；
  * 元方法日志里记的键、以及 `__index` **返回的值**（若它由键派生）同理；
  * 而 `#t`、`pack.n`、比较次数、`select('#',…)` 是**计数**，两侧同值，不动。

不生成的东西（以及为什么）：
  * **`pairs`/`next` 的整数键遍历序**——git:AGENTS.md §3：整数键顺序跨方言不可比，
    那是 orderdiff 的地盘；
  * **排序数组 > 40 个元素**——参考的随机主元要到 n > 128 才可能被启用，而它的
    随机源每进程都不同（连参考自己都不复现）。40 既避开那一档，又足够让
    partition 的两条 `invalid order function` 与"只有 2/3 个元素就返回"的短路
    都走到；
  * **键 minI**——方言侧无法表示（minI − 1 下溢），见 ADR-0012 §1 推论 2；
  * **循环变量当下标**——会把"平移的是键还是计数"糊掉，所以建表与读表全部
    展开成字面量下标（第一版用循环写出过假差异）。
"""
import argparse
import random
import re

SEP = "\001"

# ---------- 元素值字面量（值本身不映射） ----------
VALS = ['"a"', '"bb"', '"Z"', "1", "2", "0", "-1", "1.5", "true", "false",
        '"10"', '"-"', "{}", "print", "3", '"zz"']
STRISH = ['"a"', '"bb"', "1", "2", '"10"', "0", '"1"']     # 可 concat 的
BADISH = ["{}", "print", "true", "nil", "{}", "3.5"]        # 不可 concat 的


def val(rnd: random.Random, *, concatable: bool = False) -> str:
    if concatable and rnd.random() < 0.7:
        return rnd.choice(STRISH)
    if rnd.random() < 0.12:
        return rnd.choice(BADISH)
    return rnd.choice(VALS)


class Side:
    """把"参考坐标系的整数"渲染成某一侧的字面量。"""

    def __init__(self, dialect: bool):
        self.d = 1 if dialect else 0

    def k(self, ref_index: int) -> str:
        """表键 / 位置实参：全体 −1（含 0 与负数）。"""
        return str(ref_index - self.d)

    @property
    def shift(self) -> int:
        return self.d

    @property
    def sel0(self) -> int:
        """`select(i, ...)` 的首个下标（参考 1 / 方言 0）——与 `d` **相反**。"""
        return 1 - self.d


# ---------- 表形状 ----------
def shape(rnd: random.Random, maxlen: int = 6):
    """[(参考系下标, 值字面量)]，含"内部有洞"的形状（洞的位置决定 `#t` 的
    搜索结果，正是 ADR-0012 站点 #1 的正面靶子）。"""
    n = rnd.randrange(0, maxlen + 1)
    holes = set()
    if n >= 3 and rnd.random() < 0.4:
        holes = {rnd.randrange(1, n + 1) for _ in range(rnd.randrange(1, 3))}
    return [(i, val(rnd, concatable=rnd.random() < 0.6))
            for i in range(1, n + 1) if i not in holes]


def render_table(side: Side, items) -> list:
    lines = ["local t = {}"]
    for idx, v in items:
        lines.append(f"t[{side.k(idx)}] = {v}")
    return lines


def meta_of(side: Side, rnd: random.Random):
    """随机挑一种"半吊子元表"（checktab 的靶子）与元方法副作用组合。"""
    kind = rnd.choice(["none"] * 3 + ["index", "newindex", "len", "il", "all"])
    if kind == "none":
        return None
    sh = side.shift
    parts = []
    if kind in ("index", "il", "all"):
        # 键与**返回值**都要 +SH：返回值若由键派生，两侧就不是同一份数据了
        parts.append('__index = function(_, k) log.s = log.s .. "g" ..'
                     f' tostring(k + {sh}) .. ";" return (k + {sh}) * 100 end')
    if kind in ("newindex", "all"):
        parts.append('__newindex = function(tt, k, v) log.s = log.s .. "s" ..'
                     f' tostring(k + {sh}) .. "=" .. fmtv(v) .. ";"'
                     " rawset(tt, k, v) end")
    if kind in ("len", "all"):
        parts.append('__len = function() log.s = log.s .. "L;" return '
                     f'{rnd.choice([0, 1, 2, 3, 5])} end')
    return parts


def pos_arg(rnd: random.Random, lo: int, hi: int) -> int:
    """位置实参：一半落在合法区间，一半打边界与越界（含负数与 0）。"""
    if rnd.random() < 0.55:
        return rnd.randrange(lo, hi + 1)
    return rnd.choice([lo - 1, lo, hi, hi + 1, hi + 2, -1, 0, 2, 99])


def dump_expr(side: Side, var: str, upto: int) -> str:
    """`fmtv(t[K]) .. "," .. …`：K 走映射，逻辑顺序两侧一致。

    **必须过 fmtv**：直接 tostring(表/函数) 会把地址漏进比对行，两侧必然不同
    （第一版就是这样，20 例里 3 例"差异"其实是地址）。
    """
    parts = [f'fmtv({var}[{side.k(i)}])' for i in range(1, upto + 1)]
    return ' .. "," .. '.join(parts) if parts else '""'


def wrap(body: list) -> str:
    return "function()\n  " + "\n  ".join(body) + "\nend"


# ---------- 各函数的用例 ----------
def case_insert(side: Side, rnd: random.Random) -> str:
    items = shape(rnd)
    meta = meta_of(side, rnd)
    nargs = rnd.choice([1, 2, 2, 2, 3, 3, 3, 3, 4])
    body = ["local log = {s = ''}"] + render_table(side, items)
    if meta:
        body.append("t = setmetatable(t, {" + ", ".join(meta) + "})")
    call = "table.insert(t"
    if nargs >= 3:
        call += f", {side.k(pos_arg(rnd, 1, max(1, len(items) + 1)))}"
    if nargs in (2, 3):
        call += f", {val(rnd)}"
    elif nargs == 4:
        call += f", 1, {val(rnd)}, {val(rnd)}"
    body.append("local ok, e = pcall(function() " + call + ") end)")
    body.append("return out(ok, e, t, log)")
    return wrap(body)


def case_remove(side: Side, rnd: random.Random) -> str:
    items = shape(rnd)
    meta = meta_of(side, rnd)
    body = ["local log = {s = ''}"] + render_table(side, items)
    if meta:
        body.append("t = setmetatable(t, {" + ", ".join(meta) + "})")
    args = "t"
    r = rnd.random()
    if r < 0.7:
        args += f", {side.k(pos_arg(rnd, 1, max(1, len(items) + 1)))}"
    elif r < 0.85:
        args += ", nil"
    body.append(f"local ok, r0 = pcall(table.remove, {args})")
    body.append("return out(ok, r0, t, log)")
    return wrap(body)


def case_concat(side: Side, rnd: random.Random) -> str:
    items = shape(rnd, maxlen=5)
    meta = meta_of(side, rnd)
    body = ["local log = {s = ''}"] + render_table(side, items)
    if meta:
        body.append("t = setmetatable(t, {" + ", ".join(meta) + "})")
    args = ["t"]
    if rnd.random() < 0.85:
        args.append(rnd.choice(['","', '""', '"-"', "5", "nil", "{}", "true"]))
    if len(args) >= 2 and rnd.random() < 0.6:
        args.append(side.k(pos_arg(rnd, 1, max(1, len(items) + 1))))
    if len(args) >= 3 and rnd.random() < 0.7:
        args.append(side.k(pos_arg(rnd, 1, max(1, len(items) + 2))))
    elif len(args) >= 3:
        args.append("nil")
    body.append(f"local ok, r0 = pcall(table.concat, {', '.join(args)})")
    body.append("return out(ok, r0, t, log)")
    return wrap(body)


def case_pack(side: Side, rnd: random.Random) -> str:
    n = rnd.randrange(0, 6)
    vals = [val(rnd) if rnd.random() < 0.8 else "nil" for _ in range(n)]
    argstr = (", " + ", ".join(vals)) if vals else ""
    body = [f"local ok, r = pcall(table.pack{argstr})"]
    body.append("if not ok or type(r) ~= 'table' then return out(ok, r, {}, {}) end")
    # pack 的 n 是**计数**（站点 #14）：两侧同值，不映射
    body.append('local o = "P" .. SEP .. tostring(r.n) .. SEP ..'
                ' tostring(#r) .. SEP .. "e" .. SEP .. (' +
                (dump_expr(side, "r", max(n, 1)) or '""') + ') .. SEP')
    body.append("return o")
    return wrap(body)


def case_unpack(side: Side, rnd: random.Random) -> str:
    items = shape(rnd, maxlen=5)
    meta = meta_of(side, rnd)
    body = ["local log = {s = ''}"] + render_table(side, items)
    if meta:
        body.append("t = setmetatable(t, {" + ", ".join(meta) + "})")
    args = ["t"]
    if rnd.random() < 0.75:
        args.append(side.k(pos_arg(rnd, 1, max(1, len(items) + 1))))
    if len(args) >= 2 and rnd.random() < 0.6:
        args.append(side.k(pos_arg(rnd, 1, max(1, len(items) + 1))))
    a = ", ".join(args)
    body.append(f"local ok, n = pcall(function() return sel('#',"
                f" table.unpack({a})) end)")
    body.append(f"local ok2, v = pcall(function() return ta({a}) end)")
    body.append('return out(ok, n, t, log) .. SEP .. "U" .. SEP ..'
                ' tostring(ok2) .. SEP .. fmtv(v) .. SEP')
    return wrap(body)


def case_move(side: Side, rnd: random.Random) -> str:
    items = shape(rnd, maxlen=5)
    n = max(1, len(items))
    f = pos_arg(rnd, 1, n + 1)
    e = f + rnd.randrange(-1, 3)
    t = pos_arg(rnd, 1, n + 2)
    sep = rnd.choice(["same", "same", "other", "other", "nilarg"])
    eq = rnd.choice([None, None, "true", "false"])
    body = ["local log = {s = ''}"] + render_table(side, items)
    if sep == "other":
        if eq:
            body.append('local d = setmetatable({}, {__eq = function()'
                       ' log.s = log.s .. "q;" return %s end})' % eq)
        else:
            body.append("local d = {}")
    else:
        body.append("local d = t")
    args = ["t", side.k(f), side.k(e), side.k(t)]
    if sep == "other":
        args.append("d")
    elif sep == "nilarg":
        args.append("nil")
    body.append(f"local ok, r0 = pcall(table.move, {', '.join(args)})")
    body.append('return out(ok, r0 == nil and "nil" or "tab", t, log)'
                ' .. SEP .. "M" .. SEP .. (' + dump_expr(side, "t", 8) +
                ') .. SEP .. "d" .. SEP .. (' + dump_expr(side, "d", 8) +
                ') .. SEP')
    return wrap(body)


def case_create(side: Side, rnd: random.Random) -> str:
    # 容量取值分两族，**边界值一律保留**（它们都是"在分配之前就报错"的路径：
    # out of range 看的是无符号比较、table overflow 看的是 ceillog2 闸门）。
    # 唯一剔掉的是"合法但巨大"（2^31-1 个数组槽 / 2^30 个节点）：两侧都能算出
    # 来，但参考的数组把 tag 与值分开存、清空新切片只写 1B/槽，本侧 Value[] 是
    # 16B/槽且逐槽初始化，同一台 30GB 机器上参考撑得住（实测 9s / ~25GB）、
    # 本侧 OOM。那是**内存口径**差异（git:AGENTS.md §7 已记），不是语义差异；
    # 两侧都做得动的最大量级（2^20）留在取值里。
    a = rnd.choice(["0", "1", "3", "5", "9", "-1", "-5",
                    "2147483648", "math.maxinteger", '"3"', "2.0", "2.5",
                    "nil", "1024", "0", "1048576", "65536"])
    b = rnd.choice([None, None, "0", "2", "-1", "2147483647", "2147483648",
                    "1073741825", "1024", '"x"', "1048576"])
    args = [a] + ([b] if b is not None else [])
    body = [f"local ok, r = pcall(table.create, {', '.join(args)})"]
    body.append("if not ok or type(r) ~= 'table' then return out(ok, r, {}, {}) end")
    # 建完立刻读 #t、写一格再读、写到第 5 格再读：这一串是 **lenhint** 的正面
    # 靶子（参考 luaH_resize 把 hint 设成 asize/2；本侧 new_table 曾漏掉，
    # 见 ADR-0012 §2"三条被推翻的预判"第一条）
    body.append('local o1 = tostring(#r)')
    body.append(f"r[{side.k(1)}] = 'x'")
    body.append('local o2 = tostring(#r)')
    body.append(f"r[{side.k(5)}] = 'y'")
    body.append('local o3 = tostring(#r)')
    body.append(f"r[{side.k(3)}] = 'z'")
    body.append('local o4 = tostring(#r)')
    body.append('return "C" .. SEP .. o1 .. SEP .. o2 .. SEP .. o3 .. SEP ..'
                ' o4 .. SEP')
    return wrap(body)


# ---------- sort ----------
def comp_src(kind: str, side: Side) -> str:
    tr = 'log.s = log.s .. tostring(a) .. "&" .. tostring(b) .. ";"'
    if kind == "nil":
        return None
    if kind == "lt":
        return f"function(a, b) {tr} return tostring(a) < tostring(b) end"
    if kind == "true":
        return f"function(a, b) {tr} return true end"
    if kind == "false":
        return f"function(a, b) {tr} return false end"
    if kind == "gt":
        return f"function(a, b) {tr} return tostring(a) > tostring(b) end"
    if kind == "lie7":  # 每 7 次说谎：实测 n=30 时参考报 invalid order function
        return ("function(a, b) n7 = n7 + 1 " + tr +
                " if n7 % 7 == 0 then return false end"
                " return tostring(a) < tostring(b) end")
    if kind == "err":
        return 'function(a, b) error("boom") end'
    if kind == "nonbool":
        return f"function(a, b) {tr} return nil end"
    if kind == "argc":  # 参数个数恒 2（实测 F27c）；select 的首下标随侧别
        s0 = side.sel0
        # Lua 里写 sel("#", ...)：单引号包 '#'+f-string 会让 Python 把后面的
        # 内容当**行注释**吃掉，生成器静默产出残缺程序（第一版就是这么坏的）
        return (f'function(...) log.s = log.s .. "n" ..'
                f' tostring(sel("#", ...)) .. ";"'
                f" return sel({s0}, ...) < sel({s0 + 1}, ...) end")
    raise AssertionError(kind)


def case_sort(side: Side, rnd: random.Random) -> str:
    n = rnd.choice([0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 20, 30, 40])
    items = [(i, rnd.choice(['"k%02d"' % rnd.randrange(40),
                             str(rnd.randrange(-5, 40)),
                             '"%d"' % rnd.randrange(9)]))
             for i in range(1, n + 1)]
    if n >= 3 and rnd.random() < 0.2:
        items = items[:1] + items[2:]  # 留个洞，看 #t 与 sort 的相互作用
    kind = rnd.choice(["nil", "lt", "lt", "true", "false", "gt", "lie7",
                       "err", "nonbool", "argc"])
    comp = comp_src(kind, side)
    meta = meta_of(side, rnd) if rnd.random() < 0.2 else None
    body = ["local log = {s = ''}", "n7 = 0"] + render_table(side, items)
    if meta:
        body.append("t = setmetatable(t, {" + ", ".join(meta) + "})")
    if comp is None:
        body.append("local ok, e = pcall(table.sort, t)")
    else:
        body.append(f"local ok, e = pcall(table.sort, t, {comp})")
    # 比较序列是**值对**，天然与坐标系无关；结果按逻辑位置逐个读（键走映射）
    body.append('return out(ok, e, t, log) .. SEP .. "S" .. SEP .. (' +
                dump_expr(side, "t", max(12, n + 2)) + ') .. SEP')
    return wrap(body)


# ============================================================
# **必到的格子**：会报错的形状点名写，不靠随机撒。
# （matchgen 的教训原话："随手撒的畸形串常常只是'匹配不上'而不是'报错'"——
#  第一版这张网就是这样，`object length is not an integer` 与 `table overflow`
#  两条 400 例里一次都没走到。）
# 每条都写成"参考坐标系的抽象用例"，两侧各渲染一份。
# ============================================================
def _assigns(side: Side, items):
    return [f"t[{side.k(i)}] = {v}" for i, v in items]


def forced(side: Side) -> list:
    d = side.d
    K = lambda x: side.k(x)
    out = []
    # ---- 1) `object length is not an integer`：aux_getn 的 5 个消费者各一格 ----
    for fname, call in [("insert", "table.insert, t, 'x'"),
                        ("remove", "table.remove, t"),
                        ("concat", "table.concat, t"),
                        ("unpack", "function() return table.unpack(t) end"),
                        ("sort", "table.sort, t")]:
        # 字符串那一族是**判据**：luaL_len 走的是 tointeger（**含串强转**，
        # lvm.h:61），所以 "3"/" 3"/"0x10" 都合法、"3.5"/"3x"/"" 才报错。
        # 我第一版按字面理解成"不转"，只有这几格会响（实测清单见 obj_len 注释）。
        for ret in ('"x"', '"3"', '" 3"', '"0x10"', '"1e1"', '"3.5"', '"3x"',
                    '""', "2.5", "nil", "true", "2.0"):
            out.append(wrap(['local log = {s = ""}', "local t = {}",
                             f"t = setmetatable(t, {{__len = function() return "
                             f"{ret} end, __index = function() return 1 end,"
                             f" __newindex = function() end}})",
                             f"local ok, r0 = pcall({call})",
                             "return out(ok, r0, t, log)"]))
    # ---- 2) create 的容量闸门（都在分配之前，所以两侧都做得动）----
    # 注意 ("0","2147483647") 与 ("0","1073741825") 命中的是 **table overflow**
    # （闸门在分配之前，所以两侧都做得动）；而 "1073741824" 是合法值，参考要
    # 真的分配 2^30 个节点（实测 9s / ~25GB），本侧 Node 更大直接 OOM —— 那是
    # 内存口径差异，不放进来（git:AGENTS.md §7）。
    # ("0","1048576") / ("1048576",None) / ("65536","65536") 是**闸门不许改小**
    # 的判据：MAXHBITS=30（ltable.c:91）被谁改成 19/20，只有这几格会响（第八批
    # 负对照实测：hash-size-gate-19 当时只被 vm_tests 抓到，网漏了）。
    for a, b in [("0", "2147483647"), ("0", "1073741825"),
                 ("0", "1048576"), ("1048576", None), ("65536", "65536"),
                 ("-1", None), ("0", "-1"), ("2147483648", None),
                 ("math.maxinteger", None), ("0", "math.maxinteger"),
                 ("2.5", None), ("nil", None), ("1", '"x"')]:
        args = a if b is None else f"{a}, {b}"
        out.append(wrap(["local ok, r0 = pcall(table.create, " + args + ")",
                         "if not ok or type(r0) ~= 'table' then"
                         " return out(ok, r0, {}, {s = ''}) end",
                         'return "C" .. SEP .. tostring(#r0) .. SEP']))
    # ---- 3) insert/remove 的界：合法端点与越界端点各一格 ----
    # 位置实参：**只要它表示一个整数键就映射**——含 `2.0`（整值浮点，过
    # checkinteger 之后就是键 2）与 `"2"`（数字串，同样强转成键）。而 `2.5`
    # 会先报 "number has no integer representation"、math.maxinteger/mininteger
    # 是越界靶：它们到不了"当键用"那一步，字面量不动。
    def P(x: str) -> str:
        m = re.fullmatch(r'"?(-?\d+)(\.0)?"?', x)
        if not m:
            return x
        v = int(m.group(1)) - side.d
        if x[0] == '"':
            return '"%d"' % v
        return ("%d.0" % v) if m.group(2) else str(v)

    for pos in ["0", "1", "3", "4", "5", "-1", "2.0", '"2"', "2.5",
                "math.maxinteger", "math.mininteger"]:
        out.append(wrap(['local log = {s = ""}', "local t = {}",
                         f"t[{K(1)}] = 'a'", f"t[{K(2)}] = 'b'",
                         f"t[{K(3)}] = 'c'",
                         f"local ok, r0 = pcall(table.insert, t, {P(pos)}, 'X')",
                         "return out(ok, r0, t, log)"]))
    for pos in ["0", "1", "4", "5", "-1", "math.maxinteger"]:
        out.append(wrap(['local log = {s = ""}', "local t = {}",
                         f"t[{K(1)}] = 'a'", f"t[{K(2)}] = 'b'",
                         f"t[{K(3)}] = 'c'",
                         f"local ok, r0 = pcall(table.remove, t, {P(pos)})",
                         "return out(ok, r0, t, log)"]))
    # ---- 4) insert 的参数个数（1 / 4 / 5，含显式 nil）----
    for args in ["t", "t, 1, 2, 3", "t, 1, 2, nil", "t, nil", "t, nil, nil, nil"]:
        out.append(wrap(['local log = {s = ""}', "local t = {}",
                         f"t[{K(1)}] = 'a'",
                         f"local ok, r0 = pcall(table.insert, {args})",
                         "return out(ok, r0, t, log)"]))
    # ---- 5) checktab 的真靶子：**非表**才查元方法 ----
    for v in ['"abc"', "3", "nil", "print", "true", "3.5"]:
        for f_, a_ in [("insert", "t, 1, 'x'"), ("remove", "t"),
                       ("concat", "t"), ("unpack", "t"), ("sort", "t"),
                       ("move", "t, 1, 1, 1")]:
            out.append(wrap(['local log = {s = ""}', f"local t = {v}",
                             f"local ok, r0 = pcall(table.{f_}, {a_})",
                             "return out(ok, r0, {}, log)"]))
    # "非表但带元表"这一族只有**串**做得到（string 元表有 __index，所以
    # concat/unpack 该放行、insert/remove/sort/move 该因缺 __newindex 而报错）。
    # 给函数/数字挂元表要 debug.setmetatable，本侧还没做 debug 库——这一格
    # 记在 ADR-0012 的覆盖缺口里，不假造。
    out.append(wrap(['local log = {s = ""}', 'local t = "abc"',
                     "local ok, r0 = pcall(table.concat, t, ',')",
                     "return out(ok, r0, {}, log)"]))
    # ---- 6) unpack 的栈上限与空区间 ----
    for i_, e_ in [("1", "math.maxinteger"), ("0", "math.maxinteger"),
                   ("math.mininteger", "math.maxinteger"),
                   ("math.maxinteger", "math.mininteger"),
                   ("1", "0"), ("5", "3"), ("2", "2")]:
        out.append(wrap(['local log = {s = ""}', "local t = {}",
                         f"t[{K(1)}] = 'a'",
                         f"local ok, r0 = pcall(table.unpack, t, {i_}, {e_})",
                         "return out(ok, r0, t, log)"]))
    # ---- 7) move 的溢出与方向（__eq 计数是唯一可观察面）----
    out.append(wrap(['local log = {s = ""}', "local t = {}",
                     "local d = setmetatable({}, {__eq = function()"
                     " log.s = log.s .. 'q;' return true end})",
                     f"t[{K(1)}] = 'a'",
                     f"local ok, r0 = pcall(table.move, t, {K(1)}, {K(3)},"
                     f" {K(2)}, d)",
                     "return out(ok, r0 == nil and 'nil' or 'tab', t, log)"]))
    # maxinteger 的**方言像**是 maxinteger−1（ADR-0012）。move 的目的地溢出
    # 判据在方言里是 `t <= maxinteger - n`（见 c_move 的注释），所以这些格
    # 必须按侧翻译 maxinteger；照抄参考字面量会让 `minI,minI,maxI` 在本侧
    # 假报 destination wrap around（tablediff L143 实测）。
    def MX(x):
        return ("math.maxinteger - 1"
                if side.d != 0 and x == "math.maxinteger" else x)
    for f_, e_, t_ in [("1", "2", "math.maxinteger"),
                       ("math.mininteger", "1", "1"),
                       ("math.maxinteger", "math.maxinteger", "math.mininteger"),
                       ("math.mininteger", "math.mininteger", "math.maxinteger")]:
        out.append(wrap(['local log = {s = ""}', "local t = {}",
                         f"t[{K(1)}] = 'a'",
                         f"local ok, r0 = pcall(table.move, t, {MX(f_)}, {MX(e_)}, {MX(t_)})",
                         "return out(ok, r0 == nil and 'nil' or 'tab', t, log)"]))
    # 负目标（站点 #15：三个位置各 −1）
    out.append(wrap(['local log = {s = ""}', "local t = {}",
                     f"t[{K(1)}] = 'a'", f"t[{K(2)}] = 'b'", f"t[{K(3)}] = 'c'",
                     f"local ok, r0 = pcall(table.move, t, {K(1)}, {K(3)},"
                     f" {K(-2)})",
                     "return out(ok, r0 == nil and 'nil' or 'tab', t, log)"]))
    # ---- 8) sort：n 由 __len 决定 / array too big / 两条 invalid order ----
    out.append(wrap(['local log = {s = ""}', "local t = {}",
                     f"t[{K(1)}] = 5", f"t[{K(2)}] = 4", f"t[{K(3)}] = 3",
                     f"t[{K(4)}] = 2", f"t[{K(5)}] = 1",
                     "t = setmetatable(t, {__len = function()"
                     " log.s = log.s .. 'L;' return 3 end})",
                     "local ok, r0 = pcall(table.sort, t)",
                     'return out(ok, r0, t, log) .. SEP .. "S" .. SEP .. (' +
                     dump_expr(side, "t", 6) + ') .. SEP']))
    out.append(wrap(['local log = {s = ""}', "local t = {}",
                     "t = setmetatable(t, {__len = function()"
                     " return math.maxinteger end})",
                     "local ok, r0 = pcall(table.sort, t)",
                     "return out(ok, r0, t, log)"]))
    for n_ in (2, 3, 4, 10, 20, 30):
        for kind in ("true", "false", "lie7"):
            items = [(i, str((i * 7) % 13)) for i in range(1, n_ + 1)]
            body = ['local log = {s = ""}', "n7 = 0", "local t = {}"]
            body += _assigns(side, items)
            body.append(f"local ok, r0 = pcall(table.sort, t, {comp_src(kind, side)})")
            body.append('return out(ok, r0, t, log) .. SEP .. "S" .. SEP .. (' +
                        dump_expr(side, "t", max(n_, 1)) + ') .. SEP')
            out.append(wrap(body))
    # 第二参类型检查在 n>1 门**之后**（实测 F1/F2/F3）
    for n_ in (0, 1, 2):
        items = [(i, str(i)) for i in range(1, n_ + 1)]
        body = ['local log = {s = ""}', "local t = {}"] + _assigns(side, items)
        body.append("local ok, r0 = pcall(table.sort, t, 3)")
        body.append("return out(ok, r0, t, log)")
        out.append(wrap(body))
    # ---- 9) insert 把 __index 的值物化进表（洞在被移区间内）----
    out.append(wrap(['local log = {s = ""}',
                     "local t = {" + ", ".join(f"[{K(i)}] = {i}" for i in (1, 3)) + "}",
                     "t = setmetatable(t, {__index = function(_, k)"
                     " log.s = log.s .. 'g' .. tostring(k +"
                     f" {d}) .. ';' return 'Z' .. tostring(k + {d}) end}})",
                     f"local ok, r0 = pcall(table.insert, t, {K(1)}, 'X')",
                     'return out(ok, r0, t, log)']))
    # ---- 9b) **lenhint 的入口**：create 给容量，写几格之后问 #t。
    # border 不是最大键而是搜索算法的输出（§2 推论 1），起点 = asize/2，所以
    # "洞在上半区"的形状能区分 hint 是 asize/2 还是 0（new-table-hint-zero 那条
    # 变异第八批就是靠这一组进网的：当时只有单测抓得到）。
    for cap, writes in [(9, (4,)), (9, (4, 0)), (9, (8,)), (17, (8,)),
                        (17, (16, 0)), (17, (12, 4, 0)), (5, (3,)),
                        (33, (16,)), (33, (32, 0))]:
        body = ['local log = {s = ""}', f"local t = table.create({cap})"]
        body += [f"t[{K(w)}] = 'x'" for w in writes]
        body.append("local ok, r0 = pcall(function() return #t end)")
        body.append("return out(ok, r0, t, log)")
        out.append(wrap(body))

    # ---- 9c) **已删除的哈希键算缺席**：置 nil 再写回必须走 __newindex
    # （finishnodeset 判 !ttisnil，而 LUA_VEMPTY 是 nil 的变体）。数组内空槽
    # 那一族在随机用例里有（用例 45），哈希侧此前只有单测钉着。
    for key, k2 in [(1, 2), (9, 9), (-3, -3)]:
        body = ['local log = {s = ""}',
                f"local t = {{[{K(key)}] = 'a', [{K(k2)}] = 'b'}}",
                "t = setmetatable(t, {__newindex = function(tt, k, v)"
                ' log.s = log.s .. "n" .. tostring(k +'
                f" {d}) .. \"=\" .. fmtv(v) .. \";\" rawset(tt, k, v) end,"
                " __index = function(_, k) return nil end})",
                f"t[{K(key)}] = nil",
                f"t[{K(key)}] = 'z'",
                f"local ok, r0 = pcall(table.concat, t, ',')",
                "return out(ok, r0, t, log)"]
        out.append(wrap(body))

    # ---- 10) pack/unpack 往返与 n 字段 ----
    for vals in ["1, 2, nil, 4", "nil", "", "1", "nil, nil"]:
        argstr = (", " + vals) if vals else ""   # 空实参不能留逗号（生成器自己
        out.append(wrap([f"local ok, p0 = pcall(table.pack{argstr})",
                         "if not ok or type(p0) ~= 'table' then"
                         " return out(ok, p0, {}, {s = ''}) end",
                         'local ok2, u = pcall(function() return'
                         ' tostring(p0.n) .. "/" .. tostring(#p0) end)',
                         'return "P" .. SEP .. u .. SEP']))
    return out


MAKERS = [case_insert, case_insert, case_remove, case_remove, case_concat,
          case_concat, case_pack, case_unpack, case_unpack, case_move,
          case_move, case_create, case_sort, case_sort, case_sort]


DRIVER = r"""-- tablediff 驱动（由 tablegen.py 生成，勿手改）。两侧只差 SH/SEL0 与键字面量。
local SEP = "\001"
local SH = @@SH@@     -- 参考 0 / 方言 1：把方言坐标写回参考坐标
local sel = select
local ta = table.unpack
local n7 = 0  -- lie7 比较器的计数器（每个用例自己归零）

-- 报错文案里的 "at index N" 是**表下标**（站点 #10）⇒ 映射回参考坐标系；
-- 其余数字（bad argument #N、比较次数、#t）是参数号或计数，**不映射**。
local function mapmsg(m)
  if m == nil then return "ok" end
  local s = tostring(m)
  -- 不用 tonumber（本侧标准库还没做它）；`0 + d` 的串→数强转两侧同形
  s = s:gsub("at index (%-?%d+)", function(d)
    return "at index " .. (0 + d + SH) end)
  s = s:gsub("^.-:%d+: ", "")  -- 剥 chunk:line: 前缀（两侧行号不同源）
  return s
end

local function fmtv(v)
  if v == nil then return "n" end
  local ty = type(v)
  if ty == "string" then return "s" .. v end
  if ty == "table" then return "t" end
  if ty == "function" then return "f" end
  return "v" .. tostring(v)
end

-- 统一观察格式：E<错误/ok> R<返回值> #<长度> e<元素> L<元方法日志>
local function out(ok, r, t, lg)
  local logstr = (lg and lg.s) or ""  -- **先取日志**：下面读 #t 与读元素都可能
  local okl, n = pcall(function() return #t end)  -- 再往里写，取晚了就多出尾巴
  local elems = ""
  for i = 1, 8 do  -- 循环变量只是计数器；**下标 i - SH 才是映射发生的地方**
    local ok2, v = pcall(function() return t[i - SH] end)
    elems = elems .. (ok2 and fmtv(v) or "?") .. ","
  end
  -- 注意别写成 `ok and nil or r`：`and nil` 恒假，整个表达式永远等于 r
  local emsg = ok and "ok" or mapmsg(r)
  return "E" .. SEP .. emsg .. SEP ..
         "R" .. SEP .. fmtv(ok and r or nil) .. SEP ..
         "#" .. SEP .. (okl and tostring(n) or "err") .. SEP ..
         "e" .. SEP .. elems .. SEP ..
         "L" .. SEP .. logstr .. SEP
end

local CASES = {
@@CASES@@
}

-- I0：表构造器的首元素下标（参考 1 / 方言 0）。驱动自己也是被转换的一方，
-- 这一格漏掉的话整份输出会**错开一行**而不是报错——最难查的那种假绿。
local I0 = @@I0@@
for i = I0, I0 + #CASES - 1 do
  local ok, line = pcall(CASES[i])
  -- 用例编号是**标签**不是数据：两侧都从 1 开始打，免得行号本身成为差异
  local no = tostring(i - I0 + 1)
  if not ok then
    print(no .. SEP .. "DRIVER-ERR" .. SEP .. mapmsg(line))
  else
    print(no .. SEP .. line)
  end
end
"""


def gen(seed: int, n: int, dialect: bool) -> str:
    rnd = random.Random(seed)
    side = Side(dialect)
    cases = forced(side) + [
        MAKERS[rnd.randrange(len(MAKERS))](side, rnd) for _ in range(n)]
    return (DRIVER.replace("@@SH@@", str(side.shift))
            .replace("@@I0@@", str(1 - side.shift))
            .replace("@@CASES@@", ",\n".join(cases)))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=200)
    ap.add_argument("--side", choices=["ref", "our"], required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(gen(a.seed, a.n, a.side == "our"))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
