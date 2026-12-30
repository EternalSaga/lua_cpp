#!/usr/bin/env python3
"""dialect_trans — 把 1-based 的官方测试**机械改写**成 0-based 方言（M8 波 7）。

输入是 `astdump` 吐的 AST（每个节点带**精确到字节**的 span，由 spanselftest.py
钉住），输出是"在**原文上做定点替换**"之后的文件。不重新出码：出码会让行号漂移，
而测试里到处是 `":14:"` 这种按行号的期望值；定点替换同时保住注释与格式。

## 为什么必须按 AST 而不是正则

整数在测试里有**三种身份**，长得一模一样：
  * **位置/键**（`t[1]`、`s:sub(2,3)`、`select(2,...)`）⇒ 要 −1；
  * **计数**（`#t`、`select('#',...)`）⇒ 自己不平移，平移发生在"把它当索引用"那一处；
  * **数据**（`t.x = 1`、`f(1)`、`string.char(65)`、`math.random(1,6)`）⇒ 不动。
机械 ±1 会造出**不报错、只是安静算错**的程序（git:docs/长程计划-M6收尾与M8.md §5 原话），那是最坏的
失败模式。所以这里做的是"位置上下文"自顶向下传播 + "键变量"自底向上识别。

## 算法（三条互相咬合的规则）

1. **锚点**：位置上下文里的表达式先解析成"真正要减一的那个节点"——括号穿透、
   加减链走到非常量的那一支（`#t + 1` 的锚是 `#t`，那个 1 是差值）。
2. **键变量**（取值是表键的变量）：`for i = 1, n` 的 i 是不是键变量，取决于体内
   有没有把它当位置用；而那个位置要不要平移，又取决于外层循环是不是键循环
   ⇒ 迭代到不动点（实测 2 轮收敛）。键变量出现在位置上下文里**不再减一**
   （它的值已经是平移后的）；出现在数据空间里 ⇒ **补偿 +1**（恒等式：
   方言键 = 参考键 − 1 ⇒ 参考键 = 方言键 + 1），这样表达式算出来的仍是参考值。
3. **非键的整数当键用 ⇒ 一律 −1**。这条把"手工计数器"惯用法也覆盖了：
   `local i = 1 while i <= lim do a[i] = ...; i = i + 1 end` ⇒ `a[(i) - 1]`。

## 红线：转换器不需要"正确"，需要"错的时候一定响"

预言机是差分（m8diff.py：原始文件跑参考、转换后文件跑本侧，逐字节比）。
所以这里**宁可报旗也不猜**——报旗的文件不算通过。规则命中清单进 hits.json
（入库），"规则改了而命中清单没变"就是规则失效。

用法：dialect_trans.py 输入.lua [-o 输出.lua] [--report] [--hits hits.json]
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
ASTDUMP = os.path.join(BUILD, "astdump")

# ---------- 位置表：哪个库函数的第几参是"位置"（会随方言平移） ----------
# 值 = {实参下标(0 起，方法调用的接收者算第 0 参): 规则名}。**没列的参数是数据**
# （math.random 的范围、string.char 的码位、table.create 的容量、os.exit 的状态码、
# debug.getinfo 的栈层数……都不许动）。依据是 DIALECT.md §1/§2/§3 逐条。
DOT_POS = {
    # 第 2 参（闭区间末端）单独一条规则：参考的 `j == 0` 是"空区间"，
    # 方言的 `j == 0` 是"首字符"，见 DIALECT §2 的 quirk ③。
    "string": {"sub": {1: "string-pos", 2: "string-pos-end"},
               "byte": {1: "string-pos", 2: "string-pos-end"},
               "find": {2: "string-pos"},
               "gmatch": {2: "string-pos"},      # gmatch(s, p, init)
               "gsub": {4: "string-pos"},        # gsub(s, p, r, n, init)
               "unpack": {2: "string-pos"}},     # unpack(fmt, data, pos)
    "utf8": {"len": {1: "utf8-pos", 2: "utf8-pos"},
             "codepoint": {1: "utf8-pos", 2: "utf8-pos"},
             "offset": {2: "utf8-pos"}},         # offset(s, n, i)：n 是计数
    "table": {"insert": {1: "table-pos"},       # insert(t, pos, v) 的 pos
              "remove": {1: "table-pos"},
              "concat": {2: "table-pos", 3: "table-pos"},  # concat(t, sep, i, j)
              "unpack": {1: "table-pos", 2: "table-pos"},
              "move": {1: "table-pos", 2: "table-pos", 3: "table-pos"}},
    "debug": {"getlocal": {1: "debug-pos"}, "setlocal": {1: "debug-pos"},
              "getupvalue": {1: "debug-pos"}, "setupvalue": {1: "debug-pos"},
              "upvalueid": {1: "debug-pos"},
              # upvaluejoin(f1, n1, f2, n2)：第 2 个实参是**函数**，不是索引
              # （写成 {1,2} 会把 foo2 减一成 `(foo2) - 1`，closure.lua:264）。
              "upvaluejoin": {1: "debug-pos", 3: "debug-pos"}},
}
# 裸名（base 库）
# `rawequal` **不在表里**：它比较的是值，不是键（files.lua:103 的
# `rawequal(io.output(), io.stdout)` 曾被减一成 "arithmetic on a FILE*"）。
BASE_POS = {"select": {0: "select-index"},
            "next": {1: "key-next"},
            "rawget": {1: "key-arg"}, "rawset": {1: "key-arg"}}
# 方法形式 `s:sub(i,j)` 与点号形式 `string.sub(s,i,j)` 的**参数下标相同**：
# args() 把接收者算第 0 参，而点号形式的第一个实参本来就是那个串。
# （第一版在这里写成了 {2,3}，理由是"接收者占一格"——那是把点号形式的下标当成
# 从 1 数起，实测 `s:sub(1,5)` 只改了 j 没改 i，差分当场抓到。）
METHOD_POS = {m: spec for libs in DOT_POS.values() for m, spec in libs.items()}
# 迭代器：第一个名字是**键**（跟着方言平移）
# 迭代器分两族，**别合并**：
#   * `ipairs` 给的是**整数下标**：方言里已经 −1 ⇒ 按"键变量"处理（位置处不再
#     减、数据处 +1 补偿、循环界跟着平移）；
#   * `pairs`/`next`/`all` 给的是**表里存的键值本身**：方言的键已经平移过，读出来
#     就是方言键 ⇒ 位置处不减、数据处也**不补偿**。把它们当整数键变量会让
#     `t[k] = v` 变成 `t[k-1] = v`（vararg.lua:106 实测），而数据处 +1 会让
#     `type(k)` 变成 `type(k+1)`（gc.lua:230 实测，table 键直接算不过来）。
INDEX_ITERATORS = {"ipairs"}
VALUE_ITERATORS = {"pairs", "next", "all"}
# 包裹型改写的"原片段"占位符（渲染时换成**已应用内层编辑**的文本）
FRAG = "\x00\x01FRAG\x01\x00"

RULES = ["key-literal", "key-len", "key-wrap", "key-wrap-float",
         "key-to-data", "key-to-data-cond", "for-bounds",
         "select-index", "string-pos", "string-pos-end", "find-compare",
         "pos-param", "utf8-pos", "table-pos", "key-arg", "key-next",
         "debug-pos", "line-in-string", "pos-to-count", "key-wrap-cond"]
FLAGS = ["flag-unknown-pos", "flag-pos-quirk", "flag-min-key",
         "flag-line-in-string"]


def dump_ast(path):
    r = subprocess.run([ASTDUMP, path], capture_output=True, timeout=300)
    if r.returncode not in (0, 1):
        raise SystemExit(f"astdump 崩了 rc={r.returncode}: {r.stderr[:200]}")
    d = json.loads(r.stdout.decode("utf-8", "surrogateescape"))
    if "error" in d:
        raise SystemExit(f"解析失败：{d['error']}")
    return d


def is_node(v):
    return isinstance(v, dict) and "k" in v and "s" in v and "e" in v


def children(n):
    """按 JSON 字段顺序产出子节点（**同一批 dict 对象**，id 才稳定）。"""
    for k, v in n.items():
        if k in ("k", "s", "e"):
            continue
        yield from _collect(v)


def _collect(v):
    if is_node(v):
        yield v
    elif isinstance(v, dict):
        for vv in v.values():
            yield from _collect(vv)
    elif isinstance(v, list):
        for it in v:
            yield from _collect(it)


class Trans:
    def _ast_input(self, path, raw):
        """给 astdump 的输入：跳过 BOM / 首行 `#` 注释（shebang）。

        `astdump` 直接解析原文，遇到 `#!../lua` 或 `# testing ...` 就报
        "unexpected symbol near '#'"（官方 all.lua / main.lua）。这里不在原文
        上删行——那会让所有 span 偏移、定点替换全错；而是生成一份**字节数相同**
        的副本，把这些字节换成空格。Lua 里空行/空白不改变语法与行号，span 也就
        与原文逐字节对齐。
        """
        prefix = 3 if raw.startswith(b"\xef\xbb\xbf") else 0
        end = prefix
        if raw[prefix:prefix + 1] == b"#":
            nl = raw.find(b"\n", prefix)
            end = len(raw) if nl < 0 else nl
        if end == 0:
            return path, None
        data = bytearray(raw)
        for i in range(end):
            data[i] = 0x20  # 空格；保留长度与行号
        fd, tmp = tempfile.mkstemp(prefix="dialect_ast_", suffix=".lua")
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
        return tmp, tmp

    def __init__(self, path):
        self.path = path
        # **必须按字节读**：astdump 的 span 是字节偏移，而 Python 的 str 是码点。
        # 文件里只要有一个多字节 UTF-8 序列（pm.lua 就有），后面所有 span 全部错位，
        # 替换就会把源码搅成 `((1)0e)` 这种垃圾。latin-1 是"一字节一字符"的双射，
        # 读写都无损（差分网那边 libdiff.py 早就用 latin-1，同一个理由）。
        raw = open(path, "rb").read()
        self.src = raw.decode("latin-1")
        if len(self.src) != len(raw):
            raise SystemExit("内部错误：latin-1 解码改变了长度")
        if FRAG in self.src:
            raise SystemExit("源里有占位符控制串，转换器拒绝处理（会串改内容）")
        astp, asttmp = self._ast_input(path, raw)
        try:
            self.d = dump_ast(astp)
        finally:
            if asttmp is not None:
                os.unlink(asttmp)
        self.root = self.d["ast"]
        self.hits, self.edits = [], []
        self.flags = []
        self.parents = {}
        self.decls = []
        self.key_vars = set()
        self.value_key_vars = set()
        # 值是**方言位置**的局部变量：`utf8.offset` 的返回值、`utf8.len` 的
        # 失败位置、行号字段、模式里的 `()` 捕获。它们读出来已经是 0-based，
        # 在位置上下文里**不许再减一**；而和它们比较的字面量是**参考值**，
        # 要减一。
        self.pos_vars = set()
        # 已经在位置上下文里、但**不需要编辑**的键变量（`i + 1` 这种"键加差值"）。
        # 它们不许再被 emit 当成数据补偿 +1（tpack.lua:302 的 `pos + 1` 曾被
        # 加成 `(pos+1)+1`，unpack 初始化位置整体错一格）。
        self.pos_no_shift = set()
        # 形参是"参考坐标里的位置/行号期望值"（helper 传进来的字面量）。
        # 调用点要把实参整体 −1。典型：utf8.lua 的 `checklen(s, p)`、
        # literals.lua 的 `lexstring(x, y, n)`、errors.lua 的 `checksyntax(..., line)`。
        self.ref_pos_params = set()
        self.pos_uses = {}
        self.pos = {}
        self._lines = None
        self._link(self.root, None)

    # ---------- 小工具 ----------
    def line(self, off):
        if self._lines is None:
            acc, cnt = [1], 0
            for ch in self.src:
                cnt += ch == "\n"
                acc.append(cnt + 1)
            self._lines = acc
        return self._lines[min(off, len(self.src))]

    def frag(self, n):
        return self.src[n["s"]:n["e"]]

    def short(self, n, k=44):
        t = self.frag(n).replace("\n", " ")
        return t[:k] + ("…" if len(t) > k else "")

    def walk(self, n=None):
        if n is None:
            n = self.root
        yield n
        for c in children(n):
            yield from self.walk(c)

    def _link(self, n, p):
        self.parents[id(n)] = p
        for c in children(n):
            self._link(c, n)

    def parent(self, n):
        return self.parents.get(id(n))

    def args(self, call):
        """实参序列；方法调用的接收者是第 0 个。"""
        out = []
        if call.get("m") is not None:
            out.append(call["fn"])
        out.extend(call.get("a", []))
        return out

    # ---------- 词法作用域 ----------
    def collect_decls(self, n=None, block_end=None):
        if n is None:
            n = self.root
        end = len(self.src) if n is self.root else n["e"]
        if block_end is not None:
            end = block_end
        for c in children(n):
            k = c["k"]
            if k == "local":
                # 可见性从**整条语句之后**开始（init 里看不见自己）
                for (name, _a) in c.get("d", []):
                    self.decls.append((name, "local", c["e"], end, c))
            elif k == "localfunc":
                self.decls.append((c["v"], "local", c["s"], end, c))
            elif k == "numfor":
                self.decls.append((c["v"], "forvar", c["b"]["s"], c["b"]["e"], c))
            elif k == "genfor":
                for name in c.get("names", []):
                    self.decls.append((name, "forvar", c["b"]["s"], c["b"]["e"], c))
            elif k == "func":
                b = c["body"]["b"]
                for p in c["body"].get("p", []):
                    self.decls.append((p, "param", b["s"], b["e"], c))
                if c["body"].get("va") == 2 and c["body"].get("vn"):
                    self.decls.append((c["body"]["vn"], "param", b["s"], b["e"], c))
            self.collect_decls(c, end)

    def resolve(self, name, off):
        """名字在 off 处解析到哪个声明：可见区间里**起点最晚**的那个（最内层）。"""
        best = None
        for d in self.decls:
            nm, _kind, vs, ve, _node = d
            if nm != name or not (vs <= off <= ve):
                continue
            if best is None or vs > best[2]:
                best = d
        return best

    def keyid(self, n):
        if n["k"] != "name":
            return None
        d = self.resolve(n["v"], n["s"])
        if d is None:
            return None
        return (d[0], d[2]) if (d[0], d[2]) in self.key_vars else None

    def is_value_key(self, n):
        """`for k in pairs(t)` 的 k：值就是方言键，**任何地方都不平移**。"""
        return self.declid(n) in self.value_key_vars

    def declid(self, n):
        """名字节点 → 它解析到的声明 id `(name, 可见起点)`（与 key_vars 同一套）。"""
        if n is None or n["k"] != "name":
            return None
        d = self.resolve(n["v"], n["s"])
        return (d[0], d[2]) if d is not None else None

    # ---------- 库函数**返回值**的分类 ----------
    # 参考与方言的 find 返回值不是同一个数：
    #   参考 `(s, e)` = 1-based **闭区间**；方言 `(s, e)` = 0-based **半开** `[s, e)`。
    # 于是第一个返回值在方言里已经 −1（它是位置值），第二个返回值的**数值不变**
    # （参考的闭端 e 恰好等于方言的半开端 e）。静态无法从类型看出一个局部变量
    # 装的是哪一个 ⇒ 从赋值处认出来（局部声明 + 多重赋值两条路径）。
    def is_find_call(self, e):
        if not is_node(e) or e["k"] != "call":
            return False
        if e.get("m") == "find":
            return True
        fn = e["fn"]
        return (fn["k"] == "index" and fn.get("obj", {}).get("k") == "name"
                and fn["obj"].get("v") == "string"
                and fn.get("key", {}).get("k") == "str"
                and fn["key"].get("v") == "find")

    def is_next_call(self, e):
        """`next(t[, k])` 的第一个返回值是**方言键**（与 `pairs` 的键同族）。"""
        return (is_node(e) and e["k"] == "call" and e.get("m") is None
                and e["fn"].get("k") == "name" and e["fn"].get("v") == "next")

    def is_minint_expr(self, e, which):
        """`math.mininteger` / `math.maxinteger`（min/max 两个变量的上界问题：
        参考对 `p <= 0` 的映射让 mininteger **原样**；对 maxinteger 加 `-1` 又
        不能走溢出路径的 `mini - 1`）。"""
        return (is_node(e) and e["k"] == "index"
                and e.get("obj", {}).get("k") == "name"
                and e["obj"].get("v") == "math"
                and e.get("key", {}).get("k") == "str"
                and e["key"].get("v") == which)

    def call_name(self, e):
        """调用的函数名：裸名 / 点号尾名 / 方法名。"""
        if not is_node(e) or e["k"] != "call":
            return None
        if e.get("m") is not None:
            return e["m"]
        f = e["fn"]
        if f.get("k") == "name":
            return f.get("v")
        if f.get("k") == "index" and f.get("key", {}).get("k") == "str":
            return f["key"].get("v")
        return None

    def is_lib_call(self, e, lib, fn):
        if not is_node(e) or e["k"] != "call" or e.get("m") is not None:
            return False
        f = e["fn"]
        return (f.get("k") == "index"
                and f.get("obj", {}).get("k") == "name"
                and f["obj"].get("v") == lib
                and f.get("key", {}).get("k") == "str"
                and f["key"].get("v") == fn)

    def is_line_field_expr(self, e):
        """`x.currentline` / `x.linedefined` / `x.lastlinedefined`：行号值。
        -1 是"没有行号"的哨兵，两侧同为 −1（db.lua:993 钉着）。"""
        if not is_node(e):
            return False
        if e["k"] == "paren":
            return self.is_line_field_expr(e["c"])
        return (e["k"] == "index"
                and e.get("key", {}).get("k") == "str"
                and e["key"].get("v") in ("currentline", "linedefined",
                                          "lastlinedefined"))

    def capture_positions(self, pat):
        """模式串里第几个捕获是**位置捕获 `()`**（1-based 分组号）。"""
        out, n, i = set(), 0, 0
        while i < len(pat):
            ch = pat[i]
            if ch == "%":
                i += 2
                continue
            if ch == "(":
                n += 1
                if i + 1 < len(pat) and pat[i + 1] == ")":
                    out.add(n)
            i += 1
        return out

    def match_position_captures(self, call):
        """`string.match(s, 字面模式)` 的**位置捕获 `()`** 是第几个返回值。

        参考里 `()` 交回 1-based 位置，方言交回 0-based；调用点把它们当位置用
        （pm.lua:161 的 `c == 11`、gmatch 的 `()%s*()`）。静态只知道模式是字面
        串的情况——够官方套件用。"""
        if not self.is_lib_call(call, "string", "match") and \
                not (call.get("m") == "match"):
            return set()
        a = self.args(call)
        if len(a) < 2 or a[1].get("k") != "str":
            return set()
        return self.capture_positions(a[1].get("v", ""))

    def is_pos_value_call(self, e, idx=None):
        """表达式（或它的第 idx 个返回值）是**方言位置**吗。"""
        if not is_node(e):
            return False
        if e["k"] == "paren":
            return self.is_pos_value_call(e["c"], idx)
        if e["k"] == "call":
            if self.is_next_call(e):
                return idx in (None, 0)  # 首返回值是方言键
            if self.is_lib_call(e, "utf8", "offset") or e.get("m") == "offset":
                return idx in (None, 0, 1)
            if self.is_lib_call(e, "utf8", "len"):
                return idx == 1  # 首值是字符数（计数），次值是失败位置
            if self.is_find_call(e):
                return idx in (None, 0)
            if idx is not None and e["k"] == "call":
                return idx + 1 in self.match_position_captures(e)
            if idx is None and e["k"] == "call":
                return 1 in self.match_position_captures(e)
        return self.is_line_field_expr(e)

    def expr_kind(self, e, depth=0):
        """表达式的坐标身份：'pos'（方言位置）、'int'（计数/差值）或 None。

        `pos - pos` 是**计数**（`pi1 - pi == #utf8.char(...)`），`pos ± int` 还是
        位置（`expected - 1`）。这一条弄反就会把计数当位置去减一，实测
        utf8.lua:63 的 `pi1 - pi` 一旦被当位置，右边 `#utf8.char(...)` 会被减一。"""
        if not is_node(e) or depth > 6:
            return None
        k = e["k"]
        if k == "paren":
            return self.expr_kind(e["c"], depth + 1)
        if k == "name":
            did = self.declid(e)
            return "pos" if did in self.pos_vars or did in self.find_start \
                or did in self.ref_pos_params else None
        if k == "int":
            return "int"
        if k == "un":
            if e["op"] == "#":
                return "int"
            return self.expr_kind(e["c"], depth + 1) if e["op"] in ("-", "+") \
                else None
        if k == "bin":
            op = e["op"]
            if op in ("+", "-"):
                a = self.expr_kind(e["c"][0], depth + 1)
                b = self.expr_kind(e["c"][1], depth + 1)
                if a == "pos" and b == "int":
                    return "pos"
                if op == "+" and b == "pos" and a == "int":
                    return "pos"
                if a == "pos" and b == "pos" and op == "-":
                    return "int"
                # 行号 + 偏移：`l = l + t.linedefined`（db.lua:218）。偏移那一边
                # 静态不知道类型（来自 `pairs(lines)` 的数据），但整体仍是行号。
                if a == "pos" and b is None:
                    return "pos"
                if op == "+" and b == "pos" and a is None:
                    return "pos"
                return None
            if op in ("*", "/", "//", "%", "^", "&", "|", "~", "<<", ">>"):
                return "int"
            return None
        if k == "index" and e.get("obj", {}).get("k") == "name":
            # `tr` 这种"装位置值的表"：`table.insert(tr, <行号>)` 之后
            # `tr[i]` 读出来的还是位置（db.lua:798 的 `tr[1] == l.currentline-1`；
            # 不认这层会把位置侧 +1 回参考坐标，两边都对不上）。
            d = self.resolve(e["obj"]["v"], e["obj"]["s"])
            if d is not None and (d[0], d[2]) in self.pos_tables:
                return "pos"
        if k == "index" and e.get("key", {}).get("k") == "str" and \
                e["key"].get("v") == "ftransfer":
            # 钩子里的 `ar.ftransfer` 是**局部变量索引**（DIALECT §3：0-based）。
            # 参考的循环 `for i = ar.ftransfer, ar.ftransfer+ar.ntransfer-1`
            # 在方言里两边都已经是方言坐标，整体不能再减（db.lua:541）。
            return "pos"
        return "pos" if self.is_pos_value_call(e) else None

    def is_pos_expr(self, e):
        """表达式是不是"参考坐标之外"的**方言位置**。"""
        return self.expr_kind(e) == "pos"

    def collect_decl_inits(self):
        """声明 → 初始化表达式（认"这个局部变量装的是不是一个 loader"用）。"""
        self.decl_inits = {}
        for n in self.walk():
            if n["k"] != "local":
                continue
            inits = n.get("i", [])
            for i, (name, _attr) in enumerate(n.get("d", [])):
                d = self.resolve(name, n["e"])
                if d is None or i >= len(inits):
                    continue
                self.decl_inits[(d[0], d[2])] = inits[i]

    def expr_has_str(self, e, needle, depth=0):
        if not is_node(e) or depth > 6:
            return False
        if e["k"] == "str":
            return needle in (e.get("v") or "")
        if e["k"] == "paren":
            return self.expr_has_str(e["c"], needle, depth + 1)
        if e["k"] == "bin" and e["op"] == "..":
            return any(self.expr_has_str(c, needle, depth + 1) for c in e["c"])
        return False

    def loader_returns_line(self, e, depth=0):
        """表达式是不是"加载一段会返回 currentline 的源码"的 loader。

        形状：`load('return ' .. x .. ', ...currentline')`，可能包一层
        `assert(...)`；也可以是一个装着它的局部变量。官方 literals.lua:36 的
        `lexstring` 用它把行号当第二个返回值交回来——静态看不到 `l` 的类型，
        只能顺着 loader 的源码串认。"""
        if not is_node(e) or depth > 6:
            return False
        if e["k"] == "paren":
            return self.loader_returns_line(e["c"], depth + 1)
        if e["k"] == "name":
            d = self.declid(e)
            init = self.decl_inits.get(d) if d is not None else None
            return init is not None and \
                self.loader_returns_line(init, depth + 1)
        if e["k"] != "call":
            return False
        nm = self.call_name(e)
        a = self.args(e)
        if nm in ("load", "loadstring", "loadfile"):
            return bool(a) and self.expr_has_str(a[0], "currentline")
        if nm == "assert":
            return bool(a) and self.loader_returns_line(a[0], depth + 1)
        return False

    def returns_line(self, e):
        return is_node(e) and e["k"] == "call" \
            and self.loader_returns_line(e["fn"])

    def unpack_result_count(self, fmt):
        """`string.unpack(fmt, …)` 在"下一位置"之前返回几个值。

        参考的下一位置是**最后一个返回值**；方言里它是 0-based 偏移
        （DIALECT §2）。静态只认字面 fmt；认不出返回 None。"""
        n, i = 0, 0
        while i < len(fmt):
            ch = fmt[i]
            if ch in " \t\n\r<>=!" or ch.isdigit():
                i += 1
                continue
            if ch in "x":
                i += 1
                continue
            if ch == "X":
                # `Xop` 是**对齐指令**：op 只用来算对齐，不产生值（`Xh`/`Xi8`/`XH`）。
                i += 1
                if i < len(fmt):
                    i += 1  # 对齐用的选项字符
                    while i < len(fmt) and fmt[i].isdigit():
                        i += 1
                continue
            if ch in "bBhHlLjJTiIfdnzsc":
                n += 1
                i += 1
                continue
            return None
        return n

    def lib_call_name(self, e):
        """调用点的 (库名, 函数名)，**认别名**（`local unpack = string.unpack`）。"""
        if not is_node(e) or e["k"] != "call" or e.get("m") is not None:
            return None
        f = e["fn"]
        if f.get("k") == "index" and f.get("obj", {}).get("k") == "name" \
                and f.get("key", {}).get("k") == "str":
            lib = self.lib_of_expr(f["obj"]) or f["obj"].get("v")
            return (lib, f["key"].get("v"))
        if f.get("k") == "name":
            d = self.declid(f)
            if d is not None and d in self.aliases:
                return self.aliases[d]
        return None

    def is_lib_or_alias(self, e, lib, fn):
        return self.lib_call_name(e) == (lib, fn)

    def classify_bindings(self):
        """局部变量 → {find 首值 / find 次值 / 位置值 / mininteger / maxinteger}。"""
        self.find_start = set()
        self.find_end = set()
        self.int_low = set()
        self.int_high = set()

        def bind(d, e, idx):
            if d is None or e is None:
                return
            did = (d[0], d[2])
            if self.is_find_call(e):
                if idx <= 1:
                    (self.find_start if idx == 0 else self.find_end).add(did)
            elif self.is_next_call(e):
                # next 的第一个返回值是方言键（与 pairs 同族）：键位置不平移，
                # 数据位置按整数条件补 +1。
                if idx == 0:
                    self.value_key_vars.add(did)
            elif self.is_lib_or_alias(e, "utf8", "offset"):
                # 两个返回值都是位置
                if idx <= 1:
                    self.pos_vars.add(did)
            elif self.is_lib_or_alias(e, "utf8", "len"):
                if idx == 1:  # 失败位置
                    self.pos_vars.add(did)
            elif self.is_lib_or_alias(e, "string", "unpack"):
                a = e.get("a", [])
                cnt = self.unpack_result_count(a[0].get("v", "")) \
                    if a and a[0].get("k") == "str" else None
                if cnt is not None and idx == cnt:
                    self.pos_vars.add(did)
            elif self.is_line_field_expr(e):
                self.pos_vars.add(did)
            elif self.returns_line(e):
                # 加载的源码里带 `...currentline`：返回值里有行号。
                self.pos_vars.add(did)
            elif idx is not None and idx + 1 in self.match_position_captures(e):
                self.pos_vars.add(did)
            elif self.is_minint_expr(e, "mininteger"):
                self.int_low.add(did)
            elif self.is_minint_expr(e, "maxinteger"):
                self.int_high.add(did)

        for n in self.walk():
            if n["k"] == "genfor" and n.get("names"):
                it = n["ex"][0] if n.get("ex") else None
                if is_node(it) and it.get("k") == "call" \
                        and self.is_lib_call(it, "utf8", "codes"):
                    # `for p, c in utf8.codes(s)`：p 是**位置**（0-based），
                    # c 是码位。以前 p 被当整数手工计数器，`utf8.codepoint(s,p,p)`
                    # 被减一成 p−1（utf8.lua:90）。
                    self.pos_vars.add((n["names"][0], n["b"]["s"]))
                elif is_node(it) and it.get("k") == "call" \
                        and self.is_lib_call(it, "string", "gmatch"):
                    # `for p, c in string.gmatch(s, "()(...)")`：位置捕获交回的
                    # 是位置（0-based）。模式可能由常量拼成（utf8.lua:281 的
                    # `"()(" .. utf8.charpattern .. ")"`）⇒ 认不出精确分组时，
                    # 只要字面段里有 `()` 就保守地把**第一个**循环变量当位置。
                    a = self.args(it)
                    pos_idx = set()
                    if len(a) >= 2 and a[1].get("k") == "str":
                        pos_idx = self.capture_positions(a[1].get("v", ""))
                    elif len(a) >= 2 and self.expr_has_str(a[1], "()"):
                        pos_idx = {1}
                    for ci in sorted(pos_idx):
                        if ci - 1 < len(n["names"]):
                            self.pos_vars.add(
                                (n["names"][ci - 1], n["b"]["s"]))

        def chosen(inits, idx):
            """第 idx 个变量拿到的初始化表达式；多返回值只从最后一个初始化来。"""
            if idx < len(inits):
                return inits[idx]
            if inits and is_node(inits[-1]) and inits[-1]["k"] == "call":
                return inits[-1]
            return None

        for n in self.walk():
            if n["k"] == "local":
                inits = n.get("i", [])
                for i, (name, _attr) in enumerate(n.get("d", [])):
                    bind(self.resolve(name, n["e"]), chosen(inits, i), i)
            elif n["k"] == "assign":
                ex = n.get("ex", [])
                for i, tgt in enumerate(n.get("t", [])):
                    if tgt["k"] == "name":
                        bind(self.resolve(tgt["v"], tgt["s"]),
                             chosen(ex, i), i)

    def propagate_pos_vars(self):
        """赋值链上的位置变量：`expected = e + 1`、`i = e`。

        迭代到不动点：一个局部变量只要**某次**被赋成位置值，就当位置变量
        （同一变量在别处赋值数据的情形在官方套件里没有；有也会被位置上下文的
        检查兜住，最坏是少减一次，差分当场响）。"""
        for _ in range(4):
            before = len(self.pos_vars)
            for n in self.walk():
                if n["k"] == "assign":
                    ex = n.get("ex", [])
                    for i, tgt in enumerate(n.get("t", [])):
                        if tgt["k"] != "name":
                            continue
                        d = self.resolve(tgt["v"], tgt["s"])
                        if d is None:
                            continue
                        src = ex[i] if i < len(ex) else None
                        if src is None:
                            # 多返回值尾部：第 i 个目标拿的是最后一个调用的
                            # 第 (i-len+1) 个返回值，静态分不清是哪一个。
                            # 别拿 ex[-1] 整个当位置值——`a,b = find(...)` 的
                            # b 会被误标成位置（pm.lua:27 的 `b == 1` 被减一）。
                            continue
                        if self.expr_kind(src) == "pos":
                            self.pos_vars.add((d[0], d[2]))
            if len(self.pos_vars) == before:
                break

    def shift_pos_var_inits(self):
        """位置变量声明处的**参考坐标字面量**初值：`local expected = 1` → 0。

        只改正字面量（0 与负数在两侧同义或本来就是"没有位置"的哨兵）。"""
        for n in self.walk():
            if n["k"] != "local":
                continue
            inits = n.get("i", [])
            for i, (name, _attr) in enumerate(n.get("d", [])):
                if i >= len(inits):
                    continue
                d = self.resolve(name, n["e"])
                if d is None or (d[0], d[2]) not in self.pos_vars:
                    continue
                init = inits[i]
                if is_node(init) and init["k"] == "int" and init["v"] > 0:
                    self.edit(init, str(init["v"] - 1), "pos-param")


    def collect_func_defs(self):
        """名字 → 函数定义，**按出现位置取最近的前一个**。
        `self.funcs` 按名字建字典，重名时后定义覆盖前一个（官方 events.lua 里
        就有多个 `f`）；用它给 `t.__index = f` 找 `f` 会找错重载，进而标错
        形参（实测：给一个只有 `op` 一个形参的 f 标了 __index 键）。"""
        self.func_defs = []
        for n in self.walk():
            if n["k"] == "localfunc":
                d = self.resolve(n["v"], n["s"])
                self.func_defs.append((n["v"], n["s"], n["f"],
                                       (d[0], d[2]) if d else None))
            elif n["k"] in ("globalfunc", "funcstat"):
                nm = n.get("m") or ((n.get("path") or ["?"])[-1])
                self.func_defs.append((nm, n["s"], n["f"], None))

    def func_at(self, name_node):
        name = name_node.get("v")
        off = name_node["s"]
        did = self.declid(name_node)
        best = None
        for nm, start, fnode, decl in self.func_defs:
            if nm != name or start >= off:
                continue
            if decl is not None and did is not None and decl != did:
                continue
            if best is None or start > best[0]:
                best = (start, fnode)
        return None if best is None else best[1]

    def callee_func(self, call):
        """调用点的函数体（比 `funcs` 字典准：同名取最近的前一个定义）。"""
        if call.get("m") is not None:
            nm = call["m"]
            for name, _s, fnode, _d in self.func_defs:
                if name == nm:
                    return fnode
            return self.funcs.get(nm)
        f = call["fn"]
        if f.get("k") == "name":
            return self.func_at(f) or self.funcs.get(f.get("v"))
        # `string.find(...)` 的 `find` 是库字段，**不是**同名局部函数。
        # 以前这里退回 `self.funcs.get("find")`，把 nextvar 里的
        # `local function find(name)` 当成 string.find，于是它的形参被标成
        # "位置期望"，把报错消息 `msg` 减了 1（实测 nextvar.lua:739）。
        return None

    def position_param_analysis(self):
        """找出"形参装的是**参考坐标**里的位置/行号期望值"的函数。

        官方套件大量用 helper 把期望值传进去：
            local function checklen (s, p) ... assert(not a and b == p) end
            checklen("abc\\xE3def", 4)          -- 4 是参考位置
            local function lexstring (x, y, n) ... assert(s == y and l == n) end
            lexstring("...", "abcefg", 2)       -- 2 是参考行号
        转换器只看得到 helper 里的 `b == p`，看不到调用点的 4；但**函数体
        给出了 p 的身份**——它和位置值比较。于是：函数体里判定哪些形参是
        参考坐标值，调用点就把对应实参整体 −1。

        判定来源三类（都要求是**字面模式/字面格式串**，不猜动态串）：
          * 参数与位置值比较（`b == p`，b 是 utf8/find/行号/`()` 捕获）；
          * 参数拼进含 "line" 的串、或填进含 `:%d:` 的 format，再拿去匹配报错；
          * 参数转手传给另一个已知的"位置期望"形参（传递闭包）。
        """
        def params_of(fnode):
            body = fnode["body"]
            out = []
            for p in body.get("p", []):
                d = self.resolve(p, body["b"]["s"])
                out.append((p, (d[0], d[2]) if d is not None else None))
            return body, out

        def as_param(e, pnames):
            if is_node(e) and e["k"] == "paren":
                e = e["c"]
            if is_node(e) and e["k"] == "name" and e.get("v") in pnames:
                return e.get("v")
            return None

        def fmt_numeric_args(fmt):
            """format 串里 `%d` 对应的实参下标（`%%` 不算）。"""
            out, i, argi = [], 0, 0
            while i < len(fmt):
                ch = fmt[i]
                if ch != "%":
                    i += 1
                    continue
                i += 1
                if i >= len(fmt):
                    break
                if fmt[i] == "%":
                    i += 1
                    continue
                while i < len(fmt) and fmt[i] in "-+ #0.123456789":
                    i += 1
                if i < len(fmt):
                    if fmt[i] in "diouxX":
                        out.append(argi)
                    argi += 1
                    i += 1
            return out

        cmps = {"==", "~=", "<", "<=", ">", ">="}
        for _ in range(3):
            before = len(self.ref_pos_params)
            for nm, start, fnode, decl in self.func_defs:
                if not is_node(fnode) or fnode.get("k") != "func":
                    continue
                body, ps = params_of(fnode)
                pnames = {p: pid for p, pid in ps if pid is not None}
                if not pnames:
                    continue
                for n in self.walk(fnode):
                    if n["k"] == "bin" and n["op"] in cmps and len(n["c"]) == 2:
                        a, b = n["c"]
                        for x, y in ((a, b), (b, a)):
                            pn = as_param(x, pnames)
                            if pn is not None and self.is_pos_expr(y):
                                self.ref_pos_params.add(pnames[pn])
                    elif n["k"] == "bin" and n["op"] == "..":
                        # `"line " .. line`
                        for x, y in ((n["c"][0], n["c"][1]),
                                     (n["c"][1], n["c"][0])):
                            if x.get("k") == "str" and "line" in x.get("v", ""):
                                pn = as_param(y, pnames)
                                if pn is not None:
                                    self.ref_pos_params.add(pnames[pn])
                    elif n["k"] == "call":
                        f = n["fn"]
                        is_fmt = (f.get("k") == "index"
                                  and f.get("obj", {}).get("v") == "string"
                                  and f.get("key", {}).get("v") == "format")
                        if is_fmt:
                            a = self.args(n)
                            if a and a[0].get("k") == "str":
                                fmt = a[0].get("v", "")
                                # 只认**行号形状**的格式串：`:%d:` / `line %d`。
                                # 一刀切把所有 `%d` 实参都当期望值会把
                                # `incd(maxint)` 的 maxint 减一（math.lua:374）。
                                if re.search(r":%[-+ #0-9.]*d:|line %[-+ #0-9.]*d",
                                             fmt):
                                    for ai in fmt_numeric_args(fmt):
                                        if ai + 1 < len(a):
                                            pn = as_param(a[ai + 1], pnames)
                                            if pn is not None:
                                                self.ref_pos_params.add(pnames[pn])
                        # 转手：f(..., p, ...) 且被调函数的对应形参已知
                        callee = self.callee_func(n)
                        if callee is not None:
                            cargs = self.args(n)
                            off = 1 if n.get("m") is not None else 0
                            cbody, cps = params_of(callee)
                            for i in range(off, len(cargs)):
                                pn = as_param(cargs[i], pnames)
                                if pn is None:
                                    continue
                                ci = i - off
                                if ci < len(cps) and cps[ci][1] in self.ref_pos_params:
                                    self.ref_pos_params.add(pnames[pn])
            if len(self.ref_pos_params) == before:
                break

    def mark_pattern_func_params(self):
        """`string.gsub(s, "模式", function(a,w,b) … end)`：替换函数的形参。

        模式里 `()` 捕获交回的是**位置**（方言已是 0-based）⇒ 对应形参是位置
        变量（pm.lua:227 的 `t[a]` 被当键减一，写到了 a−1）。其余捕获是串。"""
        for n in self.walk():
            if n["k"] != "call" or n.get("m") is not None:
                continue
            if not self.is_lib_call(n, "string", "gsub"):
                continue
            a = self.args(n)
            if len(a) < 3 or a[1].get("k") != "str":
                continue
            fnode = a[2]
            if fnode.get("k") == "name":
                fnode = self.func_at(fnode)
            if not is_node(fnode) or fnode.get("k") != "func":
                continue
            caps = self.capture_positions(a[1].get("v", ""))
            body = fnode["body"]
            for i, pname in enumerate(body.get("p", [])):
                d = self.resolve(pname, body["b"]["s"])
                if d is None:
                    continue
                did = (d[0], d[2])
                if i + 1 in caps:
                    self.pos_vars.add(did)
                else:
                    self.shapes.setdefault(did, set()).add("str")

    def mark_hook_params(self):
        """`debug.sethook(f, "l")` 的钩子函数：第二个形参是**行号**（方言 0-based）。

        db.lua:19 的 `test(s, l, p)` 把**参考行号表** `l` 传进来，钩子里拿它和
        `line` 比较；把 `line` 认成位置值，`l` 才会被标成"参考期望值"，调用点
        的 `{2,3,…}` 才会整体 −1。"""
        for n in self.walk():
            if n["k"] != "call" or n.get("m") is not None:
                continue
            if not self.is_lib_call(n, "debug", "sethook"):
                continue
            a = self.args(n)
            if not a:
                continue

            def as_func(x):
                """名字 → 函数体。`local hook = function ... end` 不在 func_defs
                里（collect_func_defs 只收 localfunc/globalfunc/funcstat），
                回退到声明初始化式。"""
                if x.get("k") != "name":
                    return x
                # **先看局部声明的初始化式**：`local foo = function...` 与
                # 文件里更早的全局 `function foo` 同名时，func_at 会按
                # func_defs 找到那个全局（decl=None 的条目不参与遮蔽过滤，
                # 实测 db.lua 的 hook 被认成另一段里的 foo）。
                d = self.declid(x)
                if d is not None:
                    init = self.decl_inits.get(d)
                    if is_node(init):
                        return init
                return self.func_at(x)

            fnode = as_func(a[0])
            if not (is_node(fnode) and fnode.get("k") == "func") and len(a) > 1:
                # `debug.sethook(co, hook, mask)`：带线程时钩子在第二个实参
                fnode = as_func(a[1])
            if not is_node(fnode) or fnode.get("k") != "func":
                continue
            body = fnode["body"]
            ps = body.get("p", [])
            if len(ps) > 1:
                d = self.resolve(ps[1], body["b"]["s"])
                if d is not None:
                    self.pos_vars.add((d[0], d[2]))

    def mark_metamethod_params(self):
        """`__index(t, k)` / `__newindex(t, k, v)` 的 **k 是方言键**。

        它是表里存的键，运行时由 VM 直接交过来（已经平移过）⇒ 键位置不再减、
        数据位置按整数条件补 +1。nextvar.lua:641 的
        `__newindex=function(t,k,v) rawset(t,k,v) end` 被错误地改成
        `rawset(t,k-1,v)`，插入全落进负数键、`#t` 永远是 0。
        """
        KEYS = ("__index", "__newindex")

        def mark_func(fnode):
            if is_node(fnode) and fnode["k"] == "name":
                fnode = self.func_at(fnode)
            if not is_node(fnode) or fnode["k"] != "func":
                return
            body = fnode["body"]
            ps = body.get("p", [])
            if len(ps) > 1:
                self.value_key_vars.add((ps[1], body["b"]["s"]))

        for n in self.walk():
            if n["k"] == "table":
                for pair in n.get("r", []):
                    if len(pair) == 2 and pair[0]["k"] == "str" \
                            and pair[0].get("v") in KEYS:
                        mark_func(pair[1])
            elif n["k"] == "assign":
                ex = n.get("ex", [])
                for i, tgt in enumerate(n.get("t", [])):
                    if tgt["k"] == "index" \
                            and tgt.get("key", {}).get("k") == "str" \
                            and tgt["key"].get("v") in KEYS and i < len(ex):
                        mark_func(ex[i])
            elif n["k"] == "funcstat":
                path = n.get("path") or []
                if path and path[-1] in KEYS:
                    mark_func(n["f"])

    def is_key_expr(self, n):
        if n["k"] == "name":
            return self.keyid(n) is not None
        if n["k"] == "paren":
            return self.is_key_expr(n["c"])
        if n["k"] == "bin" and n["op"] in ("+", "-"):
            return any(self.is_key_expr(p) for p in n["c"])
        return False

    # ---------- 位置上下文 ----------
    def pos_table_ref(self, fn):
        """函数引用节点（`table.insert` / 别名 `unpack`）→ 位置表。"""
        if not is_node(fn):
            return None
        if fn["k"] == "name":
            d = self.declid(fn)
            if d is not None and d in self.aliases:
                lib, fname = self.aliases[d]
                return DOT_POS.get(lib, {}).get(fname)
            return BASE_POS.get(fn["v"])
        if fn["k"] == "index" and fn["key"]["k"] == "str" \
                and fn["obj"].get("k") == "name":
            lib = self.lib_of_expr(fn["obj"]) or fn["obj"]["v"]
            return DOT_POS.get(lib, {}).get(fn["key"]["v"])
        return None

    def is_insert_ref(self, fn):
        return (is_node(fn) and fn["k"] == "index"
                and fn.get("obj", {}).get("k") == "name"
                and fn["obj"].get("v") == "table"
                and fn.get("key", {}).get("v") == "insert")

    def pos_table(self, call):
        fn, m = call["fn"], call.get("m")
        if m is not None:
            tbl = METHOD_POS.get(m)
        else:
            tbl = self.pos_table_ref(fn)
        # `debug.getlocal([thread,] f, local)` / `setlocal([thread,] level, local, v)`：
        # 带 thread 的形式里**变量下标后移一格**（前面多一个 thread 实参）。
        # 官方 db.lua:270 的 `debug.getlocal(co, foo, 1)` 以前把 foo 当索引
        # 减一，报 "perform arithmetic on a function value"。
        if tbl and fn is not None and fn.get("k") == "index" \
                and fn.get("obj", {}).get("v") == "debug":
            fname = fn.get("key", {}).get("v")
            nargs = len(self.args(call))
            thread_form = ((fname == "getlocal" and nargs >= 3) or
                           (fname == "setlocal" and nargs >= 4))
            if thread_form and 1 in tbl:
                tbl = {2: tbl[1]}
        return tbl

    def collect_aliases(self):
        """局部/全局别名 → 库：`local unpack = table.unpack`、`_G.D = debug`。

        两种粒度：
          * `self.aliases[(decl, start)] = (lib, fn)`：别名指向**某个库函数**；
          * `self.lib_aliases / global_lib_aliases`：别名指向**整张库表**
            （errors.lua:263 的 `_G.D = debug`，之后 `D.upvalueid(x, 1)` 的
            索引要按 debug 的位置表平移；不认识这层别名就会漏掉）。
        只认"初始化器/赋值源就是库表或库字段"的确定形状；别的赋值一律撤掉
        别名（保守）。"""
        self.aliases = {}
        self.lib_aliases = {}
        # 全局别名是**按位置**生效的：errors.lua 第 263 行 `_G.D = debug`、
        # 第 269 行又 `_G.D = nil`。存成事件表，查的时候取"这条语句之前最后一次"。
        self.global_lib_events = []  # (offset, name, lib | None)
        libs = set(DOT_POS) | {"_G"}

        def target(e):
            if not is_node(e) or e["k"] != "index":
                return None
            if e.get("obj", {}).get("k") != "name" or \
                    e.get("key", {}).get("k") != "str":
                return None
            return (e["obj"]["v"], e["key"]["v"])

        def lib_of(e):
            if is_node(e) and e["k"] == "name" and e["v"] in libs:
                return e["v"]
            return None

        def global_name(tgt):
            """赋值目标是**全局**（裸名或 `_G.name`）时它的名字。"""
            if tgt["k"] == "name":
                return None if self.resolve(tgt["v"], tgt["s"]) else tgt["v"]
            if tgt["k"] == "index" and tgt.get("obj", {}).get("k") == "name" \
                    and tgt["obj"].get("v") in ("_G", "_ENV") \
                    and tgt.get("key", {}).get("k") == "str":
                return tgt["key"]["v"]
            return None

        for n in self.walk():
            if n["k"] == "local":
                inits = n.get("i", [])
                for i, (name, _attr) in enumerate(n.get("d", [])):
                    d = self.resolve(name, n["e"])
                    if d is None:
                        continue
                    src = inits[i] if i < len(inits) else None
                    t = target(src)
                    if t is not None:
                        self.aliases[(d[0], d[2])] = t
                    lb = lib_of(src)
                    if lb is not None:
                        self.lib_aliases[(d[0], d[2])] = lb
            elif n["k"] == "assign":
                for i, tgt in enumerate(n.get("t", [])):
                    src = n["ex"][i] if i < len(n.get("ex", [])) else None
                    t = target(src)
                    lb = lib_of(src)
                    if tgt["k"] == "name":
                        d = self.resolve(tgt["v"], tgt["s"])
                        if d is not None:
                            if t is not None:
                                self.aliases[(d[0], d[2])] = t
                            else:
                                self.aliases.pop((d[0], d[2]), None)
                            if lb is not None:
                                self.lib_aliases[(d[0], d[2])] = lb
                            else:
                                self.lib_aliases.pop((d[0], d[2]), None)
                    g = global_name(tgt)
                    if g is not None:
                        self.global_lib_events.append((n["s"], g, lb))

    def lib_of_expr(self, e):
        """名字表达式的库名（含 `local D = debug` / `_G.D = debug` 的别名）。"""
        if not is_node(e) or e["k"] != "name":
            return None
        d = self.declid(e)
        if d is not None:
            return self.lib_aliases.get(d)
        best = None
        for off, nm, lib in self.global_lib_events:
            if nm == e["v"] and off < e["s"]:
                if best is None or off > best[0]:
                    best = (off, lib)
        return None if best is None else best[1]

    def is_negative_expr(self, n):
        return is_node(n) and n["k"] == "un" and n["op"] == "-"

    def key_sign_ok(self, n):
        """表达式里键变量的系数是不是 **+1 且只做加法**。

        这种表达式（`i + 1`、`i - 1`、`n + i`）的值与键同向平移 ⇒ 方言里已经
        正确，不用再包 −1。反过来 `n - i`（键在减号右边）整体要 −1：
        constructs.lua:365 的 `cases[n - i]` 是**另一个键**，不减一会索引到
        参考坐标的键（差一格）。"""
        if n["k"] == "paren":
            return self.key_sign_ok(n["c"])
        if n["k"] == "name":
            return True
        if n["k"] == "bin" and n["op"] == "+":
            return all(self.key_sign_ok(p) for p in n["c"])
        if n["k"] == "bin" and n["op"] == "-":
            return self.key_sign_ok(n["c"][0]) and \
                not self.is_key_expr(n["c"][1])
        return not self.is_key_expr(n)

    def resolve_pos(self, n, rule):
        """位置上下文表达式 ⇒ 真正要 −1 的那个**锚点**（可能没有）。"""
        while True:
            if n["k"] == "paren":
                n = n["c"]
                continue
            if n["k"] == "bin" and n["op"] in ("+", "-"):
                if any(self.is_key_expr(p) for p in n["c"]):
                    if self.has_pos(n):
                        # 位置 + 键 的混合和（utf8.lua:287 的 `p + j - 1`）。
                        # 键变量在方言里是 −1 的，位置也是 −1 的，两处偏移叠加；
                        # 把键变量补回参考值即可（不再整体 −1）。
                        return (n, "pos-key-sum")
                    if self.key_sign_ok(n):
                        self.pos_no_shift.add(id(n))
                        for x in self.walk(n):
                            if x["k"] == "name" and self.keyid(x) is not None:
                                self.pos_no_shift.add(id(x))
                        return None
                    # 键被取负/在减号右边：整体当参考坐标值，包 −1
                    # （compensate_inside 会先把键补回参考值）。
                    return (n, rule)
                nxt = next((p for p in n["c"] if p["k"] != "int"), None)
                if nxt is None:
                    break  # 全字面量（`t[1 + 2]`）：改第一个
                n = nxt
                continue
            break
        return (n, rule)

    def mark(self, n, rule):
        if n is None or not is_node(n):
            return
        # 字符串字面量**不是位置**：`select('#', ...)` 走的是"返回计数"那条分支
        # （参考只看首字符是不是 '#'），对它减一会变成 `select((('#')-1),...)`
        # ——运行时才炸，但那是转换器自己造的炸，不是方言差异（实测 math.lua:460）。
        # 代价：`s:sub("2","3")` 这种"数字串当位置"的写法不会被平移（官方套件里
        # 没有这种写法，实测 grep 过）。
        if n["k"] == "str":
            return
        if rule in ("key-arg", "key-next") and \
                self.shape_of(n) in ("str", "other"):
            # `rawset(t, n, v)` / `next(t, k)` 的键是**字符串**（或非整数）：
            # 方言只平移整数键（ADR-0012），减一会造出 "sub a 'string'"。
            return
        if n["k"] == "index":
            # **位置上下文里的下标表达式 ⇒ 只平移键，不动取出来的值**。
            # 理由：`t[k]` 的值是程序自己存进去的——若存的是 find/match 的位置，
            # 本侧的库已经返回 0-based，再减一就错两格（实测 pm.lua:117 的
            # `string.sub(s, t[1], t[#t] - 1)`）。若存的是计数，那是"值需要减一"，
            # 静态分不出来 ⇒ 交给差分当预言机，不在这儿猜。
            # **例外 1：`for` 的界**。`for i = 1, x.n do` 里的 `x.n` 是计数，
            # 方言要的是 `x.n - 1`（循环体 0..n-1）。
            # **例外 2：字符串字段**。`args.n` / `t.n` 这类**具名字段**是计数，
            # 不是表里存的位置；`table.unpack(args, 1, args.n)` 的末端要 −1
            # （vararg.lua:25 以前没减，`unpack` 多给了一个值，c12 收到 2 个
            # 实参 ⇒ `assert(not a)` 失败）。数字/动态下标仍按原规则。
            if rule != "for-bounds" and not (
                    n.get("key", {}).get("k") == "str"):
                return
        if rule == "string-pos-end" and n["k"] == "bin" \
                and n["op"] in ("+", "-") and self.expr_kind(n) == "pos":
            # `p - 1` 整体作为闭区间末端：p 是方言位置（`()` 捕获）。
            # 锚点会只改 p，外层 `- 1` 与条件式的 −1 叠加成 p−2。整段标记，
            # 由 shift_anchor 在"值 == 0"时换成空区间（`-1 - #s`）。
            self.pos[id(n)] = rule
            return
        a = self.resolve_pos(n, rule)
        if a is not None:
            self.pos[id(a[0])] = a[1]

    def count_pos_use(self, n):
        """统计"某个声明被用在位置上下文里"的次数（判键循环用）。
        **只走位置表达式该有的形状**：名字、算术、括号、`#` 的操作数、嵌套的键。
        不许钻进实参与表构造器——`t[f(i)]` 里的 i 是**数据**，把它算成键使用会把
        一个本来正确的循环误判成键循环（进而把上下界平移错一格）。"""
        stack = [n]
        while stack:
            x = stack.pop()
            k = x["k"]
            if k == "name":
                d = self.resolve(x["v"], x["s"])
                if d is not None and d[1] in ("forvar", "local", "param"):
                    kid = (d[0], d[2])
                    self.pos_uses[kid] = self.pos_uses.get(kid, 0) + 1
            elif k == "paren":
                stack.append(x["c"])
            elif k == "bin" and x["op"] in ("+", "-", "*", "/", "//", "%", "^"):
                stack.extend(x["c"])
            elif k == "un":
                stack.append(x["c"])
            elif k == "index":
                stack.append(x["key"])

    # ---------- 值的形状（字符串还是数）：字符串键**不平移** ----------
    STR_FUNCS = {"format", "sub", "rep", "upper", "lower", "char", "gsub",
                 "gsubn", "concat", "pack"}
    NUM_FUNCS = {"len", "byte", "random", "min", "max", "floor", "ceil",
                 "fmod", "sqrt", "abs", "sin", "cos", "tan", "exp", "log",
                 "pow", "math", "tonumber", "unpack", "find"}
    OTHER_FUNCS = {"running", "create", "wrap", "isyieldable", "status",
                   "setmetatable", "getmetatable", "rawget", "require",
                   "open", "tmpfile", "lines"}

    def shape_of(self, e, depth=0):
        """表达式**大概**是什么形状：'str' / 'int' / 'other' / None（不知道）。

        'other' 是给键平移用的：**只有整数键随方言平移**。函数/表/布尔/nil
        当键时平移会造出运行时错（实测 attrib.lua:433 `a[print]=assert` 被
        改成 `a[print-1]`），所以知道"不是整数"和知道"是字符串"一样重要。"""
        if e is None or depth > 4 or not is_node(e):
            return None
        k = e["k"]
        if k == "str":
            return "str"
        if k == "int":
            return "int"
        if k == "flt":
            return "int"
        if k in ("nil", "true", "false", "table", "func"):
            return "other"
        if k == "bin":
            if e["op"] == "..":
                return "str"
            if e["op"] in ("+", "-", "*", "/", "//", "%", "^", "&", "|", "~",
                           "<<", ">>"):
                return "int"
            if e["op"] in ("==", "~=", "<", "<=", ">", ">=", "and", "or"):
                return None
            return None
        if k == "un" and e["op"] in ("#", "-"):
            return "int"
        if k == "un" and e["op"] == "not":
            return "other"
        if k == "index" and e.get("key", {}).get("k") == "str" \
                and e["key"].get("v") in ("func",):
            # `debug.getinfo(..).func` 是**函数**，当表键时不是整数
            # （db.lua:345 的 `a[f] = 1` 被减一 ⇒ arithmetic on a function）。
            return "other"
        if k == "index" and e.get("obj", {}).get("k") == "name" \
                and e["obj"].get("v") == "io" \
                and e.get("key", {}).get("k") == "str" \
                and e["key"].get("v") in ("stdin", "stdout", "stderr"):
            # 文件句柄（userdata）当键：不是整数（nextvar.lua:489 的 `[io.stdin]`）。
            return "other"
        if k == "index" and e.get("obj", {}).get("k") == "name" \
                and e["obj"].get("v") in (
                    "string", "table", "math", "io", "os", "debug",
                    "coroutine", "utf8", "package") \
                and e.get("key", {}).get("k") == "str":
            # `math.maxinteger` / `math.mininteger` **是整数**（键要平移）；
            # 其余库字段是函数/表/文件句柄，当键时不是整数
            # （db.lua:403 的 `a[debug.getlocal]`）。
            if e["obj"].get("v") == "math" and e["key"].get("v") in (
                    "maxinteger", "mininteger"):
                return "int"
            return "other"
        if k == "paren":
            return self.shape_of(e["c"], depth + 1)
        if k == "name":
            # 名字：查"见过的值形状"（初值 + 赋值 + **调用点传进来的实参**）。
            # 只认"全是串"这一种确定情形；混合或未知返回 None（照整数键处理）。
            d = self.resolve(e["v"], e["s"])
            if d is None:
                # 没有局部声明 ⇒ 全局。**当键时不平移**：官方套件里出现在键
                # 位置的裸名多是函数（print/assert/f），而全局整数键极少。
                return "other"
            sh = self.shapes.get((d[0], d[2]))
            if sh and sh <= {"str"}:
                return "str"
            if sh and sh <= {"int"}:
                return "int"
            if sh and sh <= {"other"}:
                return "other"
            return None
        if k == "call":
            f = e["fn"]
            nm = f.get("v") if f.get("k") == "name" else (
                f["key"].get("v") if f.get("k") == "index" else None)
            if e.get("m") is not None:
                nm = e["m"]
            if nm in self.STR_FUNCS:
                return "str"
            if nm in self.NUM_FUNCS:
                return "int"
            if nm in self.OTHER_FUNCS:
                return "other"
            if nm in self.ret_shapes:
                return self.ret_shapes[nm]
        return None

    def collect_shapes(self):
        """每个声明见过的值形状（初值 + 后续赋值 + **实参**）。
        为什么值得做：`_ENV[var] = true` 与 `self[x] = y`（`f2('k',12)` 传进来的）
        都是字符串键，平移会造出 `attempt to sub a 'string'` 的运行时错——
        虽然"响"了，但那是转换器自己造的响，不是方言差异。"""
        self.shapes = {}   # (name, vis_start) → set()
        self.ret_shapes = {}  # 函数名 → 它所有 return 的形状（见下）

        def add(d, sh):
            if d is not None and sh:
                self.shapes.setdefault((d[0], d[2]), set()).add(sh)

        # **迭代到不动点**：形参的形状来自调用点，而调用点常把另一个
        # 形参原样传进来（bwcoercion.lua 的 `trymt(x, y, mtname)`）。单趟
        # 只能看到"上游未知"，于是 `rawget(mt, mtname)` 被当整数键平移。
        # 重复整趟收集直到稳定（集合语义，重复无副作用）。
        for _ in range(3):
            for n in self.walk():
                k = n["k"]
                if k == "local":
                    for i, (name, _a) in enumerate(n.get("d", [])):
                        d = self.resolve(name, n["e"])
                        init = n["i"][i] if i < len(n.get("i", [])) else None
                        add(d, self.shape_of(init))
                elif k == "localfunc":
                    # 局部函数声明也是"值"，当键时不是整数（nextvar.lua:486 的
                    # `[checkerror] = 6` 因为它被当整数键减 1 而报 arithmetic）
                    add(self.resolve(n["v"], n["s"]), "other")
                elif k == "assign":
                    for i, tgt in enumerate(n.get("t", [])):
                        if tgt["k"] != "name":
                            continue
                        d = self.resolve(tgt["v"], tgt["s"])
                        src = n["ex"][i] if i < len(n.get("ex", [])) else \
                            (n["ex"][-1] if n.get("ex") else None)
                        add(d, self.shape_of(src))
            # 形参：看调用点传了什么。**方法调用的接收者不对应形参**——解析器只在
            # 代码生成侧塞了隐式 self，`FuncBody::params` 里没有它（实测
            # `function t:f(x,y)` 的 params 是 ['x','y']），所以 args() 的第 0 个
            # （接收者）要跳过，否则每个形参都错位一格。
            for n in self.walk():
                if n["k"] != "call":
                    continue
                for fname, fnode in self.callees(n):
                    if fnode is None:
                        continue
                    body = fnode["body"]
                    a = self.args(n)
                    off = 1 if n.get("m") is not None else 0
                    for i in range(off, len(a)):
                        if i - off >= len(body.get("p", [])):
                            continue
                        pname = body["p"][i - off]
                        b = body["b"]
                        d = self.resolve(pname, b["s"])
                        add(d, self.shape_of(a[i]))
            # `string.gsub(s, p, fn)` 的替换函数：形参是**捕获串**（数据），不是表键。
            # pm.lua:203 的 `setglobal(n,v) rawset(_G,n,v)` 被当整数键减一，
            # 直接报 "attempt to sub a 'string' with a 'number'"。
            for n in self.walk():
                if n["k"] != "call" or n.get("m") is not None:
                    continue
                if not self.is_lib_call(n, "string", "gsub"):
                    continue
                a = self.args(n)
                if len(a) < 3 or a[2].get("k") != "name":
                    continue
                fnode = self.funcs.get(a[2].get("v"))
                if fnode is None:
                    continue
                body = fnode["body"]
                for pname in body.get("p", []):
                    add(self.resolve(pname, body["b"]["s"]), "str")
            self.collect_return_shapes()

    def collect_return_shapes(self):
        """`local function f(...) ... return <表> end` ⇒ 调用 `f(...)` 的形状。

        官方 events.lua:313 的 `t[Set{1,3,5}] = 1` 是**表键**；认不出 `Set`
        返回表，就会按整数键减一 ⇒ "perform arithmetic on a table value"。
        只认"所有 return 都是同一形状"（跳过内层函数），混合或未知不表态，
        维持原来的按整数键处理。两轮是为了传递闭包（f 返回 g()）。
        """
        for _ in range(2):
            changed = False
            for nm, fnode in self.funcs.items():
                if not is_node(fnode) or fnode.get("k") != "func":
                    continue
                shapes = set()

                def visit(n):
                    if not is_node(n):
                        return
                    if n is not fnode and n["k"] in ("func", "localfunc"):
                        return
                    if n["k"] == "return":
                        ex = n.get("ex") or []
                        shapes.add(self.shape_of(ex[0]) if ex else "other")
                        return
                    for c in children(n):
                        visit(c)

                visit(fnode)
                if len(shapes) == 1:
                    sh = next(iter(shapes))
                    if sh is not None and self.ret_shapes.get(nm) != sh:
                        self.ret_shapes[nm] = sh
                        changed = True
            if not changed:
                break

    def func_decls(self):
        """函数名 → FuncE（够认出自家函数就行，不做完整解析）。"""
        out = {}
        for n in self.walk():
            if n["k"] == "localfunc":
                out[n["v"]] = n["f"]
            elif n["k"] == "globalfunc":
                out[n["v"]] = n["f"]
            elif n["k"] == "funcstat":
                nm = n.get("m") or (n.get("path") or ["?"])[-1]
                out[nm] = n["f"]
        return out

    def callees(self, call):
        """调用点的 (名字, FuncE) —— 名字可能是裸名、点号尾名或方法名。"""
        f, m = call["fn"], call.get("m")
        if m is not None:
            return [(m, self.funcs.get(m))]
        if f["k"] == "name":
            return [(f["v"], self.funcs.get(f["v"]))]
        if f["k"] == "index" and f["key"]["k"] == "str":
            return [(f["key"]["v"], self.funcs.get(f["key"]["v"]))]
        return []

    def key_is_shiftable(self, idx):
        """这个 `t[k]` 的键是**整数键**吗？只有整数键空间随方言平移
        （ADR-0012 §1：参考键 k ↔ 方言键 k−1）。
        实测四类必须排除，否则转换器自己造出运行时错：
          * `t.x` / `t["x"]` / `a[i.."+"]`（字符串键，nextvar.lua:49）
          * `x[nil]`（constructs.lua:140 ⇒ "arithmetic on a nil value"）
          * `a[{}]`（gc.lua:224 ⇒ "arithmetic on a table value"）
          * `string.sub` 的函数名也是 IndexE，键是字符串（第一版把它改成了
            `string.((sub)-1)`）"""
        return self.key_node_shiftable(idx["key"])

    def key_node_shiftable(self, key):
        """键节点要不要 −1。表构造器的 `{[k]=v}` 也用这一条（AST 里它在
        `table.r` 的二元组里，不是 IndexE，以前整批漏掉——strings.lua:413
        的 `{[maxi]="alo"}` 与 concat(maxi−1,…) 对不上就是这么露的）。"""
        if key["k"] in ("nil", "true", "false", "table", "func"):
            return False
        # 比较/`not` 的结果是**布尔**，不是整数键（`a[1<2]` 在参考里就是
        # `a[true]`；平移它会造出 "arithmetic on a boolean value"，实测
        # attrib.lua:424）。
        if key["k"] == "bin" and key["op"] in ("==", "~=", "<", "<=", ">",
                                               ">="):
            return False
        if key["k"] == "un" and key["op"] == "not":
            return False
        sh = self.shape_of(key)
        if sh in ("str", "other"):
            return False
        # 位置值当键：值已经是**方言位置**（`b.activelines[b.linedefined]`、
        # `a[p]` 的 p 来自 utf8.offset），这里减一会错一格（db.lua:47）。
        if self.expr_kind(key) == "pos":
            return False
        return True

    def mark_positions(self, n):
        k = n["k"]
        if k == "index":
            if self.is_value_key(n["key"]):
                pass  # pairs 的键：本身已是方言键
            elif self.key_is_shiftable(n):
                self.mark(n["key"], "key-literal")
                self.count_pos_use(n["key"])
        elif k == "table":
            # 构造器里的显式键 `{[k]=v}`：**键平移、值不动**（与 `t[k]=v` 同规）。
            # 数组部分（`l`）是值不是键。
            for pair in n.get("r", []):
                if len(pair) == 2 and not self.is_value_key(pair[0]) \
                        and self.key_node_shiftable(pair[0]):
                    self.mark(pair[0], "key-literal")
                    self.count_pos_use(pair[0])
        elif k == "numfor":
            if (n["v"], n["b"]["s"]) in self.key_vars:
                # 边界**本身已经是方言位置值**时不要再减：`for i =
                # ar.ftransfer, ...`（db.lua:541）里 ftransfer 是 0-based 方言
                # 索引，迭代变量也活在方言坐标里，两边自洽。
                if self.expr_kind(n["from"]) != "pos" and \
                        self.expr_kind(n["limit"]) != "pos":
                    self.mark(n["from"], "for-bounds")
                    self.mark(n["limit"], "for-bounds")
            # step 是**差值**，不平移
        elif k == "genfor":
            it = n["ex"][0] if n.get("ex") else None
            if isinstance(it, dict) and it.get("k") == "call":
                f = it["fn"]
                nm = f.get("v") if f.get("k") == "name" else (
                    f["key"].get("v") if f.get("k") == "index" else None)
                if nm in INDEX_ITERATORS and n.get("names"):
                    self.key_vars.add((n["names"][0], n["b"]["s"]))
                elif nm in VALUE_ITERATORS and n.get("names"):
                    self.value_key_vars.add((n["names"][0], n["b"]["s"]))
        elif k == "call":
            tbl = self.pos_table(n)
            if tbl:
                args = self.args(n)
                # `table.insert(t, v)` 的两参形式没有位置——arg 1 是**值**。
                # 只有三参 `insert(t, pos, v)` / 方法 `t:insert(pos, v)` 的
                # arg 1 才是位置。一刀切会把值减 1（coroutine.lua:126 实测）。
                is_insert = self.is_insert_ref(n["fn"]) or n.get("m") == "insert"
                for i, a in enumerate(args):
                    if i in tbl:
                        if is_insert and i == 1 and len(args) == 2:
                            continue
                        if tbl[i] == "debug-pos" and self.is_negative_expr(a):
                            # 负数是"变长实参"那一族，两侧同规不平移
                            # （db.lua:284 的 `debug.getlocal(1, -i)`）。
                            continue
                        self.mark(a, tbl[i])
                        self.count_pos_use(a)
            # **函数引用当实参**：`pcall(table.insert, t, pos, v)`、
            # `checkerror("out of bounds", utf8.len, s, 0, 2)`。函数引用后面
            # 那些实参按被调函数的**位置表**平移（`checkerror` 内部就是 pcall，
            # 静态只看得见外面的实参形状）。函数是形参（`pcall(f, ...)`）时
            # 认不出，跳过。
            args = self.args(n)
            for j, a in enumerate(args):
                ptbl = self.pos_table_ref(a)
                if not ptbl:
                    continue
                fargs = args[j + 1:]
                is_insert = self.is_insert_ref(a)
                for i, x in enumerate(fargs):
                    if i not in ptbl:
                        continue
                    if is_insert and i == 1 and len(fargs) == 2:
                        continue
                    self.mark(x, ptbl[i])
                    self.count_pos_use(x)
            # **helper 的"参考坐标期望值"形参**：调用点整体 −1。
            callee = self.callee_func(n)
            if callee is not None and is_node(callee) and callee.get("k") == "func":
                body = callee["body"]
                ps = body.get("p", [])
                off = 1 if n.get("m") is not None else 0
                for i in range(off, len(args)):
                    ci = i - off
                    if ci >= len(ps):
                        break
                    d = self.resolve(ps[ci], body["b"]["s"])
                    if d is None or (d[0], d[2]) not in self.ref_pos_params:
                        continue
                    x = args[i]
                    # 实参本身已经是方言位置（`p` 从 utf8.offset 来）⇒ 不再减。
                    if self.is_pos_expr(x):
                        continue
                    self.mark(x, "pos-param")
                    self.count_pos_use(x)
        for c in children(n):
            self.mark_positions(c)

    # ---------- 改写 ----------
    def edit(self, n, text, rule):
        """text 里可以含 FRAG 占位符，渲染时换成"已应用内层编辑"的原片段。"""
        self.edits.append((n["s"], n["e"], text, rule))
        self.hits.append((rule, self.line(n["s"]), self.short(n)))

    def flag(self, rule, n, why):
        self.flags.append((rule, self.line(n["s"]), self.short(n), why))

    def mark_value_comparisons(self):
        """`find(...) == 3` / `local a = find(...); a == 1`：右侧期望值是**参考**
        坐标里的位置，得 −1。
        为什么不能只靠返回值本身：`a` 是 find 的首值（方言里已经是 s0），比较的
        字面量却是参考值 s；不一起改就是拿 s0 比 s。
        次值 `e` **不动**：参考闭端 e 与方言半开端 e 是同一个数。
        """
        cmps = {"==", "~=", "<", "<=", ">", ">="}

        for n in self.walk():
            if n["k"] != "bin" or n["op"] not in cmps or len(n["c"]) != 2:
                continue
            a, b = n["c"]
            ha, hb = self.has_pos(a), self.has_pos(b)
            if ha and hb:
                continue  # 两侧都在位置坐标里，平移相消
            if ha:
                self.count_compare(a, b)
            elif hb:
                self.count_compare(b, a)

    def has_pos(self, e, depth=0):
        """表达式在**值位置**上是否含有位置值（不钻进下标/实参/表构造器）。"""
        if not is_node(e) or depth > 8:
            return False
        if self.expr_kind(e) == "pos":
            return True
        if e["k"] in ("index", "call", "table"):
            return self.expr_kind(e) == "pos"
        return any(self.has_pos(c, depth + 1) for c in children(e))

    def bump_pos_vars(self, e, depth=0):
        """把表达式里的位置值 +1 回到**参考坐标值**（计数比较用）。

        位置在方言里比参考小 1；当参考程序把它当**计数**用时
        （`(pos - 1) % 4 == 0` 里 `pos - 1` 是"已消费字节数"），方言侧要
        先 `+1` 才回到参考值。只走值位置，不碰下标/实参（那是键空间）。"""
        if not is_node(e) or depth > 8:
            return
        if self.expr_kind(e) == "pos":
            self.edit(e, f"(({FRAG}) + 1)", "pos-to-count")
            return
        if e["k"] in ("index", "call", "table"):
            return
        for c in children(e):
            self.bump_pos_vars(c, depth + 1)

    def count_compare(self, pos_e, other):
        """位置值 vs **计数**的比较。正整数字面量走"另一侧 −1"（输出更短），
        其余情况把位置侧 +1 回参考坐标值。"""
        if not is_node(other):
            return
        if other["k"] == "int":
            if other["v"] > 0:
                self.mark(other, "find-compare")
            else:
                self.bump_pos_vars(pos_e)
            return
        if other["k"] == "paren":
            self.count_compare(pos_e, other["c"])
            return
        if other["k"] in ("nil", "true", "false", "str", "table", "func"):
            return
        if self.shape_of(other) in ("str", "other"):
            return
        self.bump_pos_vars(pos_e)

    def utf8_string_expr(self, n):
        """utf8 位置参数所属的**字符串表达式**。

        处理两种形状：
          * 直接调用 `utf8.len(s, 0, 2)` / `utf8.offset(s, 1, 2)`：串是第 0 参；
          * 函数引用当实参 `checkerror(msg, utf8.len, s, 0, 2)`：串在函数引用
            的**后一个**实参。
        参考里 0 不是合法位置，方言里 0 是首字符 ⇒ "越界"用例要换成
        `-1 - #s`（对任何长度都落到负数区，必然越界）。"""
        p = self.parent(n)
        while p is not None and p["k"] == "paren":
            p = self.parent(p)
        if p is None or p["k"] != "call":
            return None
        args = self.args(p)
        for j, a in enumerate(args):
            if self.pos_table_ref(a) is not None:
                return self.frag(args[j + 1]) if j + 1 < len(args) else None
        return self.frag(args[0]) if args else None

    def pos_base(self, n):
        """表达式里承载"位置"的那个子表达式（`p - 1` 的 p）。"""
        if not is_node(n):
            return None
        if n["k"] == "paren":
            return self.pos_base(n["c"])
        if self.expr_kind(n) == "pos":
            if n["k"] in ("name", "call", "index"):
                return n
            for c in children(n):
                r = self.pos_base(c)
                if r is not None:
                    return r
        return None

    def call_string_expr(self, n):
        """`sub/byte` 的 end 位是字面量 0 时，取被切的那个字符串的源文本。

        方言里"空区间"要写成 `j < i`，而 `j = 0` 在方言里是首字符。用
        `j = -1 - #s`：负数归一化后是 −1，恒小于任何归一化后的 i（i 被夹到
        `>= 0`）⇒ 对所有 i 都是空区间，而且不需要知道 i 是什么。"""
        p = self.parent(n)
        while p is not None and p["k"] == "paren":
            p = self.parent(p)
        if p is None or p["k"] != "call":
            return None
        if p.get("m") is not None:
            return self.frag(p["fn"])
        a = p.get("a") or []
        return self.frag(a[0]) if a else None

    def compensate_inside(self, n):
        """把整个表达式包 −1 之前，先把里面的**整数键变量**补回参考值。

        `t[2^i]`：i 是 `ipairs` 的键变量，存的是 `i_ref-1`；参考键是 `2^i_ref`，
        方言键要 `2^i_ref - 1 = 2^(i+1) - 1`。只包一层 −1（`2^i - 1`）会算错
        指数。加/减链不走这里（锚点会把 −1 落在正确的那一项上，`t[i+1]` 的
        `(i-1)+1` 正好是方言键）。
        **不钻进 index/call**：那些位置的键/实参由别处处理，盲目 +1 会把
        `a[b[i]]` 的内层整数键也改掉。
        """
        stack = list(children(n))
        while stack:
            x = stack.pop()
            if x["k"] == "name" and self.keyid(x) is not None:
                self.edit(x, f"(({FRAG}) + 1)", "key-to-data")
            elif x["k"] in ("index", "call"):
                continue
            else:
                stack.extend(children(x))

    def shift_anchor(self, n, rule):
        """把锚点的取值改成"参考值 − 1"。"""
        k = n["k"]
        # 非整数键（nil/布尔/表/函数/串）在任何位置上下文里都**原样**。
        # `next(a, nil)` 的初值键被当成候选整数时会被写成 `(nil)-1`（实测
        # nextvar.lua:706）。串本来在 mark() 里就跳过，这里一并兜住。
        if k in ("nil", "true", "false", "table", "func", "str"):
            return
        if k == "int":
            v = n["v"]
            if rule == "utf8-pos":
                # utf8 位置是 0-based；负数**两侧同义**（-1 = 最后一个字符，
                # 参考 `len+pos+1`、方言 `len+pos` 落到同一字节），所以原样。
                # 参考里 0 不是合法位置（1-based），方言里 0 是首字符 ⇒ 用它
                # 测"越界"的地方要换成 -1（utf8.lua:158 的 `utf8.len(s,0,2)`）。
                if v > 0:
                    self.edit(n, str(v - 1), rule)
                elif v == 0:
                    s_expr = self.utf8_string_expr(n)
                    if s_expr is None:
                        self.flag("flag-pos-quirk", n,
                                  "utf8 位置 0（参考越界）认不出所属串，未改")
                        return
                    self.edit(n, f"(-1 - #({s_expr}))", rule)
                return
            # **字符串位置是条件式映射**（DIALECT §2）：`p > 0 → p−1；p <= 0 原样`。
            # 两侧对 `p <= 0` 的含义本来就重合：参考 `posrelat(p) = len+p+1` 再夹到
            # `>= 1`，方言 `len+p` 再夹到 `>= 0`——落到同一个字符上。
            # 以前无条件 −1，于是 `sub(s,-4)` 变成 `sub(s,-5)`、
            # `sub(s,0,0)` 变成 `sub(s,-1,-1)`：官方 strings.lua 的 18 条断言当场炸
            # （实测 0/142，而且**每一行都错**，看输出像"整体错一行"）。
            # 表位置（`table-pos`）**不适用**：表键的全域平移是 k−1（ADR-0012），
            # 含 0 与负数，所以那条保持无条件 −1。
            if rule == "string-pos-end" and v == 0:
                # DIALECT §2 的 quirk ③：参考 `j == 0` 是空区间，方言 `j == 0`
                # 是首字符。官方套件里只有两条（strings.lua:44 与 :99），都走这里。
                s_expr = self.call_string_expr(n)
                if s_expr is None:
                    self.flag("flag-pos-quirk", n,
                              "end 位是 0 但认不出被切的串，未改")
                    return
                self.edit(n, f"(-1 - #({s_expr}))", "string-pos-end")
                return
            if rule in ("string-pos", "string-pos-end") and v <= 0:
                self.edit(n, str(v), rule)
                return
            self.edit(n, str(v - 1), rule if rule != "key-literal"
                      else "key-literal")
            return
        if k == "flt":
            self.flag("flag-pos-quirk", n, "位置上是浮点字面量，不改（参考也当整数用）")
            return
        if k == "index" and self.is_minint_expr(n, "mininteger"):
            # `[math.mininteger]` 当键：参考键 minI 在方言里没有对应值
            # （ADR-0012 §1 推论 2），`mini - 1` 会静默溢出成 maxinteger。
            # 表键保持原值，期望值也保持（nextvar.lua:120 的 ipairs 回绕测试）。
            self.flag("flag-min-key", n,
                      "mininteger 当键，方言无对应值（ADR-0012）")
            return
        if k == "index" and n.get("key", {}).get("k") == "str" \
                and rule == "table-pos":
            # `table.unpack(args, 1, args.n)`：`args.n` 是计数，方言末端 −1；
            # 但 nil 要**保留**——参考把显式 nil 当"没给"，用默认末端
            # （vararg.lua:47 的 `call(print, {'+'})` 里 args.n 就是 nil）。
            self.edit(n, f"(({FRAG}) and (({FRAG}) - 1) or nil)", rule)
            return
        if k == "index" and rule in ("string-pos", "string-pos-end",
                                     "utf8-pos"):
            # 位置上下文里的下标表达式 `t[k] - 1`：**只平移键，不平移取出来的值**
            # （mark() 里那段注释的完整理由）。以前只拦住了"直接是 t[k]"的形状，
            # 但 resolve_pos 会把 `t[k] - 1` 的锚点解析到里面的 `t[k]`，于是值被
            # 多减一次——pm.lua:117 的 `t[#t] - 1` 实测变成 `(t[#t] - 1) - 1`。
            return
        if k == "call" and self.is_next_call(n):
            # `next(t, k)` 的**第一个返回值是方言键**（与 pairs 同族），键位置
            # 里再 −1 就查不到：vararg.lua:117 的嵌套 `next(t, next(t, ...))`
            # 会变成 `(next(...)) - 1` ⇒ "invalid key to 'next'"。
            return
        if k == "name":
            if self.keyid(n) is not None:
                return  # 键变量：值已平移
            if self.is_value_key(n):
                return  # pairs 的键：值本来就是方言键
            did = self.declid(n)
            if did in self.pos_vars or did in self.ref_pos_params:
                # 已经是**方言位置**（utf8.offset 的返回值、行号字段、
                # `()` 捕获；或 helper 的期望值形参——调用点已经减过）。
                # 位置上下文里再 −1 就错两格。
                # 例外：当**闭区间末端**用时，`p - 1` 在 p == 0 时会变成 −1
                # （方言的 −1 是"最后一个字符"，不是"串首之前"）。空匹配在
                # 串首时的通用写法与 find 次值同一条：`-1 - #s`。
                if rule == "string-pos-end":
                    s_expr = self.call_string_expr(n)
                    if s_expr is None:
                        self.flag("flag-pos-quirk", n,
                                  "位置变量当 end 用，但认不出被切的串")
                        return
                    self.edit(n,
                              f"(({FRAG}) - ((({FRAG}) == 0) and "
                              f"#({s_expr}) or 0))", "string-pos-end")
                return
            if rule in ("string-pos", "string-pos-end", "utf8-pos"):
                # find 的首个返回值读出来**已经是**方言位置（s0 = s−1）。
                if did in self.find_start:
                    return
                # find 的次值是**半开**末端（数值 = 参考闭端）；当闭区间末端用时
                # 要 −1。但空匹配在串首时 e == 0，`e - 1` 会变成 −1——方言的
                # −1 是"最后一个字符"，不是"串首之前"（`f('aaa','b*')` 实测）。
                # 空区间的通用写法是 `j = -1 - #s`（见 call_string_expr）。
                if rule == "string-pos-end" and did in self.find_end:
                    s_expr = self.call_string_expr(n)
                    if s_expr is None:
                        self.flag("flag-pos-quirk", n,
                                  "find 次值当 end 用，但认不出被切的串")
                        return
                    self.edit(n,
                              f"(({FRAG}) - 1 - ((({FRAG}) == 0) and "
                              f"#({s_expr}) or 0))", "string-pos-end")
                    return
                # mininteger 走 `p <= 0` 那条：`mini - 1` 会溢出成 maxinteger，
                # 而参考对这个值本来也夹到串首（实测 strings.lua:51-53）。
                if did in self.int_low:
                    return
            elif did in self.int_low:
                # 表键：参考键 minI 在方言里没有对应值（ADR-0012 §1 推论 2）。
                # 写 `mini - 1` 会静默溢出成 maxinteger——那是转换器自己造的错，
                # 不是方言差异，所以报旗不猜。
                self.flag("flag-min-key", n,
                          "mininteger 当表键，方言无对应值（ADR-0012）")
                return
            if self.shape_of(n) is None and rule.startswith("key"):
                # 形状未知的键（典型：`for _, k in pairs(keys)` 里的 k，keys 是
                # 混合键表）：参考只平移**整数键**（ADR-0012），整值浮点键会被
                # 规范化成整数键、字符串 "3" 却是另一个键。所以运行期按
                # math.type 分派，不能用 math.tointeger（它把 "3" 转成 3，
                # 会把字符串键也平移掉）。vararg.lua:237 的 `t[k]` 现场。
                # 用 `_ENV.math` 而不是 `math`：严格档里模块可能没有
                # `global math`（bwcoercion.lua 只声明 `global none`），
                # 裸名会被判 "variable 'math' not declared"。
                f = FRAG
                self.edit(
                    n,
                    f"((_ENV.math.type({f}) == \"integer\" and ({f}) - 1) or "
                    f"(_ENV.math.type({f}) == \"float\" and "
                    f"_ENV.math.tointeger({f}) and "
                    f"(_ENV.math.tointeger({f}) - 1)) or {f})",
                    "key-wrap-cond")
                return
            self.edit(n, f"(({FRAG}) - 1)", "key-wrap")
            return
        if k == "un" and n["op"] == "-" and \
                rule in ("string-pos", "string-pos-end", "utf8-pos",
                         "debug-pos", "select-index"):
            # 字符串/utf8/调试变量索引的**负值**原样：`-1` 是"最后一个"、
            # 调试索引里负数另有所指。`-#x` 这类表达式也不能包条件式
            # （tpack.lua:311 的 `unpack(..., -#x)`）。
            return
        if k == "un" and n["op"] == "#":
            self.edit(n, f"(({FRAG}) - 1)", "key-len")
            return
        if rule == "string-pos-end" and self.expr_kind(n) == "pos":
            # 位置表达式当闭区间末端：值本身已经是"参考末端 − 1"，
            # 只有 0（串首之前）要换成空区间 `-1 - #s`。
            base = self.pos_base(n)
            s_expr = self.call_string_expr(n)
            if base is None or s_expr is None:
                self.flag("flag-pos-quirk", n,
                          "位置表达式当 end 用，但认不出基准/被切的串")
                return
            self.edit(n,
                      f"(({FRAG}) - ((({self.frag(base)}) == 0) and "
                      f"#({s_expr}) or 0))", "string-pos-end")
            return
        numeric = (k == "bin" and n["op"] in
                   ("+", "-", "*", "/", "//", "%", "^", "&", "|", "~",
                    "<<", ">>")) or (k == "un" and n["op"] in ("-", "~"))
        if k in ("bin", "un"):
            self.compensate_inside(n)
        if rule == "pos-key-sum":
            # 位置与键的混合和：键变量补回参考值，整体不再 −1。
            self.pos_no_shift.add(id(n))
            return
        if rule == "utf8-pos":
            # utf8 的位置是字节下标，整数表达式直接 −1（不用浮点规范化）。
            self.edit(n, f"(({FRAG}) - 1)", rule)
            return
        if numeric:
            # 数值表达式的值可能是**浮点**（`2^i`、`n/2`）。参考索引时会把
            # "整值浮点"规范化成整数键，方言的整数键要再 −1；但**非整浮点键
            # 不平移**（ADR-0012 只平移整数键）。静态分不出，生成运行期条件：
            #   math.tointeger(v) 非空 ⇒ 整数键 ⇒ v-1；否则原样。
            # 实测 nextvar.lua:353 的 `t[2^i]`：2^62 是浮点，直接 `2^62 - 1`
            # 会被浮点舍入回 2^62，和查询用的整数 `(1<<lim)-1` 对不上。
            self.edit(n,
                      f"((math.tointeger({FRAG}) and "
                      f"(math.tointeger({FRAG}) - 1)) or ({FRAG}))",
                      "key-wrap-float")
            return
        if k == "table":
            # 整张表都是参考坐标的期望值（db.lua:19 的行号列表 `{2,3,…}`）。
            # 正整数字面量直接 −1；算术表达式（`{1, 2+i, …}`）整段包一层；
            # 嵌套表递归打标；字符串/布尔等不动。
            for el in n.get("l", []):
                if el.get("k") == "int":
                    if el["v"] > 0:
                        self.edit(el, str(el["v"] - 1), rule)
                elif el.get("k") == "table":
                    self.pos[id(el)] = rule
                elif el.get("k") == "bin" and el.get("op") in (
                        "+", "-", "*", "/", "//", "%", "^"):
                    self.pos[id(el)] = rule
            return
        self.edit(n, f"(({FRAG}) - 1)", "key-wrap")

    def data_space(self, n):
        """键变量的**这一次出现**在数据空间里吗（⇒ 要补偿 +1）？
        穿过算术/括号往上走，看第一个有身份的父亲。"""
        cur, p = n, self.parent(n)
        if id(cur) in self.pos_no_shift:
            return False
        while p is not None and p["k"] in ("bin", "un", "paren"):
            if p["k"] == "un" and p["op"] in ("#", "not"):
                # `#x` 的操作数是表/串，`not x` 的结果是布尔——都不是"把键
                # 当数值用"。但 `-x` / `~x` 是算术，值要继续往外流：以前把
                # 所有一元运算都当"不流出"，于是 `-1 << (i*8)` 里的键变量
                # 没被补偿（tpack.lua:97 的掩码算错，后两行跟着炸）。
                return False
            cur, p = p, self.parent(p)
            if id(cur) in self.pos_no_shift:
                return False
        if p is None:
            return False
        if id(cur) in self.pos or id(cur) in self.pos_no_shift:
            return False  # 位置上下文（表键、字符串位置、select 下标…）
        if p["k"] == "assign":
            return any(id(cur) == id(x) for x in p.get("ex", []))
        if p["k"] == "call":
            return any(id(cur) == id(a) for a in self.args(p))
        if p["k"] == "index":
            return False  # 表本体或它的键，都不是"把键当数据"
        return True  # 表构造器 / return / local / 循环界 / 条件

    def emit(self):
        for n in self.walk():
            rule = self.pos.get(id(n))
            if rule is not None:
                self.shift_anchor(n, rule)
        for n in self.walk():
            if n["k"] != "name" or not self.data_space(n):
                continue
            if self.keyid(n) is not None:
                # `ipairs` 的整数下标：值已经平移过，数据空间要补回参考值。
                self.edit(n, f"(({FRAG}) + 1)", "key-to-data")
            elif self.is_value_key(n):
                # `pairs` 的键：**运行时才知道是不是整数键**。整数键在方言里
                # 已经 −1，比较/拼接时要补回参考值；字符串/表键原样。
                # 一刀切 +1 会把表键变成 "arithmetic on a table value"
                # （gc.lua:230），一刀切不补会让 `k == v` 在整数键上错一格
                # （gc.lua:249）。所以这里生成**条件表达式**，判据是
                # `math.type(k) == "integer"`（浮点键不随方言平移，ADR-0012）。
                self.edit(n,
                          f'((math.type({FRAG}) == "integer") and '
                          f"(({FRAG}) + 1) or ({FRAG}))",
                          "key-to-data-cond")

    def collect_pos_tables(self):
        """把"只装位置值的表"记下来：`table.insert(tr, <pos>)` / `tr[#tr+1] = <pos>`。

        只认**位置值**写进去的那几格（本文件里是 hook 的行号参数 `l`）。
        认出来之后 `tr[i]` 的坐标身份就是 pos，比较时两侧都在位置坐标里，
        `count_compare` 不会误把位置侧 +1 回参考值。"""
        self.pos_tables = set()

        def target(e):
            if not is_node(e) or e["k"] != "name":
                return None
            d = self.resolve(e["v"], e["s"])
            return (d[0], d[2]) if d is not None else None

        for n in self.walk():
            if n["k"] != "call" or n.get("m") is not None:
                continue
            a = self.args(n)
            if len(a) < 2:
                continue
            if not (self.is_lib_call(n, "table", "insert")
                    or (n["fn"].get("k") == "index"
                        and n["fn"].get("key", {}).get("v") == "insert")):
                continue
            # `table.insert(t, v)`：两参形式的 arg 1 是值。
            if self.expr_kind(a[-1]) == "pos":
                d = target(a[0])
                if d is not None:
                    self.pos_tables.add(d)

    def mark_message_expectations(self):
        """报错消息里带**位置**的期望值：`"at index " .. maxi`。

        方言的报错索引是 0-based（DIALECT §3），参考消息里的下标要减一
        （strings.lua:398 的 `table.concat` 报 `at index maxi`，本侧报
        `maxi-1`）。只认 "at index" 这条消息形状；`mini` 是位置下界的哨兵，
        两侧同值，不动。"""
        for n in self.walk():
            if n["k"] != "bin" or n["op"] != ".." or len(n["c"]) != 2:
                continue
            for x, y in ((n["c"][0], n["c"][1]),
                         (n["c"][1], n["c"][0])):
                if x.get("k") != "str" or "at index" not in (x.get("v") or ""):
                    continue
                if y.get("k") == "name" and self.declid(y) in self.int_low:
                    continue
                self.mark(y, "find-compare")

    def check_strings(self):
        """报错消息里写死的**行号**：`":1: attempt to assign…"`。

        被 `load` 的源码串由本侧解析，报错行号是 0-based；参考期望值 1 要变 0
        （constructs.lua:245/255/260）。只动正整数，`:` 分隔的其它内容不碰。"""
        # 两种写法都要认：普通串里的 `:2:`，以及 Lua 模式里的 `%:2%:`
        # （goto.lua:307 的 `checkerr(..., "%:2%: attempt to assign …")`）。
        # 单边带 `%` 的形状语义不同（比如 `%d:%d` 的时间串），不碰。
        # 注意 `%:2%:` 里**两个冒号各带一个 `%`**（`%:` 才是转义后的冒号），
        # 所以是两条模式，不是"可选百分号"。
        # `"line 5"` / `"to close '{' at line 1"`：**消息里的行号**也是 0-based
        # （我们的 parser/lexer 生成 "line %d"），期望串要跟着减一。
        line_pat = re.compile(r"\bline (\d+)")
        pat = re.compile(r"%:(\d+)%:|:(\d+):")

        def repl(m):
            if m.group(1) is not None:
                num = int(m.group(1))
                return m.group(0) if num <= 0 else f"%:{num - 1}%:"
            num = int(m.group(2))
            return m.group(0) if num <= 0 else f":{num - 1}:"

        for n in self.walk():
            if n["k"] != "str" or not isinstance(n.get("v"), str):
                continue
            raw = self.frag(n)
            new = raw
            if pat.search(new):
                new = pat.sub(repl, new)
            if line_pat.search(new):
                new = line_pat.sub(
                    lambda m: f"line {max(int(m.group(1)) - 1, 0)}"
                    if int(m.group(1)) > 0 else m.group(0), new)
            if new != raw:
                self.edit(n, new, "line-in-string")
            elif pat.search(raw):
                self.flag("flag-line-in-string", n,
                          "串里有 `:行号:` 形状且行号为 0，未改")

    def check_line_args(self):
        """**实参位置上的期望行号**：官方套件的两个助手
        `lineerror(s, l, w)` / `stxlineerror(s, l, w)`（errors.lua:424/520）。

        `l` 是参考坐标的行号，方言 0-based 要减一；`false`（"期望消息里没有
        行号"那格）与非整数字面量不动。只认**解析到本文件局部声明**的同名
        函数——这是个套件约定，不是语言机制，别让全局同名函数也被改。"""
        for n in self.walk():
            if n["k"] != "call" or n.get("m") is not None:
                continue
            fn = n["fn"]
            if fn.get("k") != "name":
                continue
            nm = fn.get("v")
            if self.declid(fn) is None:
                continue
            a = self.args(n)
            if nm in ("lineerror", "stxlineerror"):
                idx = 1
            elif nm == "checksyntax" and len(a) == 4:
                # **只有文件级那个 4 参版本**：errors.lua:72 的局部 checksyntax
                # 是 (prog, msg, line)，它的行号已经由 `pos-param` 在调用点
                # 平移过；这里再改就是同一格两次编辑（apply 会拒绝）。
                idx = 3
            else:
                continue
            if len(a) <= idx or a[idx].get("k") != "int":
                continue
            # 同一格可能已经被 `pos-param` 处理过（文件级 checksyntax 在
            # 局部同名函数声明**之前**的调用，`callee_func` 能认对）：重复
            # 编辑会被 apply 拒绝，而且会错两格。
            if any(e[0] == a[idx]["s"] and e[1] == a[idx]["e"]
                   for e in self.edits):
                continue
            v = a[idx].get("v")
            if isinstance(v, int) and v > 0:
                self.edit(a[idx], str(v - 1), "test-line-arg")

    # ---------- 主流程 ----------
    def run(self):
        self.collect_decls()
        self.collect_decl_inits()
        self.funcs = self.func_decls()
        self.collect_aliases()
        self.shapes = {}
        self.collect_shapes()
        self.collect_func_defs()
        # 这两条给 pos_vars 添"行号/位置"形参，**必须早于** propagate_pos_vars：
        # `L = l - 1`（l 是钩子行号）要靠传播把 L 也标成行号（db.lua:365）。
        self.mark_hook_params()
        self.mark_pattern_func_params()
        self.classify_bindings()
        self.pos_tables = set()  # 先立空集：propagate_pos_vars 里的 expr_kind 要读
        self.propagate_pos_vars()
        self.collect_pos_tables()
        self.position_param_analysis()
        self.mark_metamethod_params()
        # 键类型与位置上下文互相定义 ⇒ 迭代到不动点
        for _ in range(8):
            before = len(self.key_vars)
            self.pos, self.pos_uses = {}, {}
            self.mark_positions(self.root)
            for n in self.walk():
                if n["k"] == "numfor" and \
                        self.pos_uses.get((n["v"], n["b"]["s"]), 0) > 0:
                    self.key_vars.add((n["v"], n["b"]["s"]))
            if len(self.key_vars) == before:
                break
        self.pos = {}
        self.mark_positions(self.root)
        self.mark_value_comparisons()
        self.mark_message_expectations()
        self.shift_pos_var_inits()
        self.emit()
        self.check_strings()
        self.check_line_args()
        return self.apply()

    def apply(self):
        """嵌套编辑的渲染：外层 text 里的 FRAG 换成"内层编辑已应用"的片段。
        为什么会有嵌套：`t[f(string.sub(s,2,3))]` 的键整体要包一层 −1，而里面
        那个 `2` 是另一条规则（string-pos）的靶。第一版在这里判"区间重叠就报错"，
        于是 vararg.lua 直接 TRANSFAIL——重叠不是 bug，是**必须支持**的形状。"""
        eds = sorted(self.edits, key=lambda x: (x[0], -x[1]))
        tree, stack = [], []
        for ed in eds:
            node = [ed[0], ed[1], ed[2], []]
            while stack and stack[-1][1] <= ed[0]:
                stack.pop()
            if stack:
                stack[-1][3].append(node)
            else:
                tree.append(node)
            stack.append(node)

        def render(nodes, s, e):
            """深度优先：先把子编辑渲染进 inner，再替换外层 text 里的 FRAG。"""
            out, pos = [], s
            for (a, b, text, kids) in nodes:
                out.append(self.src[pos:a])
                inner = render(kids, a, b)
                if FRAG in text:
                    out.append(text.replace(FRAG, inner))
                else:
                    if kids:
                        raise SystemExit(f"嵌套编辑落在非包裹型替换里：[{a},{b})")
                    out.append(text)
                pos = b
            out.append(self.src[pos:e])
            return "".join(out)

        return render(tree, 0, len(self.src))


# ---------- 人工分支 ----------
# 方言里**没有机械对应**的形状（登记在 PLAN 里），逐条人工给出方言版。
# 每条都必须**恰好命中一次**：命中 0 次说明转换器或原文变了，立刻炸；
# 命中多次说明规则写得太宽。人工分支不是"放过"——它和别处一样进 m8diff 对拍。
HAND = {
    # `string.gsub` 模式里的**位置捕获 `()`** 在方言里是 0-based，替换串 `%1`
    # 因此产出 `01o 45o`。这不是库缺陷，是方言语义；期望串只能人工换成方言值。
    "pm": [
        ("assert(string.gsub('alo alo', '()[al]', '%1') == '12o 56o')",
         "assert(string.gsub('alo alo', '()[al]', '%1') == '01o 45o')", 1),
        # `()` 位置捕获当循环变量：i 是方言位置（0 起），手工计数器 a 要跟着
        # 变成"上一个位置 + 1"的方言写法，末尾 `a == 5` 已经是方言计数。
        ("for i in string.gmatch('abcde', '()') do assert(i == a+1); a=i end",
         "for i in string.gmatch('abcde', '()') do assert(i == a); a = i + 1 end",
         1),
        # 上面那种计数的终值是"下一个位置"，与参考同为 6（转换器把它当位置减了 1）。
        ("assert(a==5)", "assert(a==6)", 1),
        # `a` 在同文件更早被标成位置变量（`a = i`），这一处是**计数**比较，
        # 转换器把它减了 1；参考值 3 才是对的。
        ("assert(a == 2)", "assert(a == 3)", 1),
    ],
    # `big.lua` 用 `string.format` 现造一段**嵌套源码**。转换器不进字符串、
    # 也分不清 format 的哪个实参是键——第一个 `lim-1` 是 `X[...]` 的**下标**
    # （方言要 −1），第二个 `lim-2` 是**值**（不动）。机械规则两头都会错：
    # 都不改 ⇒ `X[lim-1] == lim-2` 恒假；都改 ⇒ 变成查倒数第三个元素。
    "big": [
        ('("assert(X[%d] == %d)"):format(lim - 1, lim - 2)',
         '("assert(X[%d] == %d)"):format(lim - 2, lim - 2)', 1),
    ],
    # `verybig.lua` 的 `prog = [[ … ]]` 是**完整的程序源码**（运行期写到临时文件
    # 再 dofile）。转换器把字符串一律当不透明数据，所以里面三处索引还是参考写法。
    # 这不是"漏改"——字符串里绝大多数内容就是数据，只有这一处是代码；
    # 逐条人工给，和 db.lua 的嵌套源码同一个做法。
    "verybig": [
        ('assert(b[1] == "a10" and b[2] == 5 and b[#b-1] == "a50009")',
         'assert(b[0] == "a10" and b[1] == 5 and b[#b-2] == "a50009")', 1),
        ('assert(xxxx(3) == "a11")', 'assert(xxxx(2) == "a11")', 1),
    ],
    # `main.lua` 里也有**字符串里的嵌套源码**：`prepfile` 把字符串写成临时
    # 文件、再用 progname 跑它，另有几段直接进 shell（`echo "…" | lua`）。
    # 转换器一律不进字符串，所以 `arg` 的索引全是参考的 0/±1 基。
    # `#arg` 是计数，两侧同值，不动。
    "main": [
        ("RUN('echo \"print(arg[1])\" | lua - -h > %s', out)",
         "RUN('echo \"print(arg[0])\" | lua - -h > %s', out)", 1),
        ('RUN(\'env LUA_INIT="X=tonumber(arg[1])" lua %s 3.2 > %s\', prog, out)',
         'RUN(\'env LUA_INIT="X=tonumber(arg[0])" lua %s 3.2 > %s\', prog, out)', 1),
        ("RUN('echo \"print(...)\" | lua -e \"arg[1] = 100\" - > %s', out)",
         "RUN('echo \"print(...)\" | lua -e \"arg[0] = 100\" - > %s', out)", 1),
        # `local a = [[ … ]]`：整段是程序（prepfile(a) 之后用 progname 跑）。
        # 位置平移 −1；期望值（'a'/'b'/'c'/'--'/"-e "/undef）是数据，不动。
        ("  assert(#arg == 3 and arg[1] == 'a' and\n"
         "         arg[2] == 'b' and arg[3] == 'c')\n"
         "  assert(arg[-1] == '--' and arg[-2] == \"-e \" and arg[-3] == '%s')\n"
         "  assert(arg[4] == undef and arg[-4] == undef)\n",
         "  assert(#arg == 3 and arg[0] == 'a' and\n"
         "         arg[1] == 'b' and arg[2] == 'c')\n"
         "  assert(arg[-2] == '--' and arg[-3] == \"-e \" and arg[-4] == '%s')\n"
         "  assert(arg[3] == undef and arg[-5] == undef)\n", 1),
    ],
    # `__pairs` 自定义迭代器交回的键**不是表键**（表是空的），是迭代器自己造的
    # 序号：参考写 `return foo, x, 0` 然后 foo 交回 1,2,3…。方言无法知道这种
    # 合成键要不要平移，所以这里保留原值（PLAN 登记的 nextvar 人工分支）。
    "nextvar": [
        ('assert(((math.type(k) == "integer") and ((k) + 1) or (k)) == i '
         'and v == ((math.type(k) == "integer") and ((k) + 1) or (k))+1)',
         'assert(k == i and v == k + 1)', 1),
        # `__pairs` 自定义迭代器：状态 `#t + 1` 与迭代器里的 `i - inc` 都是
        # **参考坐标**的键。方言里表键整体 −1，于是起点 `#t + 1` → `#t`，
        # 迭代器里的 `t[i - inc]` 直接用方言键（i 已经是方言键）；循环条件
        # 也要从"i > 1"（参考第一键是 1）改成"i >= 1"（方言第一键是 0）。
        ("             if i > 1 then return i - inc, t[((_ENV.math.type(i) == \"integer\" and (i) - 1) or (_ENV.math.type(i) == \"float\" and _ENV.math.tointeger(i) and (_ENV.math.tointeger(i) - 1)) or i) - inc]  else return nil end",
         "             if i >= 1 then return i - inc, t[i - inc]"
         "  else return nil end", 1),
        ("           end, t, #t + 1", "           end, t, #t", 1),
    ],
    # 被 `load` 的**源码串**不经过转换器（嵌套源码），里面引用表键的代码仍是
    # 1-based。db.lua:199 的 `b[1]` 在方言的 `{10}` 上是 nil（键是 0）。
    "db": [
        ("     a = b[1] X + Y b[1]", "     a = b[0] X + Y b[0]", 1),
        # C 帧的"槽"就是**实参槽**：参考 `debug.getlocal(0, 2)` 读到的值正是它
        # 自己的第 2 个实参 2；方言把索引平移成 1 之后读到的是 1。所以期望值
        # 必须跟着变成 1 —— 变的是"第几个槽"，`(C temporary)` 语义没动。
        ("local n, v = debug.getlocal(0, 1)\n"
         "assert(v == 2 and n == \"(C temporary)\")",
         "local n, v = debug.getlocal(0, 1)\n"
         "assert(v == 1 and n == \"(C temporary)\")", 1),
        # hook 抓的是**调用实参本身**：参考 `select(2, 10, …)` 抓到的首元素是 2，
        # 方言的调用点已经改成 `select(1, …)`（select 的索引 0-based），抓到的
        # 就是 1。期望表是数据，不是位置，只能跟着改。
        ("eqseq(inp, {2, 10, 20, 30, 40})",
         "eqseq(inp, {1, 10, 20, 30, 40})", 1),
        # `t[a]` 的键类型静态未知 ⇒ 方言要在运行期用 `_ENV.math.type` 分派
        # （ADR-0012 只平移整数键）。这两个函数**本来只被 getinfo 看、从不调用**，
        # 但多出来的 `_ENV` 引用是实打实的一个上值 ⇒ 期望的 nups 各 +1。
        # 这不是方言缺陷：被检查的是"代码里到底有几个上值"。
        ("assert(t.isvararg == true and t.nparams == 2 and t.nups == 1)",
         "assert(t.isvararg == true and t.nparams == 2 and t.nups == 2)", 1),
        ("assert(t.isvararg == true and t.nparams == 2 and t.nups == 0)",
         "assert(t.isvararg == true and t.nparams == 2 and t.nups == 1)", 1),
        # `c` 来自 `pcall(coroutine.resume, co)` 的第三个返回值（协程里 yield 的
        # currentline），也是**方言位置**。转换器没有这条数据流，把位置侧 +1 回
        # 参考坐标；两侧本来就在同一坐标里，不能加。
        ("assert(a and b and c == ((l.currentline+1) + 1))",
         "assert(a and b and c == l.currentline+1)", 1),
        # 下面这一整块是 `prog = [[ … ]]` 里的**嵌套源码**（先 load 再
        # `string.dump(..., true)` 剥调试信息）。转换器不进字符串，里面的
        # 局部/上值索引仍是 1-based，只能人工平移；`currentline == -1` 是
        # 哨兵，两侧同值，不动。
        ("local n, v = debug.getlocal(1, 1)",
         "local n, v = debug.getlocal(1, 0)", 1),
        ("n, v = debug.getlocal(1, 2)",
         "n, v = debug.getlocal(1, 1)", 1),
        ("n, v = debug.getupvalue(f, 1)",
         "n, v = debug.getupvalue(f, 0)", 1),
        ('assert(debug.setupvalue(f, 1, 13) == "(no name)")',
         'assert(debug.setupvalue(f, 0, 13) == "(no name)")', 1),
    ],
    # 同上：errors.lua 用 load 的源码串测"调用非函数时的名字推断"。
    # `{13}` 方言键是 0，计数器也要是 0，才仍指向那个 13。
    "errors": [
        ('"aaa={13}; local bbbb=1; aaa[bbbb](3)"',
         '"aaa={13}; local bbbb=0; aaa[bbbb](3)"', 2),
        # 这一段是 `checkmessage([[ … ]], "light userdata")` 的**嵌套源码**，
        # 转换器不进字符串：`debug.upvalueid(f, 1)` 的上值索引要换成方言的 0。
        ("local x = D.upvalueid(function () return debug end, 1)",
         "local x = D.upvalueid(function () return debug end, 0)", 1),
        # 消息里 `%d+` 抓的行号与 currentline **都是方言坐标**，相减的偏移
        # 不变（-2）；转换器把位置侧当计数又 +1 了。
        # （2026-11-03）同一个错法的第二种形状：`stack` 表里装的是从 traceback
        # 里 `:(%d+):` 抓出来的行号，`l1` 是 `debug.getinfo(...).currentline + 2`
        # ——两者都在方言坐标里，比较时不该再补。`stack[i]` 被正确平移成
        # `stack[i-1]`（下标空间），`l1` 却被 `pos-to-count` 加了 1，于是循环
        # 永远停不下来，撞到下一行 `assert(stack[i] == l)`（errors.lua 全门）。
        ("  while stack[((i) - 1)] ~= ((l1) + 1) do",
         "  while stack[((i) - 1)] ~= (l1) do", 1),
        ('  assert(tonumber(line) == ((debug.getinfo(1, "l").currentline - 2) + 1))',
         '  assert(tonumber(line) == debug.getinfo(1, "l").currentline - 2)', 1),
        # `xpcall(string.find, …)` 的返回值穿过 xpcall：首值是方言位置（0），
        # 次值是半开末端（与参考闭端同值）。转换器没有这条转手路径。
        ("assert(a and b == 1 and c == 2)",
         "assert(a and b == 0 and c == 2)", 1),
    ],
    # calls.lua:512-525 的二进制 chunk 头：ADR-0007 把**版本字节**改成 0xD5
    # （双向互斥），其余字段与参考相同。这是方言的规格，不是待修 bug。
    "calls": [
        # 注意 HAND 的替换文本最终按 **latin-1** 写盘：这里只能用 ASCII。
        ("    0x55,                   -- version 5.5 (0x55)",
         "    0xD5,                   -- version 5.5 (dialect byte, ADR-0007)", 1),
        # `sub(c, 1, i-1)` 在 i==1 时是**空区间**（参考 end=0）。方言里
        # end=-1 是"最后一个字符"，必须写成 `-1 - #c`（DIALECT §2 quirk ③）。
        ("    local s = string.sub(c, 0, i - 1) ..",
         "    local s = string.sub(c, 0, (i == 0 and -1 - #c or i - 1)) ..", 1),
    ],
    # 被测试的 chunk 由本文件写盘再 loadfile，行号期望值仍是参考坐标
    # （`currentline` 方言 0-based ⇒ 文件里 `# 注释\nreturn ...` 的 currentline 是 1）。
    "files": [
        ('testloadfile("# a comment\\nreturn require\'debug\'.getinfo(1)'
         '.currentline", 2)',
         'testloadfile("# a comment\\nreturn require\'debug\'.getinfo(1)'
         '.currentline", 1)', 1),
    ],
    # literals.lua 把一大段参考源码放进 `[=[ … ]=]` 再用 load 跑（嵌套源码）。
    # 里面两处引用位置：`string.find` 的首位置与 `string.sub` 的闭区间。
    "literals": [
        ("assert(string.find(a1, a2) == 34)",
         "assert(string.find(a1, a2) == 33)", 1),
        ("assert(string.sub(a, 1, 40) == string.sub(b, 1, 40))",
         "assert(string.sub(a, 0, 39) == string.sub(b, 0, 39))", 1),
        # 另一段嵌套源码返回自己的 `currentline`（方言 0-based ⇒ 比换行数少 1）。
        ("  assert(dostring(prog) == nn)",
         "  assert(dostring(prog) == nn - 1)", 1),
    ],
    # math.lua:851-877 的 "low-level" 随机数断言写死了参考引擎（4×64 位、
    # `rotl(s1*5,7)*9`）的输出位模式。git:AGENTS.md §7 明确：本侧换确定性引擎，
    # 这一段**永远过不去**，M8 转换时整体删除；同文件里"重播种子复现序列"
    # 与逐位统计检验与引擎无关，照跑。
    "math": [
        ("""-- low-level!! For the current implementation of random in Lua,
