#!/usr/bin/env python3
"""fficontract — 契约清单自洽 + 脚本调用点的离线校验（M7 追加项 ①②）。

**为什么必须有这一条**（git:PLAN.md §4 M7 ②，原文"这条不能省"）：
"契约破了编不过"是 C++ 脚本才有的性质。本仓的脚本是**动态派发**的——
`entity_value(7)` 里那个 7 要等跑到这一行才知道类型不对，而引擎里"跑到"
可能意味着三帧之后、存档读档之后、或者某个玩家按下某个键之后。没有这道
离线检查，FFI 的类型身份在脚本层就是装饰。

两个输入，**都来自被检对象本身**，没有手抄名单：
  * 清单：`build/ffi_host --dump-contract`（注册表现场生成，ADR-0008
    "注册表是契约的唯一真相源"——只有**能被机器读**才成立）
  * AST：`build/astdump`（**我们自己的解析器**）。用正则扫 `.lua` 找调用点
    会造出一台"看起来在查、其实看不见"的机器：`f (x)`、`f{1}`、`f"..."`、
    `a.f(x)`、`local f = ...` 遮蔽，每一条都是漏。

检查两件事：
  A **清单自洽**：arity == len(params)、标签不许是兜底的 "extern"、名字唯一、
    类型名不与函数名撞、may_fail ⇒ 有错误码类型。
  B **调用点**：实参个数、以及**字面量冒充外部类型**（`entity_value(7)`）。

**保守到"说不清就不报"**，因为一条会误报的校验器活不过第二次提交：
  * 名字被 local/参数/循环变量遮蔽 ⇒ 那不是这个 extern，跳过（负对照 N4 钉着）
  * 最后一个实参是调用或 `...` ⇒ 个数说不清，只在"就算展开成 0 个也超"时报
  * 实参是变量/表达式 ⇒ 它的类型要数据流分析才知道，跳过
它**看不见**的东西（明说）：把 extern 存进表或局部再间接调用、动态名字派发。
那些只能靠运行期检查——这一层是"把最容易犯的那几类挪到跑之前"，不是类型系统。
"""
import argparse
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
FFI_HOST = os.path.join(BUILD, "ffi_host")
ASTDUMP = os.path.join(BUILD, "astdump")
DEFAULT_SCRIPTS = [os.path.join(ROOT, "tests", "m7", "contract_sample.lua")]

PRIMS = {"int64", "double", "bool", "string"}
# astdump 会发出的节点类型。**列全**是为了"出现新节点就响"：解析器加了语法而
# 这里没跟上，调用点会被静默跳过——那正是本工具最坏的失效方式。
KNOWN = {
    "block", "local", "global", "localfunc", "funcstat", "func", "call",
    "numfor", "genfor", "assign", "exprstmt", "if", "while", "repeat", "do",
    "break", "return", "index", "paren", "bin", "un", "table", "name",
    "int", "flt", "str", "true", "false", "nil", "vararg",
}


# ------------------------------------------------------------------ 清单
def load_manifest(path):
    if path == "-":
        src = sys.stdin.read()
    elif path:
        src = open(path, encoding="utf-8").read()
    else:
        r = subprocess.run([FFI_HOST, "--dump-contract"], capture_output=True,
                           text=True)
        if r.returncode != 0:
            sys.exit(f"fficontract: {FFI_HOST} --dump-contract 失败 rc={r.returncode}\n"
                     f"{r.stderr[:400]}")
        src = r.stdout
    try:
        return json.loads(src)
    except json.JSONDecodeError as e:
        sys.exit(f"fficontract: 清单不是合法 JSON（{e}）：{src[:200]!r}")


