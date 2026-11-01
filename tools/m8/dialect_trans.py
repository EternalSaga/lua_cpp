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
机械 ±1 会造出**不报错、只是安静算错**的程序（长程计划 §5 原话），那是最坏的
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
               "gmatch": {1: "string-pos"},
               "gsub": {4: "string-pos"},        # gsub(s, p, r, n, init)
               "unpack": {2: "string-pos"}},     # unpack(fmt, data, pos)
    "utf8": {"len": {1: "utf8-pos", 2: "utf8-pos"},
             "codepoint": {1: "utf8-pos", 2: "utf8-pos"},
             "offset": {2: "utf8-pos"}},         # offset(s, n, i)：n 是计数
    "table": {"insert": {1: "table-pos"},       # insert(t, pos, v) 的 pos
              "remove": {1: "table-pos"},
              "concat": {2: "table-pos", 3: "table-pos"},  # concat(t, sep, i, j)
              "unpack": {1: "table-pos", 2: "table-pos"},
              "move": {1: "table-pos", 2: "table-pos"}},
    "debug": {"getlocal": {1: "debug-pos"}, "setlocal": {1: "debug-pos"},
              "getupvalue": {1: "debug-pos"}, "setupvalue": {1: "debug-pos"},
              "upvalueid": {1: "debug-pos"},
              "upvaluejoin": {1: "debug-pos", 2: "debug-pos"}},
}
# 裸名（base 库）
BASE_POS = {"select": {0: "select-index"},
            "next": {1: "key-next"},
            "rawget": {1: "key-arg"}, "rawset": {1: "key-arg"},
            "rawequal": {1: "key-arg"}}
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
         "utf8-pos", "table-pos", "key-arg", "key-next", "debug-pos"]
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

    def classify_bindings(self):
        """局部变量 → {find 首值 / find 次值 / mininteger / maxinteger}。"""
        self.find_start = set()
        self.find_end = set()
        self.int_low = set()
        self.int_high = set()

        def bind(d, e, idx):
            if d is None or e is None:
                return
            if self.is_find_call(e):
                if idx <= 1:
                    (self.find_start if idx == 0 else self.find_end).add(
                        (d[0], d[2]))
            elif self.is_next_call(e):
                # next 的第一个返回值是方言键（与 pairs 同族）：键位置不平移，
                # 数据位置按整数条件补 +1。
                if idx == 0:
                    self.value_key_vars.add((d[0], d[2]))
            elif self.is_minint_expr(e, "mininteger"):
                self.int_low.add((d[0], d[2]))
            elif self.is_minint_expr(e, "maxinteger"):
                self.int_high.add((d[0], d[2]))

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
        if fn["k"] == "index" and fn["obj"]["k"] == "name" \
                and fn["key"]["k"] == "str":
            return DOT_POS.get(fn["obj"]["v"], {}).get(fn["key"]["v"])
        return None

    def is_insert_ref(self, fn):
        return (is_node(fn) and fn["k"] == "index"
                and fn.get("obj", {}).get("k") == "name"
                and fn["obj"].get("v") == "table"
                and fn.get("key", {}).get("v") == "insert")

    def pos_table(self, call):
        fn, m = call["fn"], call.get("m")
        if m is not None:
            return METHOD_POS.get(m)
        return self.pos_table_ref(fn)

    def collect_aliases(self):
        """局部别名 → (库名, 函数名)：`local unpack = table.unpack` 这类。
        只认"初始化器就是某个库表字段"的确定形状；后来重新赋值就不认了
        （别名集合在赋值处清掉，宁可不平移也不要乱平移）。"""
        self.aliases = {}

        def target(e):
            if not is_node(e) or e["k"] != "index":
                return None
            if e.get("obj", {}).get("k") != "name" or \
                    e.get("key", {}).get("k") != "str":
                return None
            return (e["obj"]["v"], e["key"]["v"])

        for n in self.walk():
            if n["k"] == "local":
                inits = n.get("i", [])
                for i, (name, _attr) in enumerate(n.get("d", [])):
                    d = self.resolve(name, n["e"])
                    if d is None:
                        continue
                    t = target(inits[i]) if i < len(inits) else None
                    if t is not None:
                        self.aliases[(d[0], d[2])] = t
            elif n["k"] == "assign":
                for i, tgt in enumerate(n.get("t", [])):
                    if tgt["k"] != "name":
                        continue
                    d = self.resolve(tgt["v"], tgt["s"])
                    if d is None:
                        continue
                    # 赋值覆盖别名：只有当整条赋值就是这一个目标、源也是
                    # 单个库字段时才保留；其余情况一律撤掉（保守）。
                    t = target(n["ex"][i]) if i < len(n.get("ex", [])) else None
                    if t is not None:
                        self.aliases[(d[0], d[2])] = t
                    else:
                        self.aliases.pop((d[0], d[2]), None)

    def resolve_pos(self, n, rule):
        """位置上下文表达式 ⇒ 真正要 −1 的那个**锚点**（可能没有）。"""
        while True:
            if n["k"] == "paren":
                n = n["c"]
                continue
            if n["k"] == "bin" and n["op"] in ("+", "-"):
                if any(self.is_key_expr(p) for p in n["c"]):
                    return None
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
        if n["k"] == "index":
            # **位置上下文里的下标表达式 ⇒ 只平移键，不动取出来的值**。
            # 理由：`t[k]` 的值是程序自己存进去的——若存的是 find/match 的位置，
            # 本侧的库已经返回 0-based，再减一就错两格（实测 pm.lua:117 的
            # `string.sub(s, t[1], t[#t] - 1)`：改成"键平移 + 值也减一"之后
            # 匹配结果整体偏一，差分立刻响）。若存的是计数，那是"值需要减一"，
            # 静态分不出来 ⇒ 交给差分当预言机，不在这儿猜。
            # **例外：`for` 的界**。`for i = 1, x.n do` 里的 `x.n` 是计数，
            # 方言要的是 `x.n - 1`（循环体 0..n-1）；不翻会让循环多走一格，
            # 索引到 nil（官方 vararg.lua:10 实测）。
            if rule != "for-bounds":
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
        return None

    def collect_shapes(self):
        """每个声明见过的值形状（初值 + 后续赋值 + **实参**）。
        为什么值得做：`_ENV[var] = true` 与 `self[x] = y`（`f2('k',12)` 传进来的）
        都是字符串键，平移会造出 `attempt to sub a 'string'` 的运行时错——
        虽然"响"了，但那是转换器自己造的响，不是方言差异。"""
        self.shapes = {}   # (name, vis_start) → set()

        def add(d, sh):
            if d is not None and sh:
                self.shapes.setdefault((d[0], d[2]), set()).add(sh)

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
                        self.mark(a, tbl[i])
                        self.count_pos_use(a)
            elif n.get("m") is None and n["fn"].get("k") == "name" \
                    and n["fn"].get("v") == "pcall":
                # `pcall(table.insert, t, pos, v)`：函数引用在实参里，直接调用的
                # 规则套不到。只对 pcall 做这一条（官方 nextvar.lua:555 用
                # `pcall(table.insert, a, 0, 20)` 测非法位置；方言里 0 是合法
                # 位置，必须把那个 0 变成 −1 才仍然非法）。
                args = self.args(n)
                if args:
                    ptbl = self.pos_table_ref(args[0])
                    if ptbl:
                        fargs = args[1:]
                        is_insert = self.is_insert_ref(args[0])
                        for i, a in enumerate(fargs):
                            if i not in ptbl:
                                continue
                            if is_insert and i == 1 and len(fargs) == 2:
                                continue
                            self.mark(a, ptbl[i])
                            self.count_pos_use(a)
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

        def is_start(e):
            if not is_node(e):
                return False
            if self.is_find_call(e) or self.is_next_call(e):
                return True
            return self.declid(e) in self.find_start

        def is_line_field(e):
            """`x.currentline` / `x.linedefined`：方言里是 0-based 行号
            （DIALECT §3），参考的期望字面量要 −1。只认正字面量——-1 是
            "没有行号"的哨兵，两侧同为 −1（db.lua:993 钉着）。"""
            if is_node(e) and e["k"] == "paren":
                return is_line_field(e["c"])
            return (is_node(e) and e["k"] == "index"
                    and e.get("key", {}).get("k") == "str"
                    and e["key"].get("v") in ("currentline", "linedefined"))

        def literal(e):
            if is_node(e) and e["k"] == "int":
                return e
            if is_node(e) and e["k"] == "paren":
                return literal(e["c"])
            return None

        for n in self.walk():
            if n["k"] != "bin" or n["op"] not in cmps or len(n["c"]) != 2:
                continue
            a, b = n["c"]
            # `find(...) == 3`：find 在比较里只贡献第一个返回值。
            if is_start(a):
                lit = literal(b)
                if lit is not None:
                    self.mark(lit, "find-compare")
            elif is_start(b):
                lit = literal(a)
                if lit is not None:
                    self.mark(lit, "find-compare")
            # 行号字面量（files.lua:571 的 `currentline == 2` → 方言 1）
            if is_line_field(a):
                lit = literal(b)
                if lit is not None and lit["v"] > 0:
                    self.mark(lit, "find-compare")
            elif is_line_field(b):
                lit = literal(a)
                if lit is not None and lit["v"] > 0:
                    self.mark(lit, "find-compare")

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
        if k == "index" and rule in ("string-pos", "string-pos-end",
                                     "utf8-pos"):
            # 位置上下文里的下标表达式 `t[k] - 1`：**只平移键，不平移取出来的值**
            # （mark() 里那段注释的完整理由）。以前只拦住了"直接是 t[k]"的形状，
            # 但 resolve_pos 会把 `t[k] - 1` 的锚点解析到里面的 `t[k]`，于是值被
            # 多减一次——pm.lua:117 的 `t[#t] - 1` 实测变成 `(t[#t] - 1) - 1`。
            return
        if k == "name":
            if self.keyid(n) is not None:
                return  # 键变量：值已平移
            if self.is_value_key(n):
                return  # pairs 的键：值本来就是方言键
            did = self.declid(n)
            if rule in ("string-pos", "string-pos-end"):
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
            self.edit(n, f"(({FRAG}) - 1)", "key-wrap")
            return
        if k == "un" and n["op"] == "-" and n.get("c", {}).get("k") == "int":
            # 负数字面量在 AST 里是 `un(-, int)`，不是 `int(-4)`；不特判就会落到
            # 最后那条"无条件包一层 −1"上（实测 `sub(s,-4)` → `sub(s,((-4) - 1))`）。
            # 字符串位置下负数**原样**（DIALECT §2 的 `p <= 0` 规则）。
            if rule in ("string-pos", "string-pos-end"):
                return
        if k == "un" and n["op"] == "#":
            self.edit(n, f"(({FRAG}) - 1)", "key-len")
            return
        numeric = (k == "bin" and n["op"] in
                   ("+", "-", "*", "/", "//", "%", "^", "&", "|", "~",
                    "<<", ">>")) or (k == "un" and n["op"] in ("-", "~"))
        if k in ("bin", "un"):
            self.compensate_inside(n)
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
        self.edit(n, f"(({FRAG}) - 1)", "key-wrap")

    def data_space(self, n):
        """键变量的**这一次出现**在数据空间里吗（⇒ 要补偿 +1）？
        穿过算术/括号往上走，看第一个有身份的父亲。"""
        cur, p = n, self.parent(n)
        while p is not None and p["k"] in ("bin", "un", "paren"):
            if p["k"] == "un" and p["op"] in ("#", "not"):
                # `#x` 的操作数是表/串，`not x` 的结果是布尔——都不是"把键
                # 当数值用"。但 `-x` / `~x` 是算术，值要继续往外流：以前把
                # 所有一元运算都当"不流出"，于是 `-1 << (i*8)` 里的键变量
                # 没被补偿（tpack.lua:97 的掩码算错，后两行跟着炸）。
                return False
            cur, p = p, self.parent(p)
        if p is None:
            return False
        if id(cur) in self.pos:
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

    def check_strings(self):
        pat = re.compile(r":\d+:")
        for n in self.walk():
            if n["k"] == "str" and isinstance(n.get("v"), str) \
                    and pat.search(n["v"]):
                self.flag("flag-line-in-string", n,
                          "串里有 `:行号:` 形状，多半是报错消息的期望值")

    # ---------- 主流程 ----------
    def run(self):
        self.collect_decls()
        self.funcs = self.func_decls()
        self.collect_aliases()
        self.shapes = {}
        self.collect_shapes()
        self.classify_bindings()
        self.collect_func_defs()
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
        self.emit()
        self.check_strings()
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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("-o", "--out")
    ap.add_argument("--report", action="store_true")
    ap.add_argument("--hits")
    a = ap.parse_args()
    t = Trans(a.src)
    out = t.run()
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