-- the first call after seed 1007 should return 0x7a7040a5a323c9d6
do
  -- all computations should work with 32-bit integers
  local h <const> = 0x7a7040a5   -- higher half
  local l <const> = 0xa323c9d6   -- lower half

  math.randomseed(1007)
  -- get the low 'intbits' of the 64-bit expected result
  local res = (h << 32 | l) & ~(~0 << intbits)
  assert(random(0) == res)

  math.randomseed(1007, 0)
  -- using higher bits to generate random floats; (the '% 2^32' converts
  -- 32-bit integers to floats as unsigned)
  local res
  if floatbits <= 32 then
    -- get all bits from the higher half
    res = (h >> (32 - floatbits)) % 2^32
  else
    -- get 32 bits from the higher half and the rest from the lower half
    res = (h % 2^32) * 2^(floatbits - 32) + ((l >> (64 - floatbits)) % 2^32)
  end
  local rand = random()
  assert(eq(rand, 0x0.7a7040a5a323c9d6, 2^-floatbits))
  assert(rand * 2^floatbits == res)
end
""", "", 1),
    ],
    # sort.lua 的 minI 测试：方言里 `minI` 当表键没有对应值（ADR-0012 §1
    # 推论 2），`minI ± 1` 还会静默溢出。这些断言在参考侧**不打印任何输出**，
    # 删掉不影响对拍面；保留它们只会测"转换器没法表达的程序"。
    "sort": [
        ("  a = table.move({[minI] = 1, [minI + 1] = 2, [minI + 2] = 3},\n"
         "                 minI, minI + 2, ((math.tointeger(-10) and "
         "(math.tointeger(-10) - 1)) or (-10)), {})\n"
         "  eqT(a, {[((math.tointeger(-10) and (math.tointeger(-10) - 1)) "
         "or (-10))] = 1, [((math.tointeger(-9) and (math.tointeger(-9) - 1)) "
         "or (-9))] = 2, [((math.tointeger(-8) and (math.tointeger(-8) - 1)) "
         "or (-8))] = 3})\n\n", "", 1),
        ("  a = table.move({[((maxI) - 1)] = 100}, ((maxI) - 1), "
         "((maxI) - 1), minI)\n"
         "  eqT(a, {[minI] = 100, [((maxI) - 1)] = 100})\n\n"
         "  a = table.move({[minI] = 100}, minI, minI, ((maxI) - 1))\n"
         "  eqT(a, {[minI] = 100, [((maxI) - 1)] = 100})\n\n", "", 1),
        ("  checkmove(minI, -2, -5, -2, maxI - 6)\n"
         "  checkmove(minI + 1, -1, -2, -1, maxI - 3)\n"
         "  checkmove(minI, -2, 0, minI, 0)  -- non overlapping\n"
         "  checkmove(minI + 1, -1, 1, minI + 1, 1)  -- non overlapping\n",
         "", 1),
        ('checkerror("too many", table.move, {}, minI, '
         '((math.tointeger(-1) and (math.tointeger(-1) - 1)) or (-1)), 0)\n',
         "", 1),
        ('checkerror("too many", table.move, {}, minI, ((maxI) - 1), 0)\n',
         "", 1),
        ('checkerror("wrap around", table.move, {}, minI, '
         '((math.tointeger(-2) and (math.tointeger(-2) - 1)) or (-2)), 1)\n',
         "", 1),
    ],
}


def apply_hand(name, text):
    for item in HAND.get(name, []):
        old, new = item[0], item[1]
        want = item[2] if len(item) > 2 else 1
        n = text.count(old)
        if n != want:
            raise SystemExit(
                f"人工分支失效：{name} 里这段出现 {n} 次（要求 {want} 次）：\n{old}")
        text = text.replace(old, new)
    return text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("-o", "--out")
    ap.add_argument("--report", action="store_true")
    ap.add_argument("--hits")
    a = ap.parse_args()
    t = Trans(a.src)
    out = t.run()
    name = os.path.splitext(os.path.basename(a.src))[0]
    out = apply_hand(name, out)
    if a.out:
        with open(a.out, "wb") as f:
            f.write(out.encode("latin-1"))
    elif not a.report and not a.hits:
        sys.stdout.write(out)
    if a.hits:
        json.dump({"file": os.path.basename(a.src),
                   "rules": {rl: [h for h in t.hits if h[0] == rl] for rl in RULES},
                   "flags": {fl: [f for f in t.flags if f[0] == fl]
                             for fl in FLAGS}},
                  open(a.hits, "w", encoding="utf-8"), ensure_ascii=False, indent=1)
    if a.report:
        print(f"=== {os.path.basename(a.src)}：{len(t.edits)} 处改写，"
              f"{len(t.flags)} 处报旗 ===")
        for r in RULES:
            hs = [h for h in t.hits if h[0] == r]
            if hs:
                print(f"  {r:<14} {len(hs):>4} 处  " +
                      ", ".join(f"L{h[1]}" for h in hs[:14]) +
                      (" …" if len(hs) > 14 else ""))
        for r in FLAGS:
            fs = [f for f in t.flags if f[0] == r]
            if fs:
                print(f"  ⚑ {r:<20} {len(fs):>3} 处")
                for f in fs[:5]:
                    print(f"      L{f[1]}  {f[2]}   «{f[3]}»")
    return 0


if __name__ == "__main__":
    sys.exit(main())