def check_manifest(m):
    """A 组：清单自洽。返回问题列表。"""
    bad = []
    if m.get("contract") != 1:
        bad.append(f"清单版本不认识：{m.get('contract')!r}")
    types = m.get("types")
    fns = m.get("functions")
    if not isinstance(types, list) or not isinstance(fns, list):
        bad.append("types/functions 不是数组")
        return bad, set(), {}, {}
    tnames = set()
    for t in types:
        n = t.get("name", "")
        if not n:
            bad.append("有一个类型没有名字")
        elif n in tnames:
            bad.append(f"类型短名重复：{n}")
        elif n == "extern":
            # extern_type_name 的兜底值。它出现在清单里 = 注册表查找退化了，
            # 而报错消息也会一起变成 "entity expected"→"extern expected"。
            bad.append("类型标签是兜底的 'extern' ⇒ 注册表名字查找退化")
        if t.get("kind") not in ("scalar", "aggregate"):
            bad.append(f"类型 {n} 的 kind 不认识：{t.get('kind')!r}")
        tnames.add(n)
        for f in t.get("fields", []):
            if f.get("kind") == "extern" and f.get("type") not in tnames:
                bad.append(f"{n}.{f.get('name')} 的字段类型 {f.get('type')!r} 不在表里")
    seen = set()
    for f in fns:
        n = f.get("name", "")
        if not n:
            bad.append("有一个函数没有名字")
        elif n in seen:
            bad.append(f"函数名重复：{n}")
        seen.add(n)
        if n in tnames:
            # 同名会让"这个名字是类型还是函数"在脚本层含糊，而清单的两个消费方
            # （校验器、文档）会各猜一套
            bad.append(f"函数名与类型短名撞名：{n}")
        p = f.get("params", [])
        if f.get("arity") != len(p):
            bad.append(f"{n}: arity={f.get('arity')} 与 params={p} 不一致")
        for i, t in enumerate(p):
            if t not in PRIMS and t.rstrip("&") not in tnames:
                bad.append(f"{n} 第 {i} 个参数的类型标签认不出：{t!r}")
            if t == "extern":
                bad.append(f"{n} 第 {i} 个参数是兜底标签 'extern'")
        for t in f.get("returns", []):
            if t not in PRIMS and t.rstrip("&") not in tnames:
                bad.append(f"{n} 的返回类型标签认不出：{t!r}")
        if f.get("may_fail"):
            if not f.get("error"):
                bad.append(f"{n}: may_fail 但没有错误码类型")
            elif f["error"] not in tnames:
                bad.append(f"{n}: 错误码类型 {f['error']!r} 不在表里")
        elif f.get("error"):
            bad.append(f"{n}: 不 may_fail 却有错误码类型 {f['error']!r}")

    # ---- 成员函数：owner 必须是已注册类型，params 不含 self ----
    methods = m.get("methods", [])
    if not isinstance(methods, list):
        bad.append("methods 不是数组")
        methods = []
    mmap = {}
    for f in methods:
        owner = f.get("owner", "")
        n = f.get("name", "")
        if not owner:
            bad.append("有一个方法没有 owner")
        elif owner not in tnames:
            bad.append(f"方法 {owner}:{n} 的 owner 不在类型表里")
        if not n:
            bad.append(f"{owner}: 有一个方法没有名字")
        key = (owner, n)
        if key in mmap:
            bad.append(f"方法重复：{owner}:{n}")
        mmap[key] = f
        p = f.get("params", [])
        if f.get("arity") != len(p):
            bad.append(f"{owner}:{n}: arity={f.get('arity')} 与 params={p} 不一致")
        for i, t in enumerate(p):
            if t not in PRIMS and t.rstrip("&") not in tnames:
                bad.append(f"{owner}:{n} 第 {i} 个参数的类型标签认不出：{t!r}")
            if t == "extern":
                bad.append(f"{owner}:{n} 第 {i} 个参数是兜底标签 'extern'")
        for t in f.get("returns", []):
            if t not in PRIMS and t.rstrip("&") not in tnames:
                bad.append(f"{owner}:{n} 的返回类型标签认不出：{t!r}")
        if f.get("may_fail"):
            if not f.get("error"):
                bad.append(f"{owner}:{n}: may_fail 但没有错误码类型")
            elif f["error"] not in tnames:
                bad.append(f"{owner}:{n}: 错误码类型 {f['error']!r} 不在表里")
        elif f.get("error"):
            bad.append(f"{owner}:{n}: 不 may_fail 却有错误码类型 {f['error']!r}")
    return bad, tnames, {f["name"]: f for f in fns if f.get("name")}, mmap


# ------------------------------------------------------------------ 调用点
class Scope:
    """局部名栈：名字 → 已知外部类型（None = 不知道/被遮蔽）。

    遮蔽判据保守：只要任何一层出现过这个名字，就认为可能被遮蔽，跳过
    extern 调用点。类型推断只做**最保守的一步**——`local x = f()` 且 `f`
    恰好一个返回类型标签时，记下那个类型；其余一律 None。方法调用靠它
    判断接收者类型；判不出就退回"同名方法签名唯一才查"。
    """

    def __init__(self):
        self.stack = [{}]

    def push(self):
        self.stack.append({})

    def pop(self):
        self.stack.pop()

    def add(self, n, t=None):
        self.stack[-1][n] = t

    def shadowed(self, n):
        return any(n in s for s in self.stack)

    def type_of(self, n):
        for s in reversed(self.stack):
            if n in s:
                return s[n]
        return None


def lit_kind(node):
    """字面量能**确定**的形状；返回 None = 说不清，跳过不猜。"""
    k = node.get("k")
    if k in ("int", "flt", "str", "true", "false", "nil"):
        return k
    return None


def shape_violation(declared, arg):
    """字面量 `arg` 能不能是 `declared` 类型的值。说不清就返回 None。"""
    k = lit_kind(arg)
    if k is None:
        return None
    if k == "nil":
        return "nil 不是任何 extern 参数的合法值"
    if declared == "int64":
        if k == "int":
            return None
        if k == "flt":
            # 整值浮点**可以**当整数（与参考 `luaL_checkinteger` 同规，
            # ffi_host 的"非整值浮点不能冒充整数"那一格钉着它）
            return None if float(arg["v"]).is_integer() else \
                f"非整值浮点 {arg['v']} 不能冒充 int64"
        return f"int64 参数收到 {k} 字面量"
    if declared == "double":
        return None if k in ("int", "flt") else f"double 参数收到{k} 字面量"
    if declared == "bool":
        return None if k in ("true", "false") else f"bool 参数收到{k} 字面量"
    if declared == "string":
        return None if k == "str" else f"string 参数收到{k} 字面量"
    # 外部类型（标量 / 聚合体 / 借用）：**任何字面量都不是它的值**。
    # 这类值只能从宿主函数拿回来。这一条是本工具最值钱的检查：
    # `entity_value(7)` 看着像"传个整数进去"，运行期是 bad argument。
    return (f"{declared} 类型的值只能来自宿主函数，"
            f"传 {k} 字面量运行期必被拒")


def line_of(src, off):
    return src.count("\n", 0, max(off, 0)) + 1


def check_script(path, funcs, tnames, methods=None):
    """B 组：一个脚本的调用点。返回 (问题列表, 扫到的 extern 调用数)。"""
    methods = methods or {}
    src = open(path, encoding="utf-8").read()
    r = subprocess.run([ASTDUMP, path], capture_output=True, text=True)
    if r.returncode != 0:
        return [f"{path}: astdump 失败：{r.stderr.strip()[:200]}"], 0
    tree = json.loads(r.stdout)
    bad, seen_unknown, calls = [], set(), 0
    sc = Scope()

    def infer_type(expr):
        """最保守的类型推断：只认 `f()` / `o:m()` 恰好一个返回标签。"""
        if not isinstance(expr, dict) or expr.get("k") != "call":
            return None
        if expr.get("m") is None:
            fn = expr.get("fn") or {}
            if fn.get("k") != "name" or sc.shadowed(fn.get("v", "")):
                return None
            f = funcs.get(fn.get("v", ""))
            if f is not None and len(f.get("returns", [])) == 1:
                return f["returns"][0].rstrip("&")
            return None
        fn = expr.get("fn") or {}
        if fn.get("k") != "name":
            return None
        owner = sc.type_of(fn.get("v", ""))
        m = methods.get((owner, expr.get("m"))) if owner else None
        if m is not None and len(m.get("returns", [])) == 1:
            return m["returns"][0].rstrip("&")
        return None

    def check_call(label, f, args, node):
        """arity + 字面量形状。`label` 只用于报错文案。"""
        nonlocal calls
        calls += 1
        ln = line_of(src, node.get("s", 0))
        n = len(args)
        # 最后一个实参是调用或 `...` ⇒ 它会展开成不定个数，精确比较不成立
        expand = bool(args) and args[-1].get("k") in ("call", "vararg")
        if expand:
            if n - 1 > f["arity"]:
                bad.append(f"{path}:{ln}: {label} 声明 {f['arity']} 个参数，"
                           f"就算最后一个实参展开成 0 个也超（写了 {n} 项）")
            n = min(n, f["arity"]) if n > f["arity"] else n - 1
        elif n != f["arity"]:
            bad.append(f"{path}:{ln}: {label} 声明 {f['arity']} 个参数，"
                       f"调用给了 {n} 个")
            n = min(n, f["arity"])
        for i in range(n):
            v = shape_violation(f["params"][i], args[i])
            if v:
                bad.append(f"{path}:{ln}: {label} 第 {i} 个参数要 "
                           f"{f['params'][i]}：{v}")

    def emit(name, args, node):
        f = funcs.get(name)
        if f is None or sc.shadowed(name):
            return
        check_call(name, f, args, node)

    def emit_method(receiver, method, args, node):
        # 接收者类型能推出来就按 (owner, name) 精确查；推不出来时只在
        # **同名方法签名唯一**的情况下查 arity，否则保守跳过。
        owner = sc.type_of(receiver) if receiver else None
        if owner is not None:
            f = methods.get((owner, method))
            if f is None:
                bad.append(
                    f"{path}:{line_of(src, node.get('s', 0))}: "
                    f"类型 {owner} 没有方法 {method}")
                return
            check_call(f"{owner}:{method}", f, args, node)
            return
        cands = [f for (_o, n), f in methods.items() if n == method]
        sigs = {tuple(f.get("params", [])) for f in cands}
        if len(sigs) == 1:
            check_call(f"?:{method}", cands[0], args, node)

    def walk(n):
        # 有些子节点字段是**数组**（`bin.c` = [左,右]、`if.cl` = [[条件,块]…]、
        # `table.r` = [[键,值]…]）。在这里统一展开，省得每个 kind 各写一遍
        # ——写漏一个就是"那一片调用点静默看不见"。
        if isinstance(n, list):
            for x in n:
                walk(x)
            return
        if not isinstance(n, dict):
            return
        k = n.get("k")
        if k not in KNOWN:
            seen_unknown.add(k)
            return
        if k == "block":
            sc.push()
            for st in n.get("stats", []):
                walk(st)
            sc.pop()
        elif k == "local":
            # 初值在**外层**作用域求值（`local x = x` 取的是外面的 x）
            inits = n.get("i", [])
            for e in inits:
                walk(e)
            for idx, d in enumerate(n.get("d", [])):
                t = infer_type(inits[idx]) if idx < len(inits) else None
                sc.add(d[0], t)
        elif k == "global":
            pass                      # 声明"预声明全局"，不遮蔽任何东西
        elif k == "localfunc":
            sc.push()
            sc.add(n["v"], None)      # 自己的名字在体内可见（递归）
            walk(n["f"])
            sc.pop()
        elif k == "funcstat":
            sc.push()
            walk(n["f"])
            sc.pop()
        elif k == "func":
            b = n["body"]
            sc.push()
            for p in b.get("p", []):
                sc.add(p)
            if b.get("va") and b.get("vn"):
                sc.add(b["vn"])
            walk(b["b"])
            sc.pop()
        elif k == "numfor":
            for key in ("from", "limit", "step"):
                if n.get(key) is not None:
                    walk(n[key])
            sc.push()
            sc.add(n["v"])
            walk(n["b"])
            sc.pop()
        elif k == "genfor":
            for e in n.get("ex", []):
                walk(e)
            sc.push()
            for v in n.get("names", []):
                sc.add(v)
            walk(n["b"])
            sc.pop()
        elif k == "call":
            fn = n.get("fn") or {}
            if n.get("m") is None:
                if fn.get("k") == "name":
                    emit(fn["v"], n.get("a", []), n)
                else:
                    walk(fn)          # 间接调用：fn 是表达式
            else:
                # `o:m(...)`：接收者能推出类型时精确查，否则只在签名唯一时查
                if fn.get("k") == "name":
                    emit_method(fn.get("v", ""), n["m"], n.get("a", []), n)
                else:
                    walk(fn)          # 接收者是表达式，类型说不清
            for a in n.get("a", []):
                walk(a)
        elif k == "assign":
            for e in n.get("ex", []):
                walk(e)
            for t in n.get("t", []):
                walk(t)
                # 脚本把 extern 名字重新赋值 ⇒ 之后的调用点静态上不再是它
                if t.get("k") == "name" and t.get("v") in funcs:
                    bad.append(f"{path}:{line_of(src, t.get('s', 0))}: "
                               f"给 extern {t['v']} 赋值 ⇒ 之后的调用点无法静态判定")
        elif k == "if":
            for c in n.get("cl", []):
                walk(c)
            for e in n.get("eb", []):
                walk(e)
        elif k in ("while", "repeat"):
            walk(n["c"])
            walk(n["b"])
        elif k == "do":
            walk(n["b"])
        elif k == "return":
            for e in n.get("ex", []):
                walk(e)
        elif k == "exprstmt":
            walk(n["c"])
        elif k == "paren":
            walk(n["c"])
        elif k == "un":
            walk(n["c"])
        elif k == "bin":
            walk(n["c"])
        elif k == "index":
            walk(n["obj"])
        elif k == "table":
            for e in n.get("l", []):
                walk(e)
            for pr in n.get("r", []):
                if isinstance(pr, list):
                    for e in pr:
                        walk(e)
                else:
                    walk(pr)
        # 叶子（name/int/flt/str/true/false/nil/vararg/break）无需下钻

    walk(tree["ast"])
    if seen_unknown:
        bad.append(f"{path}: astdump 出现了本工具不认识的节点类型 "
                   f"{sorted(seen_unknown)} ⇒ 有调用点被跳过，校验器可能已经瞎了")
    return bad, calls


# ------------------------------------------------------------------ 负对照
def negctl():
    """五格。缺任何一格，上面那些"✓"都只是"今天没响"。"""
    m = load_manifest(None)
    bad, tnames, funcs, methods = check_manifest(m)
    if bad:
        print("负对照的前置不成立：真实清单本身不自洽")
        for x in bad:
            print("  " + x)
        return 1
    import tempfile

    def run(src, tag):
        p = os.path.join(tempfile.mkdtemp(prefix="ffic."), tag + ".lua")
        open(p, "w", encoding="utf-8").write(src)
        return check_script(p, funcs, tnames, methods)

    fails = []

    def expect(tag, want, got):
        ok = bool(got) == want
        print(f"  {'✓' if ok else '✗'} {tag}{'（应报）' if want else '（不应报）'}"
              + ("" if ok else f"：实际 {got}"))
        if not ok:
            fails.append(tag)

    # N1 正确调用 ⇒ 不报。缺这一格，"什么都查不出来"的校验器也是全绿
    expect("N1 正确调用", False,
           run("local e = make_entity(7) entity_value(e)\n", "n1")[0])
    # N2 字面量冒充外部类型 ⇒ 必须报（本工具最值钱的一条）
    expect("N2 entity_value(7)", True,
           run("entity_value(7)\n", "n2")[0])
    # N3 arity ⇒ 必须报
    expect("N3 add(1)", True, run("add(1)\n", "n3")[0])
    # N4 **遮蔽**：local 之后同样的错误调用必须**不**报。缺这一格，
    #    "把所有 name 都当全局"的朴素实现也能让 N2/N3 变绿，而它一上真脚本
    #    就全是误报——一条会误报的校验器活不过第二次提交。
    expect("N4 被 local 遮蔽", False,
           run("local entity_value = function () end\nentity_value(7)\n", "n4")[0])
    # N5 清单自洽必须能抓到"标签退化成 extern"。构造一份坏清单，
    #    证明 A 组不是只在真实清单上恰好全绿。
    broken = json.loads(json.dumps(m))
    broken["functions"][0]["params"] = ["extern"]
    broken["functions"][0]["arity"] = 1
    got, _, _, _ = check_manifest(broken)
    expect("N5 清单里退化的 extern 标签", True, got)
    # N6 arity 与 params 不一致 ⇒ A 组必须响（真实清单上它恒成立，
    #    所以不构造就没人知道这条判据在不在）
    broken2 = json.loads(json.dumps(m))
    broken2["functions"][0]["arity"] = 99
    got2, _, _, _ = check_manifest(broken2)
    expect("N6 arity 与 params 不一致", True, got2)
    # N7 "解析器加了节点类型而这里没跟上"必须**响**，不能静默少看调用点。
    #    做法：临时把 paren 从 KNOWN 里摘掉，跑一份含括号的脚本。
    #    这一格是整份校验器的**反失明**判据——它防的正是"工具悄悄不看了"。
    saved = KNOWN.copy()
    try:
        KNOWN.discard("paren")
        got3 = run("entity_value((7))\n", "n7")[0]
        expect("N7 出现不认识的节点类型要响", True,
               [x for x in got3 if "不认识的节点类型" in x])
    finally:
        KNOWN.clear()
        KNOWN.update(saved)
    # N8 真实语料上端到端：把样例脚本改坏一处，必须报。
    #    N2/N3 用的是合成脚本，这一格钉的是"**那份**脚本真的在被检查"
    #    ——35 个调用点如果其实一个都没匹配上，前面全绿也毫无意义。
    sample = DEFAULT_SCRIPTS[0]
    if os.path.exists(sample):
        src = open(sample, encoding="utf-8").read()
        n_ok = check_script(sample, funcs, tnames, methods)[1]
        broken_src = src.replace("entity_value(e)", "entity_value(7)", 1)
        got4 = run(broken_src, "n8")[0]
        ok4 = n_ok > 20 and any("entity_value" in x for x in got4)
        print(f"  {'✓' if ok4 else '✗'} N8 真实样例脚本确实在被检查"
              f"（命中 {n_ok} 个调用点，改坏一处 → 报 {len(got4)} 条）")
        if not ok4:
            fails.append("N8")
        # N9 清单必须**分得开借用与按值聚合体**（`Transform&` vs `Vec3`）。
        #    这一格是给那个尾随 `&` 的判据：没有它，`&` 就是"没人消费的装饰"，
        #    而按本仓的规矩没有判据的机制不留。清单的消费者看不见 C++ 类型，
        #    "这个返回值能不能存进表里活过本帧"是它唯一能问出来的事。
        borrows = [f["name"] for f in m["functions"]
                   for r in f.get("returns", []) if r.endswith("&")]
        byvals = [f["name"] for f in m["functions"]
                  for r in f.get("returns", [])
                  if r and not r.endswith("&") and r not in PRIMS]
        ok9 = bool(borrows) and bool(byvals)
        print(f"  {'✓' if ok9 else '✗'} N9 借用与按值在清单里可区分"
              f"（借用 {len(borrows)} 个 / 按值 {len(byvals)} 个）")
        if not ok9:
            fails.append("N9")
    # N11 正确方法调用 ⇒ 不报。缺这一格，方法检查可能把所有 `o:m()` 都报红。
    expect("N11 正确方法调用", False,
           run("local b = body_of(make_entity(0))\nb:hp_plus(0.5)\n", "n11")[0])
    # N12 方法 arity ⇒ 必须报（接收者类型能从 `body_of` 的返回标签推出来）。
    expect("N12 方法 arity", True,
           run("local b = body_of(make_entity(0))\nb:hp_plus()\n", "n12")[0])
    # N13 已知接收者类型上不存在的方法 ⇒ 必须报。这是"方法真的进清单了"
    #     的判据；清单里没有 methods 时这一格会因为 type_of 后查不到而报红。
    expect("N13 已知类型未知方法", True,
           run("local b = body_of(make_entity(0))\nb:nope()\n", "n13")[0])
    # N14 Owned 的 close 也在方法表里；正确 close 不许报。
    expect("N14 Owned close", False,
           run("local w = widget(1)\nw:close()\n", "n14")[0])
    # N15 方法契约自洽：arity 与 params 不一致必须响。
    if methods:
        broken3 = json.loads(json.dumps(m))
        broken3["methods"][0]["arity"] = 99
        got3m, _, _, _ = check_manifest(broken3)
        expect("N15 方法 arity 与 params 不一致", True, got3m)
    # N10 空清单必须**让工具判红**。`record_contract` 被摘掉之后的清单就是空的，
    #     而"清单 0 个函数"在旧写法下会一路走到"✓ 没有静态可判的错"。
    #     这一格跑**真的子进程**：判红这件事发生在 main 里，不走 subprocess
    #     就测不到（把逻辑抄进测试里 = 测的是抄的那份，不是产品那份）。
    with tempfile.TemporaryDirectory() as td:
        mp = os.path.join(td, "empty.json")
        open(mp, "w", encoding="utf-8").write(
            json.dumps({"contract": 1, "types": [], "functions": []}))
        r = subprocess.run([sys.executable, os.path.abspath(__file__),
                            "--manifest", mp, "--script", DEFAULT_SCRIPTS[0]],
                           capture_output=True, text=True)
        ok10 = r.returncode != 0 and "一个 extern 都没有" in r.stdout
        print(f"  {'✓' if ok10 else '✗'} N10 空清单判红"
              + ("" if ok10 else f"：rc={r.returncode} {r.stdout[:80]!r}"))
        if not ok10:
            fails.append("N10")

    if fails:
        print("fficontract 负对照失败：" + ", ".join(fails))
        return 1
    print(f"fficontract 负对照：15/15 判定正确（清单 {len(funcs)} 个函数 / "
          f"{len(methods)} 个方法）")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", help="清单 JSON 文件；- 读 stdin；默认现跑 ffi_host")
    ap.add_argument("--script", action="append", default=[],
                    help="要扫的脚本（可多次）；默认 tests/m7/contract_sample.lua")
    ap.add_argument("--negctl", action="store_true", help="本工具自己的负对照")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()
    if a.negctl:
        return negctl()
    m = load_manifest(a.manifest)
    bad, tnames, funcs, methods = check_manifest(m)
    scripts = a.script or DEFAULT_SCRIPTS
    calls = 0
    for s in scripts:
        b, n = check_script(s, funcs, tnames, methods)
        bad += b
        calls += n
    if not a.quiet:
        print(f"fficontract: 清单 {len(funcs)} 个 extern / {len(methods)} 个方法 / "
              f"{len(tnames)} 个外部类型；扫 {len(scripts)} 份脚本，"
              f"命中 {calls} 个调用点")
    # **两个"零"都是红，不是绿**。一条什么都没匹配的校验器和一条没写的校验器
    # 在输出上是一样的，而它还会给出"✓ 没有静态可判的错"这种更危险的话。
    # 清单为 0 = 注册表没被记（`record_contract` 被摘掉就是这个形状）；
    # 命中为 0 = 脚本里一个 extern 都没匹配上（清单改名、AST 换格式、
    # 语料被清空，三种失效都长这样）。
    if not funcs:
        print("  ✗ 清单里一个 extern 都没有 ⇒ 注册表没被记录，校验器在空转")
        return 1
    if not scripts:
        print("  ✗ 没有要扫的脚本 ⇒ 调用点校验一格都没跑")
        return 1
    if calls == 0:
        print("  ✗ 命中 0 个调用点 ⇒ 要么语料不含 extern 调用，要么匹配已经失效；"
              "两种都不该报绿")
        return 1
    if bad:
        for x in bad:
            print("  ✗ " + x)
        return 1
    if not a.quiet:
        print("  ✓ 清单自洽，调用点没有静态可判的错")
    return 0


if __name__ == "__main__":
    sys.exit(main())
