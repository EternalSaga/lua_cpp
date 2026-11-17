#!/usr/bin/env python3
"""negctl_instrument — 把 negctl 的变异点插桩成"运行期选一个生效"。

**为什么要有它**：negctl 原来每条变异都要"改源码 → 增量重建 → 跑探针 → 还原"。
实测单条边际 13.8s，其中约 100% 是编译（`lua.vm` 等接口单元改一行会扇出到
`vmdriver.cpp` 7.0s + `vm_test.cpp` 8.9s），183 条 ≈ 43 分钟。插桩后 183 次
编译收敛到 1 次构建 + 183 次"换环境变量跑探针"。

**核心安全要求：非变异路径必须逐字等价于原始代码。** 所以：

  * 站点**由本工具生成，不手写**。手写 183 处必然出现"else 支与原始代码不一致"，
    而那种漂移不会让任何编译或测试变红——它只是悄悄改了对照组。
  * 拿不准的形状**宁可跳过**（留在源码变异通道），不要硬插。跳过会打印原因，
    不是静默降级。
  * `--check` 档核"当前源码里的站点是否仍与 `MUTATIONS` 一致"。这是插桩档唯一
    的新漂移面：有人改了原始表达式而没重跑生成器 ⇒ 对照组悄悄变了。

模板（按安全性排序，`--survey` 看当前分布）：

  T1   NEW 是纯注释 + OLD 是 `if (COND) …`  ⇒  `if (!MUT(id) && COND) …`
  T1b  NEW 是纯注释 + OLD 是单条语句        ⇒  `if (!MUT(id)) STMT;`
  T3a  NEW 是纯注释 + OLD 是多行整段        ⇒  `if (!MUT(id)) { … }`
  T2/T3b/T4  换内容                          ⇒  `if (MUT(id)) { NEW } else { OLD }`
        **仅当两侧都不声明"站点之后还要用"的变量**，否则跳过。

用法：
    python3 tools/reftable/negctl_instrument.py --survey
    python3 tools/reftable/negctl_instrument.py --all
    python3 tools/reftable/negctl_instrument.py --only=load-k-barrier,cmp-int-fitsf
    python3 tools/reftable/negctl_instrument.py --check      # 漂移守卫
    python3 tools/reftable/negctl_instrument.py --revert     # 全部还原
"""
from __future__ import annotations

import argparse
import collections
import hashlib
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))

import negctl  # noqa: E402

GEN_HEADER = ROOT / "src" / "core" / "lua.negctl_gen.h"
MECH_HEADER = ROOT / "src" / "core" / "lua.negctl.h"
MARK = "NEGCTL-INSTR"          # 站点标记，--check/--revert 靠它认

# 注释行：允许缩进（实际补丁里的 NEW 是 `    // NEGCTL: …`，顶格写法的正则会把
# 50 个"纯删除"误判成"换内容"——survey 第一次跑就是这么翻车的）
COMMENT_ONLY = re.compile(r"^\s*(//.*)?$")
# 声明：`const double y = …` / `auto x = …` / `std::string s = …`
DECL = re.compile(
    r"^\s*(?:const\s+|constexpr\s+|static\s+)*"
    r"(?:[A-Za-z_]\w*::)*[A-Za-z_]\w*\s*[*&]*\s*"
    r"([A-Za-z_]\w*)\s*=(?!=)", re.M)
DECL_AUTO = re.compile(r"^\s*(?:const\s+|constexpr\s+)?auto\s+([A-Za-z_]\w*)\s*=",
                       re.M)
IF_HEAD = re.compile(r"^(\s*)if\s*\((.*)\)\s*(.*)$", re.S)


def strip_comments(s: str) -> str:
    return "\n".join(ln for ln in s.split("\n") if not COMMENT_ONLY.match(ln)) \
             .strip()


def is_pure_removal(new: str) -> bool:
    """NEW 只剩注释 ⇒ 这条变异是"把 OLD 那段拿掉"。"""
    return not strip_comments(new)


def declared_names(text: str) -> set[str]:
    names = set(DECL.findall(text)) | set(DECL_AUTO.findall(text))
    return {n for n in names if n not in {"return", "if", "for", "while"}}


def id_name(mut_name: str) -> str:
    """枚举名统一小写 + 下划线。

    为什么必须小写：变异名里有大写（`get-mode-B-accepted`），而各处扫描站点/
    读 id 表的正则都写成 `k_[a-z0-9_]+`。大写会让那条站点扫不出来 ⇒ id 表缺项
    ⇒ **常规构建编得过**（`MUT(id)` 折叠成 `false`，不引用枚举），插桩构建才炸。
    实测就是这个原因让 `--verify` 全绿而插桩构建编不过。
    """
    return "k_" + re.sub(r"[^a-z0-9]", "_", mut_name.lower())


def assert_ids_consistent() -> None:
    """源码里的每个 `MUT(k_…)` 都必须在 id 表里，且反向也成立。

    这是**不花钱的那道门**：上面那个大写 bug，靠编译要等到插桩构建才发现；
    而它其实是纯文本就能核的不变式。放在 `--all` 收尾与 `--check` 两处。
    """
    used = set()
    for rel in sorted({r for _, r, _, _ in sites()}):
        p = ROOT / rel
        if not p.exists():
            continue
        used |= set(re.findall(r"MUT\((k_\w+)\)", p.read_text(encoding="utf-8")))
    if not GEN_HEADER.exists():
        if used:
            raise SystemExit(f"id 表不存在，但源码里有 {len(used)} 处 MUT() 站点")
        return
    txt = GEN_HEADER.read_text(encoding="utf-8")
    declared = set(re.findall(r"^\s+(k_\w+) = \d+,", txt, re.M))
    # **往返自检**：表里的名字串必须是 MUTATIONS 里的真名。
    # 少这条就会漏掉实测踩过的那个 bug：`id_name()` 把大写折成小写后，
    # 反推出来的名字与真名不符 ⇒ 表里存的是小写名 ⇒ `LUACPP_MUT=<真名>`
    # 匹配不上，运行期选不到变异。
    real = {m["name"] for m in negctl.MUTATIONS}
    hdr_names = set(re.findall(r'\{\s*"([^"]+)"\s*,\s*k_\w+\s*\}', txt))
    bogus = sorted(hdr_names - real)
    if bogus:
        raise SystemExit(
            f"id 表里有 {len(bogus)} 个名字不是 MUTATIONS 的真名：{bogus[:6]}\n"
            "⇒ 运行期按真名传 LUACPP_MUT 会匹配不上（选不到变异）。"
            "检查 emit_header 的入参是不是从枚举名反推的。")
    missing = sorted(used - declared)
    extra = sorted(declared - used)
    if missing or extra:
        raise SystemExit(
            f"id 表与站点不一致：\n  站点用了但表里没有：{missing}\n"
            f"  表里有但没人用：{extra}\n"
            "⇒ 常规构建照样编得过（MUT 折叠成 false），只有插桩构建会炸。"
            "重跑 negctl_instrument.py")


def enclosing_tail(src: str, end: int) -> str:
    """站点之后、**直到所在块结束**的文本。

    为什么不是"往后扫固定 4000 字符"：那会让 `f`、`i`、`kind` 这类短名在任何
    后续无关代码里撞上，把大量本可插桩的站点误判成"作用域外泄"（实测第一版就
    因此一个都没插进去）。按花括号定界只看到本层块结束，才是"这个声明出了作用域
    会不会有人还在用"的正确射程。
    """
    depth = 0
    i = end
    n = len(src)
    while i < n:
        c = src[i]
        if c == "{":
            depth += 1
        elif c == "}":
            if depth == 0:
                return src[end:i]      # 已经出了所在块
            depth -= 1
        i += 1
    return src[end:]


def used_after(src: str, at: int, end: int, names: set[str]) -> set[str]:
    """站点之后（限所在块内）还引用哪些名字。

    宁可误报成"要跳过"，也不能漏报——漏报的后果是**编译失败**（还好），
    或者更糟：变量被遮蔽后语义变了而编译通过（那才是灾难）。
    """
    if not names:
        return set()
    tail = enclosing_tail(src, end)
    return {n for n in names if re.search(r"\b" + re.escape(n) + r"\b", tail)}


def indent_of(text: str) -> str:
    m = re.match(r"[ \t]*", text.split("\n", 1)[0])
    return m.group(0) if m else ""


IF_LINE = re.compile(r"^(\s*)if\s*\((.*)\)\s*(\{?)\s*$", re.S)


PAIRS = {")": "(", "]": "[", "}": "{"}
OPENERS = set("([{")
CLOSERS = set(")]}")


def strip_literals(text: str) -> str:
    """剥掉行注释与字符串/字符字面量，避免把 `"(x"` 里的括号算进配平。

    判错方向是**安全**的：误剥会让锚点看起来更不自包含 ⇒ 跳过，不会错插。
    """
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if c in "\"'":
            q, i = c, i + 1
            while i < n and text[i] != q:
                i += 2 if text[i] == "\\" else 1
            i += 1
            out.append("S")
            continue
        out.append(c)
        i += 1
    return "".join(out)


def code_only(text: str) -> str:
    """剥掉每行的**行尾注释**，只留代码，用于形状判定。

    为什么不能只用 `strip_comments`：它只丢整行注释。实测 `hook-yieldable` 的
    锚点是 `VM::NoYieldGuard nog{vm};  // 见上面…` —— 带着行尾注释，于是
    `endswith(";")` 为假、绕过了 T1b 的 RAII 防线，掉进当时还没有声明检查的
    T3a，守卫被包进 `{}` 后在块尾析构，`vm_tests` V133f 当场挂。
    **判形状用剥过的文本，发文本用原文**（注释得留着）。
    """
    out = []
    for ln in text.split("\n"):
        i, n, in_str = 0, len(ln), None
        while i < n:
            c = ln[i]
            if in_str:
                if c == "\\":
                    i += 2
                    continue
                if c == in_str:
                    in_str = None
            elif c in "\"'":
                in_str = c
            elif c == "/" and i + 1 < n and ln[i + 1] == "/":
                ln = ln[:i]
                break
            i += 1
        out.append(ln.rstrip())
    return "\n".join(out).strip()


def self_contained(text: str) -> bool:
    """锚点是否**自包含**：`()`/`[]`/`{}` 的运行深度都永不跌破 0，且都收尾归 0。

    两个实测翻车点，说明"只看花括号"和"只看净配平"都不够：
      * `} else if (o->tt == …) {` —— 花括号净增 0，但开头闭合了外层块
        （`k_weak_checkinvariant_no_string`，编译器在 1015 行报 expected expression）
      * `vm.gc_.t_set_existing(…, v))\\n    return;` —— 花括号全程 0，但**圆括号**
        是破的：它开头在外层 `if (` 的条件里，结尾那个 `)` 替外层收口
        （`k_table_seti_raw_only`）
    自包含才是"这段可以整体搬进一个块里"的正确判据。
    """
    t = strip_literals(text)
    depth = {"(": 0, "[": 0, "{": 0}
    for ch in t:
        if ch in OPENERS:
            depth[ch] += 1
        elif ch in CLOSERS:
            depth[PAIRS[ch]] -= 1
            if depth[PAIRS[ch]] < 0:
                return False
    return all(v == 0 for v in depth.values())




def balanced(text: str) -> bool:
    """整个文件的净花括号（落盘 backstop 用，判"改动前后是否一致"）。"""
    return text.count("{") - text.count("}")


# `} else if (COND) {` / `else if (COND)` / `if (COND) {` —— 只换条件是安全的，
# 因为不搬动任何花括号。放宽到这里能救回"多行块片段"里的一大片。
IF_ANY = re.compile(
    r"^(?P<ind>[ \t]*)(?P<pre>\}?\s*(?:else\s+)?)if\s*\((?P<cond>.*)\)"
    r"(?P<post>\s*\{?)\s*(?P<cmt>//[^\n]*)?$", re.S)


def if_header(text: str):
    """解析"if 头"片段，返回 (缩进, 前缀, 条件, 后缀, 尾注释) 或 None。"""
    m = IF_ANY.match(text.strip("\n"))
    if not m:
        return None
    cond = m.group("cond").strip()
    # 跨行条件**要支持**：`if (const Value* old = getgeneric(...);\n old != nullptr
    # && !is_empty(old)) {` 是 C++17 的 init-statement 写法，两侧只差条件里的
    # 一个子表达式，正是 T1c（只换条件、不搬花括号）的标准形状。
    return (m.group("ind"), m.group("pre"), cond,
            m.group("post"), m.group("cmt") or "")




def is_declaration(stmt: str) -> bool:
    """`Emergency_roots guard{*this};` / `NoYieldGuard g{vm};` 这类**声明**。

    T1b 把声明包进 `if (!MUT(id)) Decl;` 会把它的作用域缩到这一条语句 ⇒
    **RAII 守卫立刻析构**。它编译得过、测试也可能过，但"锚住直到函数结束"这个
    机制已经被悄悄改掉——这是静默错插，比编译失败严重（AGENTS §1.3）。
    实测抓到两处：`k_emergency_topraise`、`k_gc_noyield_guard`。
    """
    s = stmt.strip()
    if not s.endswith(";"):
        return False
    head = s[:-1]
    return bool(re.match(r"^(?:const\s+|constexpr\s+|auto\s+|static\s+)*"
                         r"(?:[A-Za-z_]\w*::)*[A-Za-z_]\w*\s+"
                         r"[A-Za-z_]\w*\s*[{(=]", head))


def continues_into_else(src: str, end: int) -> bool:
    """锚点之后（跳过空白与注释）是否紧跟 `else`。

    实测踩坑（`k_hook_count_never_resets`）：原代码是
        if (counthook) th.hookcount = th.basehookcount;

        else if ((mask & kMaskLine) == 0) return k;
    锚点自身括号全配平，但它**在语法上延续到后面那个 `else`**。包成
    `if (MUT) {…} else {…}` 会关掉这条 if-chain，后面的 `else if` 失去配对
    ⇒ `expected expression`。
    """
    i = end
    n = len(src)
    while i < n:
        if src[i].isspace():
            i += 1
        elif src[i:i + 2] == "//":
            while i < n and src[i] != "\n":
                i += 1
        elif src[i:i + 2] == "/*":
            j = src.find("*/", i)
            if j < 0:
                return False
            i = j + 2
        else:
            break
    return re.match(r"else(?![A-Za-z0-9_])", src[i:]) is not None
    # 上一版写的是 `src[i:i + 6] == "else"`——拿 **6 个字符**的切片去比**4 个字符**
    # 的串，**永远为假**。也就是说这条防线从写下起就没生效过，`hook-count-never-resets`
    # 一直是靠 `--verify` 的编译器兜住的（那正是我把它设成最终裁判的理由：正则挂了
    # 三天没人发现，编译器一次就报 `expected expression`）。
    # 用正则而不是切片：还要排掉 `elsewhere` 这类同前缀标识符。


def has_top_level_comma(text: str) -> bool:
    """有没有**不在任何括号里**的逗号。

    `return a, b;` 是返回两个值；写成 `(a, b)` 就成了逗号表达式（只返回 b）。
    这类错编译得过——实测正是靠"能编过但行为变了"这条缝隙溜过去的。
    """
    t = strip_literals(text)
    depth = 0
    for ch in t:
        if ch in OPENERS:
            depth += 1
        elif ch in CLOSERS:
            depth -= 1
        elif ch == "," and depth == 0:
            return True
    return False


def split_decl_or_return(code: str):
    """把单条语句拆成 (要逐字保留的前缀, 表达式)，只认两种形状。

    为什么需要它：有一类变异**只换一个初始化式或返回值**，例如
    `constexpr size_t kFree = A;` → `= B;`。这种包 if/else 会开新作用域，
    于是被判"作用域外泄"丢掉——可它压根不需要新作用域：三元就能换，且
    **非变异路径逐字保留原表达式**。实测这类住在最贵的两个文件里
    （`lua.err` 22.5s、`lua.gc` 17.7s），每条省 20 秒上下。
    """
    s = code.strip()
    if not s.endswith(";"):
        return None
    body = s[:-1].rstrip()
    def _expr(x: str):
        """筛掉"看着像表达式、其实不是"的东西。三条都是实测踩过的。

        三元两臂要求**各自是一个表达式**，而下面三种都不是：
          * `a; b`        两条语句（`argerr-from-codesite`）
          * `{x, y, z}`   花括号初始化列表（`cap-position-plus1`：`return {true, …};`
                          ⇒ 生成 `({…})`，那是 GNU 语句表达式，报
                          "no viable conversion from returned value of type 'int'"）
          * `a, b`        多返回值，塞进 `(a, b)` 就变成逗号表达式，**语义变了**
                          （编译得过，所以只有值比对/单测能抓）
        """
        e = x.strip()
        if ";" in e or e.startswith("{") or has_top_level_comma(e):
            return None
        return e

    m = re.match(r"^return[ \t]+(.*)$", body, re.S)
    if m:
        e = _expr(m.group(1))
        return ("return ", e) if e is not None else None
    m = re.match(r"^((?:static\s+|constexpr\s+|const\s+|inline\s+)*"
                 r"[A-Za-z_][\w:,<> \t\*&]*?[ \t]+[A-Za-z_]\w*)"
                 r"[ \t]*=[ \t]*(.*)$", body, re.S)
    if m and "\n" not in m.group(1):
        e = _expr(m.group(2))
        if e is None:
            return None
        return m.group(1).strip() + " = ", e
    return None


def _build_core(mut_id: str, old: str, new: str, src: str, at: int,
                end: int):
    """对**已最小化的锚点**选模板。返回 (替换文本, 模板名) 或 (None, 跳过原因)。"""
    o_clean = strip_comments(old)
    n_clean = strip_comments(new)
    # 形状判定用**剥掉行尾注释**的文本；发文本仍用原文（注释得留着）
    o_code = code_only(old)
    n_code = code_only(new)
    ind = indent_of(old)

    if is_pure_removal(new):
        m = IF_HEAD.match(o_code)
        if m and "\n" not in m.group(2):
            cond, rest = m.group(2).strip(), m.group(3)
            return (f"{ind}if (!MUT({mut_id}) && {cond}) {rest}".rstrip() + "\n",
                    "T1")
        if o_code.endswith(";") and "\n" not in o_code:
            if is_declaration(o_code):
                return None, "T1b 会截断 RAII 守卫的生命周期（声明语句）"
            body = o_clean.strip()
            return (f"{ind}if (!MUT({mut_id})) {body}".rstrip() + "\n", "T1b")
        if not self_contained(o_code):
            # 片段（如 `} else if (cond) {`）不能整体搬，但**只换条件**是安全的
            ho = if_header(o_code)
            if ho:
                _i, pre, oc, post, _c = ho
                return (f"{ind}// {MARK} {mut_id}\n"
                        f"{ind}{pre}if (MUT({mut_id}) ? (false) : (({oc}))){post}"
                        .rstrip() + "\n", "T1d")
            return None, "T3a 锚点不自包含（会闭合外层块）"
        if is_declaration(o_code):
            return None, "T3a 会截断 RAII 守卫的生命周期（声明语句）"
        if declared_names(o_code) and not starts_with_block(o_code):
            # 声明在**区域顶层** ⇒ 包进 `{}` 会把它的作用域缩到块尾（RAII 的析构
            # 就是一次"使用"，`used_after` 看不见它）。但区域若以块构造开头，
            # 声明早就关在自己那个块里了，外面再包一层不改变生命周期。
            return None, "T3a 区域顶层含声明，包进 {} 可能缩短其生命周期"
        if used_after(src, at, end, declared_names(o_code)):
            return None, "T3a 声明在站点之后仍被引用"
        body = "\n".join(f"  {ln}" if ln.strip() else ln
                         for ln in o_clean.split("\n"))
        return (f"{ind}if (!MUT({mut_id})) {{\n{body}\n{ind}}}\n", "T3a")

    # ── T5：两侧都是同一形状的 `HEAD = EXPR;` / `return EXPR;` ⇒ 只换表达式 ──
    # 不开新作用域，声明/返回的位置一字不动；两臂类型不合由编译器拒绝
    # （`--verify` 的插桩构建是这条模板的最终裁判）。
    so, sn = split_decl_or_return(o_code), split_decl_or_return(n_code)
    if so and sn and re.search(r"\b(constexpr|constinit)\b", o_code):
        # **运行期开关驱动不了 constexpr**：`MUT(id)` 在插桩构建里是一次函数调用，
        # 而 `constexpr` 要求常量表达式 ⇒ 插桩构建直接编不过（实测
        # `constexpr variable 'kFree' must be initialized by a constant expression`）。
        # 这不是模板写错了，是机制层面的限制：要让 `constexpr` 参与运行期选择，
        # 就得把它降级成 `const`，那会动被测代码的约束（可能被别处的 constexpr 用着）。
        # 与 RAII 同类 ⇒ 登记为不可表达，留在源码变异档。
        return None, ("constexpr/constinit 声明：运行期开关不是常量表达式，"
                      "结构上无法插桩")
    if so and sn and re.sub(r"\s+", " ", so[0]) == re.sub(r"\s+", " ", sn[0]):
        head, oe, ne = so[0], so[1], sn[1]
        return (f"{ind}// {MARK} {mut_id}\n"
                f"{ind}{head}MUT({mut_id}) ? ({ne}) : ({oe});\n", "T5")

    # ── T1c：两侧都是 if 头（含 `} else if (…) {`）⇒ **只换条件**，不搬花括号 ──
    ho, hn = if_header(o_code), if_header(n_code)
    if ho and hn and ho[1] == hn[1] and ho[3] == hn[3]:
        _i, pre, oc, post, _c = ho
        _i2, _p, nc, _q, _d = hn
        # **init-statement 条件**（`if (init; cond)`）只能换 `;` 之后那半段：
        # 三元臂里不能有声明。实测 `tset-deleted-hash-is-present` 就是被这条
        # 生成出 `if (MUT ? (const Value* old = …; …) : (…))` 而编不过的。
        if ";" in oc or ";" in nc:
            oi, _, orest = oc.partition(";")
            ni, _, nrest = nc.partition(";")
            if not _ or not ni or oi.strip() != ni.strip():
                return None, "条件含 `;` 但 init 部分两侧不同，无法只换后半段"
            return (f"{ind}// {MARK} {mut_id}\n"
                    f"{ind}{pre}if ({oi.strip()}; "
                    f"MUT({mut_id}) ? ({nrest.strip()}) : ({orest.strip()})){post}"
                    .rstrip() + "\n", "T1c-init")
        return (f"{ind}// {MARK} {mut_id}\n"
                f"{ind}{pre}if (MUT({mut_id}) ? ({nc}) : ({oc})){post}".rstrip()
                + "\n", "T1c")

    # ── 通用防线：任何要整体搬进 `{}` 的模板，两侧都必须自包含 ──
    if not self_contained(o_code) or not self_contained(n_code):
        return None, "锚点不自包含（会闭合外层块），换内容模板做不了"
    if continues_into_else(src, end):
        return None, "锚点后面紧跟 else（悬挂 else），包成 if/else 会拆掉 if-chain"

    # 换内容：包 if/else 会开新作用域 ⇒ 先确认没有"站点之后还要用"的声明
    decls = declared_names(o_code) | declared_names(n_code)
    leaked = used_after(src, at, end, decls)
    if leaked:
        return None, f"作用域外泄：{sorted(leaked)} 在站点之后仍被引用"
    # **逐侧判**：只有"含声明的**那一侧**"会因包进 `{}` 而缩短生命周期，
    # 另一侧没有声明，包它无害。上一版要求两侧都像块构造才放行，于是
    # `hook-cret-results-not-relocated`（OLD 是完整 if/else 含 `dst`，NEW 是
    # 一条赋值）被无谓地拦掉。
    leaky = ((declared_names(o_code) and not starts_with_block(o_code))
             or (declared_names(n_code) and not starts_with_block(n_code)))
    if leaky:
        # "之后没人用"也不代表安全——析构本身就是使用（RAII）。
        return None, f"区域顶层含声明 {sorted(decls)}，包进 {{}} 可能缩短生命周期"
    if is_declaration(o_code) or is_declaration(n_code):
        return None, "一侧是声明语句，包进 {} 会改变其作用域/生命周期"
    if not o_clean or not n_clean:
        return None, "一侧剥掉注释后为空"

    def block(text: str) -> str:
        lines = text.split("\n")
        if len(lines) == 1:
            return f"  {lines[0].strip()}"
        return "\n".join(f"  {ln}" if ln.strip() else ln for ln in lines)

    out = (f"{ind}// {MARK} {mut_id}\n"
           f"{ind}if (MUT({mut_id})) {{\n{block(n_clean)}\n{ind}}} else {{\n"
           f"{block(o_clean)}\n{ind}}}\n")
    return out, "T2/T3b"


MODULE_DECL = re.compile(r"^(?:export\s+)?module\s+[\w.]+\s*;", re.M)


def include_line(rel: str) -> str:
    """按包含者目录算相对路径。

    本项目**没有** `target_include_directories`，引号 include 按包含者目录解析
    （`src/proto/lua.proto.cppm` 的 `#include "opcodes_gen.inc"` 就是先例）。
    实测写死 `"core/lua.negctl.h"` 从 `src/load/` 编不过 ⇒ 层级必须自己算。
    """
    ups = len(Path(rel).parts) - 2       # src/lib/x.cppm → 1 层
    return '#include "' + "../" * max(ups, 0) + 'core/lua.negctl.h"'


def ensure_include(src: str, rel: str) -> tuple[str, bool]:
    """把 include 放进 GMF（`module;` 段）——宏不跨模块边界，只能在这儿 include。

    位置取"第一条 `module xxx;` 声明之前"，那正是 GMF 末尾。

    **非模块 TU（`src/main.cpp` 这类普通 .cpp）没有 `module;` 可挂**（2026-11-17
    实测）：旧实现在这里直接返回 False，于是 main.cpp 的插桩站点引用了 `MUT`
    却没人定义 —— 编译器报的是 `use of undeclared identifier 'k_…'`，看起来像
    "形状超出模板能力"，实际是 include 没加上。这类 TU 把 include 放进
    `#include` 组的末尾（必须在第一条 `import` 之前：宏要在全局作用域可见）。
    """
    if "lua.negctl.h" in src:
        return src, False
    m = MODULE_DECL.search(src)
    if m:
        at = m.start()
        return src[:at] + include_line(rel) + "\n\n" + src[at:], True
    incs = list(re.finditer(r"^#include[^\n]*\n", src, re.MULTILINE))
    if not incs:
        return src, False
    at = incs[-1].end()
    return src[:at] + include_line(rel) + "\n" + src[at:], True


BUILD_DIR = ROOT / "build"

# 编译器崩溃的**输出标记**（ninja 自己的退出码是 1，不是信号码）。
CLANG_CRASH = re.compile(
    r"clang frontend command failed with exit code (?:134|139)"
    r"|PLEASE ATTACH THE FOLLOWING FILES TO THE BUG REPORT")


def obj_target(rel: str) -> str:
    """`src/vm/lua.vm.cppm` → 它在**所属目标**里的 ninja 对象目标。

    **不能把 `lua_core` 写死**（2026-11-17 实测）：`src/main.cpp` 由 `luacpp`
    可执行目标编译，查 `CMakeFiles/lua_core.dir/src/main.cpp.o` 得到
    `ninja: error: unknown target` ⟹ 每个子集都"编不过" ⟹ 该文件的 5 条变异被
    编译器裁决全判死，插桩档静默少覆盖 5 条（源码档兜住了，所以汇总仍是绿的
    ——正是"看起来覆盖了、其实没有"的那种半吊子）。
    ⇒ 谁是对象目标让构建系统自己说：从 `ninja -t targets all` 现量。
    """
    tgt = _object_targets().get(rel)
    if tgt is None:
        print(f"negctl_instrument：{rel} 没有对象目标（先 configure/构建？）",
              file=sys.stderr)
        raise SystemExit(2)
    return tgt


_OBJ_TARGETS: dict[str, str] | None = None


def _object_targets() -> dict[str, str]:
    """现量「源文件 → 对象目标」表（`CMakeFiles/<target>.dir/<src>.o`）。"""
    global _OBJ_TARGETS
    if _OBJ_TARGETS is None:
        r = subprocess.run(["ninja", "-C", str(BUILD_DIR), "-t", "targets", "all"],
                           capture_output=True, text=True, timeout=120)
        table: dict[str, str] = {}
        for line in (r.stdout or "").splitlines():
            tgt = line.split(":", 1)[0].strip()
            if not (tgt.startswith("CMakeFiles/") and tgt.endswith(".o")):
                continue
            if ".dir/" not in tgt:
                continue
            src = tgt.split(".dir/", 1)[1][:-len(".o")]
            table[src] = tgt
        _OBJ_TARGETS = table
    return _OBJ_TARGETS


def missing_object_targets() -> list[str]:
    """每个有变异站点的源文件都必须能解析出对象目标。

    缺这一格，`compile_ok()` 的失败会被读成"编译器拒绝了这个形状"，而真相是
    "根本没问对目标"——两者在输出上都只显示"编不过"。
    """
    return [rel for rel in sorted({r for _, r, _, _ in sites()})
            if rel not in _object_targets()]


def compile_ok(rel: str, timeout: int = 600) -> bool:
    """编译一个文件的插桩版本（**区分"编译器拒绝"与"编译器崩了"**）。

    2026-11-17 实测：合验阶段 `src/main.cpp` 在 `loadModule` 里 SIGSEGV
    （`clang frontend command failed with exit code 139`），而同一份树手工重跑
    就过 —— 这是 AGENTS §测试纪律登记过的两类现场（clang 抖动 / 半写 BMI）。
    旧实现把 `rc != 0` 一律读成"编译器拒绝"，于是 main.cpp 的 5 条变异又在
    合验这一步被误杀，插桩档静默少 5 条。

    ⇒ 崩溃（134/139）先原样重试；仍崩就重建一次 `lua_core` 的 BMI 再试；
    只有拿到**真正的编译诊断**（其它非零码）才判"拒绝"。
    """
    obj = obj_target(rel)
    crashed = False
    for attempt in range(3):
        try:
            r = subprocess.run(["ninja", "-C", str(BUILD_DIR), obj],
                               capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            return False
        if r.returncode == 0:
            if crashed:
                print(f"  · {rel}: 编译器崩溃后重试通过（第 {attempt + 1} 次）")
            return True
        # **判据是输出里的 clang 崩溃标记，不是 rc**：ninja 在编译命令被
        # SIGSEGV 时自己返回 1（实测），拿 rc==139 永远匹配不到。
        out = (r.stdout or "") + (r.stderr or "")
        if not CLANG_CRASH.search(out):
            return False
        crashed = True
        what = "原样重试" if attempt == 0 else "重建 lua_core BMI 后重试"
        print(f"  · {rel}: 编译器崩溃（clang 139/134）⇒ {what}")
        if attempt == 1:
            subprocess.run(["ninja", "-C", str(BUILD_DIR), "lua_core"],
                           capture_output=True, text=True, timeout=1800)
    return False


UNIT_TESTS = ("gc_tests", "str_tests", "num_tests", "lex_tests",
              "parse_tests", "dump_tests", "code_tests", "vm_tests")


def behavior_ok() -> bool:
    """编译通过**不等于**语义等价——必须跑判据。

    现场：117 处站点全部通过 `--verify` 的编译检查，`vm_tests` 却静默挂掉
    V133f（RAII 守卫被包进 `{}` 后提前析构）。只看编译器的话，这个错会一路
    带到 A/B 门甚至带进提交。八网合计 0.24s，没有理由不跑。
    """
    import subprocess
    r = subprocess.run(["ninja", "-C", str(BUILD_DIR), *UNIT_TESTS],
                       capture_output=True, text=True, timeout=1800)
    if r.returncode != 0:
        return False
    for t in UNIT_TESTS:
        p = subprocess.run([str(BUILD_DIR / t)], capture_output=True,
                           text=True, timeout=600)
        if p.returncode != 0:
            return False
    return True


def bisect_bad(names: list[str]) -> list[str]:
    """二分找出"单独插会让八网变红"的站点。返回**坏**的名字列表。"""
    import subprocess
    origs = {}
    for rel in sorted({r for _, r, _, _ in sites()}):
        p = ROOT / rel
        if p.exists():
            origs[rel] = subprocess.run(["git", "show", f"HEAD:{rel}"],
                                        capture_output=True,
                                        text=True).stdout

    def apply_only(ns):
        for rel, text in origs.items():
            p = ROOT / rel
            if p.exists() and p.read_text(encoding="utf-8") != text:
                p.write_text(text, encoding="utf-8")
        if ns:
            instrument(set(ns), dry=False)
        emit_header([(n, id_name(n)) for n in sorted(ns)])

    def bad_one(pool):
        """pool 整体坏 ⇒ 二分定位其中一条坏的。"""
        while len(pool) > 1:
            mid = len(pool) // 2
            for half in (pool[:mid], pool[mid:]):
                apply_only(half)
                if not behavior_ok():
                    pool = half
                    break
            else:
                return None          # 两半各自都好 ⇒ 是相互作用
        return pool[0]

    bad = []
    pool = list(names)
    while pool:
        apply_only(pool)
        if behavior_ok():
            break
        b = bad_one(pool)
        if b is None:
            print("    · 这一批是**站点间相互作用**，二分定位不到单条")
            return None
        print(f"    · 行为判据抓到坏站点：{b}")
        bad.append(b)
        pool = [x for x in pool if x != b]
    return bad


INSTR_BUILD = "/tmp/opencode/bneg"


def compile_instrumented() -> tuple[bool, str]:
    """编**插桩构建**——`--verify` 原来只编常规构建，那是漏验的那一半。

    为什么非编不可（实测踩到）：常规构建里 `MUT(id)` 折叠成 `(false)`，**根本
    不引用枚举**，所以"id 表少一项"在它眼里完全正常；八网也全绿。只有插桩构建
    会把它编成 `::lua::negctl::on(::lua::negctl::k_xxx)`，于是
    `no member named 'k_get_mode_B_accepted'` 只在插桩构建里炸。
    同理，任何"只在 MUT 为真时才不合法"的形状（比如三元两臂类型不同）也只有
    这个构建能发现。
    """
    cfg = ["cmake", "-S", str(ROOT), "-B", INSTR_BUILD, "-G", "Ninja",
           "-DCMAKE_CXX_COMPILER=clang++",
           "-DCMAKE_BUILD_TYPE=RelWithDebInfo", "-DLUACPP_SANITIZERS=ON",
           "-DCMAKE_CXX_FLAGS=-DLUACPP_NEGCTL"]
    r = subprocess.run(cfg, capture_output=True, text=True)
    if r.returncode != 0:
        return False, "cmake 配置失败"
    r = subprocess.run(["ninja", "-C", INSTR_BUILD], capture_output=True,
                       text=True, timeout=3600)
    if r.returncode != 0:
        errs = [l for l in (r.stdout or "").split("\n") if "error:" in l]
        return False, "; ".join(errs)[:400]
    return True, ""


def bisect_bad_sites(rel: str, here: list, reset_to) -> tuple[list, list]:
    """二分找出哪些站点编不过，返回 (好, 坏)。

    为什么不是逐个试：一条一条试要 N 次编译。实测 `lua.libs.impl.cpp` 有 82 条
    站点、单次 3.6s ⇒ 逐个 5 分钟；而**坏站点通常只有一两条**，二分只要
    O(k·log N) 次（≈14 次，50 秒）。`lua.vm.cppm` 单次 14s，差距是 8 分钟 vs 3 分钟。
    **这是"让编译器当裁判"能不能日常跑得起的前提**——跑不起，人就会绕开它去
    手推形状，而手推就是打地鼠（实测：同一个 `minimize` 我补了三次守卫，
    每次都在修上一版漏掉的形状）。
    """
    def ok(subset) -> bool:
        reset_to([d[0] for d in subset])
        return compile_ok(rel)

    good, bad = [], []
    # 先测全集：调用方已经知道它坏，所以省一次
    stack = [list(here)]
    while stack:
        cur = stack.pop()
        if not cur:
            continue
        if not cur or (len(cur) < len(here) and ok(cur)):
            good.extend(cur)
            continue
        if len(cur) == 1:
            bad.append(cur[0])
            continue
        mid = len(cur) // 2
        stack.append(cur[:mid])
        stack.append(cur[mid:])
    # "单条都好、合起来坏"⇒ 相互作用：整文件撤下，绝不保留一部分
    if not bad:
        return [], list(here)
    rest = [d for d in here if d not in bad]
    return (rest, bad) if ok(rest) else ([], list(here))


def verify_files(rels: list[str], done: list, skipped: list):
    """编译器是裁判：我的正则只做快速过滤，**最终由它说这条插桩合不合法**。

    为什么不能一直靠加正则：这一轮我已经连撞五种"锚点是片段"的形状（块开头、
    块中段 `} else if {`、外层 `if(` 的条件内部、悬挂 else、RAII 声明），
    每种都要人肉看 diff 才发现，漏掉一种就是编不过或静默改坏。

    **必须逐文件隔离**：`ninja <obj>` 会连带编译依赖模块的 BMI。测
    `lua.load.cppm` 的站点时若 `lua.vm.cppm` 还带着坏的全量插桩，load 的每个
    站点都会被判死——实测就是这样把 `load-k-barrier`（手工验过单独编得过）
    误杀成"编译器拒绝"的。
    """
    import subprocess
    origs = {}
    for rel in sorted({d[1] for d in done}):
        r = subprocess.run(["git", "show", f"HEAD:{rel}"],
                           capture_output=True, text=True)
        if r.returncode == 0:
            origs[rel] = r.stdout

    def reset_to(names):
        """把树恢复到"只有这些变异被插桩"的状态（其余全部 revert）。"""
        for rel, text in origs.items():
            p = ROOT / rel
            if p.read_text(encoding="utf-8") != text:
                p.write_text(text, encoding="utf-8")
        if names:
            instrument(set(names), dry=False)

    survivors = [d for d in done if d[1] not in origs]
    for rel in sorted(origs):
        here = [d for d in done if d[1] == rel]
        if not here:
            continue
        reset_to([d[0] for d in here])
        if compile_ok(rel):
            survivors.extend(here)
            continue
        print(f"  ✗ {rel} 整体编不过 ⇒ 二分定位（{len(here)} 条）")
        good, refused = bisect_bad_sites(rel, here, reset_to)
        for d in refused:
            skipped.append((d[0], f"{rel}: 编译器拒绝（形状超出模板能力）"))
        reset_to([g[0] for g in good])
        if not good:
            print(f"  · {rel}: 单条也全被拒，本文件 0 存活")
            continue
        if compile_ok(rel):
            survivors.extend(good)
            print(f"  ✓ {rel}: 保住 {len(good)}/{len(here)}")
        else:
            # 单条都能过、合起来不过 ⇒ 站点相互作用。整文件撤下并**点名**，
            # 绝不静默保留一部分。
            for g in good:
                skipped.append((g[0], f"{rel}: 与其它站点相互作用"))
            print(f"  ✗ {rel}: {len(good)} 条单条都过但组合不过 ⇒ 整文件撤下")
            reset_to([])
    # 最终合验：所有幸存站点一起插，逐个文件编一次。少了这一步，"每个文件
    # 各自能过"会被当成"整棵树能过"——而跨文件的 BMI 传播正是没验的那件事。
    reset_to([d[0] for d in survivors])
    for rel in sorted(origs):
        if not compile_ok(rel):
            print(f"  ✗ 合验失败：{rel}（单文件都过，合起来不过）")
            for d in [x for x in survivors if x[1] == rel]:
                skipped.append((d[0], f"{rel}: 合验失败"))
            survivors = [d for d in survivors if d[1] != rel]
    reset_to([d[0] for d in survivors])

    # ── **行为判据**：编译过了不代表语义没变 ──
    # 现场：117 处全过编译检查，`vm_tests` 却静默挂 V133f（RAII 守卫提前析构）。
    print("\n=== 行为判据：八网必须全绿（非变异路径等价）===")
    if not behavior_ok():
        print("  ✗ 有站点改变了非变异路径的行为 ⇒ 二分定位")
        bad = bisect_bad([d[0] for d in survivors])
        if bad is None:
            print("  !! 定位不到单条，保守起见整批撤下")
            for d in survivors:
                skipped.append((d[0], "行为判据失败（站点间相互作用）"))
            survivors = []
        else:
            survivors = [d for d in survivors if d[0] not in bad]
            for b in bad:
                skipped.append((b, "行为判据抓到：改变了非变异路径"))
            reset_to([d[0] for d in survivors])
            if not behavior_ok():
                print("  !! 撤完仍不绿 ⇒ 有非站点因素，本轮结论不可用")
                return [], skipped
    print("  ✓ 八网全绿")

    # ── 插桩构建必须也编得过（`MUT(id)` 为真的那一半）──
    print("\n=== 插桩构建编译（-DLUACPP_NEGCTL）===")
    ok, err = compile_instrumented()
    if not ok:
        # 编译器已经把肇事者写在错误里了（`no member named 'k_xxx'`、
        # `… :1234:5: error:` 附近的 MUT(k_xxx)）。从错误文本点名撤下，比二分
        # 便宜两个数量级：每次插桩构建 ~12s，二分要 111 次。
        for _ in range(12):
            named = set(re.findall(r"\bk_[a-z0-9_]+\b", err))
            if not named:
                break
            print(f"  ✗ 插桩构建点名撤下 {len(named)} 条：{sorted(named)[:6]}")
            survivors = [d for d in survivors if d[0] not in named]
            for n in named:
                skipped.append((n[2:].replace("_", "-"), "插桩构建编译失败"))
            reset_to([d[0] for d in survivors])
            ok, err = compile_instrumented()
            if ok:
                break
    if not ok:
        print(f"  !! 仍编不过，本轮不产出插桩档：{err[:300]}")
        # **必须还原**：否则树里留着 N 个站点、而 `done` 是空的，随后
        # `emit_header(current_ids())` 会按树发一张 N 项的 id 表，日志却写
        # "0 处通过编译器"——两个数互相矛盾，读的人无法判断树到底是什么状态。
        reset_to([])
        return [], skipped
    print("  ✓ 插桩构建通过")
    return survivors, skipped


def bracket_net(text: str) -> dict:
    """三种括号各自的净数量（不要求不跌破，只要求归零）。"""
    t = strip_literals(text)
    d = {"(": 0, "[": 0, "{": 0}
    for ch in t:
        if ch in OPENERS:
            d[ch] += 1
        elif ch in CLOSERS:
            d[PAIRS[ch]] -= 1
    return d


def starts_with_block(code: str) -> bool:
    """区域是否**以块构造开头**（`if (`/`for (`/`{`…）。

    决定"块内含声明"到底危不危险：`if (idx>0) { const T& prev = …; … }` 里的
    `prev` 已经关在自己的块里，我们在外面再包一层 `{}` **不改变它的生命周期**；
    而裸的 `const T& p = …;` 被包进 `{}` 就会提前析构。`case X:` 单列——把 case
    标签包进块里是非法 C++。
    """
    first = code.strip().split("\n")[0].strip()
    if first.startswith("case ") or first.startswith("default:"):
        return False
    return bool(re.match(r"^(?:if|for|while|switch|do)\b|^\{", first))


def minimize(old: str, new: str):
    """剥掉 OLD/NEW 的**公共前后缀行**，返回 (前缀, 核心OLD, 核心NEW, 后缀)。
    ...
    """
    o_ln, n_ln = old.split("\n"), new.split("\n")
    lo = 0
    while lo < len(o_ln) and lo < len(n_ln) and o_ln[lo] == n_ln[lo]:
        lo += 1
    if lo >= len(o_ln) or lo >= len(n_ln):
        lo = 0                     # 两侧全同 ⇒ 不剥
    hi_o, hi_n = len(o_ln), len(n_ln)
    while hi_o > lo and hi_n > lo and o_ln[hi_o - 1] == n_ln[hi_n - 1]:
        hi_o -= 1
        hi_n -= 1
    pfx = "\n".join(o_ln[:lo])
    pfx = pfx + "\n" if pfx else ""
    sfx = "\n".join(o_ln[hi_o:])
    sfx = "\n" + sfx if sfx else ""
    core_o = "\n".join(o_ln[lo:hi_o])
    core_n = "\n".join(n_ln[lo:hi_n])
    # **核心必须落在"语句位置"上**：所有模板产出的都是**语句**（`if (…) stmt;` /
    # `HEAD = MUT ? …;` / `if (…) {` …），所以剥离后的核心必须处在一个语句边界，
    # 否则会生成 `const bool next_digit = if (…) {…}` 这种垃圾。
    # 实测（master 带来的 `format-quote-always-3digits`）：锚点是
    #   `const bool next_digit =` + `k + 1 < s.size() && …;`
    # 而两侧**都**有第一行 ⇒ 被当成公共前缀剥掉，剩下的表达式恰好看上去"能包"，
    # 于是 T2/T3b **"成功"生成了非法代码**——比失败更糟，因为它不报错。
    # 判据：前缀以 `;`/`{`/`}`/`:` 收尾（空也算），核心以 `;`/`}`/`{` 收尾。
    pfx_last = next((l for l in reversed(pfx.split("\n")) if l.strip()), "")
    if pfx_last and pfx_last.rstrip()[-1] not in ";{}:":
        return "", old, new, ""
    core_tail = (core_o if core_o.strip() else core_n).rstrip()
    if core_tail and core_tail[-1] not in ";}{":
        return "", old, new, ""
    return pfx, core_o, core_n, sfx


def build_replacement(mut_id: str, old: str, new: str, src: str, at: int,
                      end: int):
    """先最小化、再选模板；**最小化反而做不了就退回整段**。

    为什么要有这一步回退（实测）：`return load_chunk(…, "@" + path, mode,` 后面
    那行 `/*file_semantics=*/true, err);` 是公共的，剥掉它核心就成了"半条语句"
    （净收一个 `)`），任何模板都做不了。退回整段之后它是一条完整的
    `return …;`，T5 直接能做。**两个候选都试，取能做的那个**——比在剥离上加
    一堆平衡启发式可靠得多。
    """
    pfx, core_old, core_new, sfx = minimize(old, new)
    if core_old.strip() or core_new.strip():
        cat = at + len(pfx)
        out, info = _build_core(mut_id, core_old, core_new, src, cat,
                                cat + len(core_old))
        if out is not None:
            return pfx + out + sfx, f"{info}+min"
    # 退路 1：整段（最小化不适用、或最小化后反而做不了）
    out, info = _build_core(mut_id, old, new, src, at, end)
    if out is not None:
        return out, info
    if not core_old.strip() and not core_new.strip():
        return None, "两侧全同 ⇒ 等价变异（摘掉它不改变任何行为）"
    return None, info

def sites():
    """(变异名, 文件, old, new) —— 一条变异可能有多个补丁点。

    `source_only=True` 的变异**不进插桩通道**：它的变异形态（解引用空指针）
    编译得过，但编译器按未定义行为推理把那条路径消掉了——实测激活 id 后行为
    不变（探针仍 rc=0），而源码变异版稳定 SIGSEGV。让它留在插桩档里，等于
    "两边都不跑"（源码档会按 `instrumented_ids()` 跳过它）。见
    `negctl.MUTATIONS` 里那条的注释。
    """
    for m in negctl.MUTATIONS:
        if m.get("source_only"):
            continue
        for rel, old, new in negctl.patches_of(m):
            yield m["name"], rel, old, new


def enforce_atomic(names: set[str] | None, done: list, skipped: list):
    """一条变异**要么全插、要么全不插**。

    为什么这是正确性要求而不是洁癖：`table-checktab-checks-tables` 有 2 个补丁
    点，第一轮只插上 1 个 ⇒ 激活这个 id 得到的是"半个变异"，与 `MUTATIONS` 里
    登记的那条**不是同一个东西**。它的探针大概不响，于是 negctl 报一个根本不
    存在的盲区；或者更糟——恰好响了，让人以为那条机制被验过了。

    返回 (真正的 done, 补上的 skipped)。若有变异被撤，调用方必须**重做**一遍
    插桩（把已经写进去的那半个站点也撤掉），所以这里只报名单，不改树。
    """
    want = {}
    for m in negctl.MUTATIONS:
        want[m["name"]] = len(negctl.patches_of(m))
    got = collections.Counter(mn for mn, _, _ in done)
    dropped = {mn for mn, n in got.items() if n < want.get(mn, n)}
    for mn in sorted(dropped):
        skipped.append((mn, f"原子性：只插得上 {got[mn]}/{want[mn]} 个站点"))
    if not dropped:
        return done, skipped
    return [d for d in done if d[0] not in dropped], skipped


def instrument(names: set[str] | None, dry: bool = False):
    """返回 (成功列表, 跳过列表)。按文件分组改写，保证锚点计数正确。"""
    by_file = collections.defaultdict(list)
    for mn, rel, old, new in sites():
        if names is not None and mn not in names:
            continue
        by_file[rel].append((mn, old, new))

    done, skipped = [], []
    for rel, items in sorted(by_file.items()):
        path = ROOT / rel
        if not path.exists():
            skipped.extend((mn, f"{rel} 不存在") for mn, _, _ in items)
            continue
        src = path.read_text(encoding="utf-8")
        if f"{MARK} " in src or "MUT(k_" in src:
            # 已插桩的文件：重复插会套两层。要求先 --revert。
            skipped.extend((mn, f"{rel} 已有插桩站点，先 --revert")
                           for mn, _, _ in items)
            continue
        # 先算出这个文件里**能插**的站点，再决定要不要加 include：
        # 一个都没插成功却留个孤零零的 include，是凭空给发布版加依赖。
        planned = []
        for mn, old, new in items:
            n = src.count(old)
            if n != 1:
                skipped.append((mn, f"锚点在 {rel} 里出现 {n} 次（要恰好 1 次）"))
                continue
            planned.append((mn, old, new))

        if planned:
            src, _ = ensure_include(src, rel)
        for mn, old, new in planned:
            # **每次替换前就地重核锚点**：同一文件里两条变异的锚点可能互相包含，
            # 插完前一个就把后一个的锚点吃掉（实测 `src.index` 直接抛
            # ValueError: substring not found）。建表时核过一次不够。
            if src.count(old) != 1:
                skipped.append((mn, f"{rel}: 锚点被同文件更早的站点吃掉"
                                    "（两条变异的锚点互相包含）"))
                continue
            at = src.index(old)
            end = at + len(old)
            repl, tmpl = build_replacement(id_name(mn), old, new, src, at, end)
            if repl is None:
                skipped.append((mn, f"{rel}: {tmpl}"))
                continue
            src = src[:at] + repl + src[end:]
            done.append((mn, rel, tmpl))
        if not planned or not done:
            # 全部锚点/形状都不合格 ⇒ 别把 include 写进去
            src = path.read_text(encoding="utf-8")
        else:
            # **落盘前的结构 backstop**：整个文件的净花括号必须与原始一致。
            # 为什么要有这条：模板造出多余 `}` 时，编译器要等到文件末尾才报
            # `expected '}'`（实测报在 2669 行，真错在 832 行），而生成器一声不响。
            # 把"结构被改坏"从"编译器慢慢告诉你"变成"生成器当场拒绝并点名"。
            orig = path.read_text(encoding="utf-8")
            if balanced(src) != balanced(orig):
                raise SystemExit(
                    f"内部错误：{rel} 插桩后净花括号从 {balanced(orig):+d} 变成 "
                    f"{balanced(src):+d}\n"
                    f"  ⇒ 某个模板产出了不自配平的替换。已拒绝落盘（树未被改坏）。\n"
                    f"  本轮成功的站点：{[d[0] for d in done if d[1] == rel]}")
        if not dry and src != path.read_text(encoding="utf-8"):
            path.write_text(src, encoding="utf-8")
    return done, skipped


def emit_header(ids: list[tuple[str, str]], dry: bool = False) -> str:
    """生成 id 表。`ids` = [(变异名, 枚举名)]，顺序即 id（从 1 起，0 = 没开）。"""
    body = ["/* lua.negctl_gen.h —— 变异 id 表（**由 negctl_instrument.py 生成，"
            "勿手改**）\n"
            " *\n"
            " * 为什么 id 要生成而不是手写：id 必须与 `negctl.MUTATIONS` 的名字一"
            "一对应。\n"
            " * 手写就会漂移，而漂移的后果不是编译失败，是**运行期选不到变异**——"
            "探针安静、\n"
            " * negctl 报『全部有网响应』，正是 AGENTS §5 里『零工作量也算通过』那"
            "一类假绿。\n"
            " * `--check` 档核对本文件与已插桩站点是否一致。\n"
            " */\n"
            "#ifndef LUA_NEGCTL_GEN_H\n#define LUA_NEGCTL_GEN_H\n\n"
            "#include <utility>\n\nnamespace lua::negctl {\n\n"
            "inline constexpr unsigned kMutNone = 0;\n\nenum : unsigned {"]
    for i, (mn, en) in enumerate(ids, 1):
        body.append(f"  {en} = {i},")
    body.append("};\n")
    body.append("\n/* 名字 → id。线性扫（只在启动时跑一次），所以不必是 map。 */\n"
                "inline constexpr std::pair<const char*, unsigned> "
                "kMutByNameArr[] = {")
    for mn, en in ids:
        body.append(f'    {{"{mn}", {en}}},')
    body.append("};\n"
                "inline constexpr int kMutByNameN =\n"
                "    static_cast<int>(sizeof(kMutByNameArr) / "
                "sizeof(kMutByNameArr[0]));\n\n"
                "struct MutNameTable {\n"
                "  const std::pair<const char*, unsigned>* b = kMutByNameArr;\n"
                "  const std::pair<const char*, unsigned>* e =\n"
                "      kMutByNameArr + kMutByNameN;\n"
                "  constexpr const std::pair<const char*, unsigned>* begin() "
                "const { return b; }\n"
                "  constexpr const std::pair<const char*, unsigned>* end() "
                "const { return e; }\n"
                "};\n"
                "inline constexpr MutNameTable kMutByName{};\n\n"
                "}  // namespace lua::negctl\n\n"
                "#endif  /* LUA_NEGCTL_GEN_H */\n")
    text = "\n".join(body)
    if not dry:
        GEN_HEADER.write_text(text, encoding="utf-8")
    return text


def enum_to_name() -> dict[str, str]:
    """枚举名 → **变异真名**。必须经 `id_name()` 正向建表反查。

    为什么不能拿字符串反推（`en[2:].replace("_","-")`）：`id_name()` 会把大写
    折成小写、把非法字符换成 `_`，反推出来的名字与 `MUTATIONS` 里的对不上
    （实测 `get-mode-B-accepted` 变成 `get-mode-b-accepted`）⇒ id 表里的名字串
    是错的 ⇒ `LUACPP_MUT=<真名>` 匹配不上，运行期**选不到变异**。
    """
    return {id_name(m["name"]): m["name"] for m in negctl.MUTATIONS}


def current_ids() -> list[str]:
    """从已插桩站点反推当前生效的**变异真名**集合。"""
    rev = enum_to_name()
    out = []
    for rel in {r for _, r, _, _ in sites()}:
        p = ROOT / rel
        if not p.exists():
            continue
        for m in re.finditer(r"MUT\((k_\w+)\)", p.read_text("utf-8")):
            name = rev.get(m.group(1))
            if name and name not in out:
                out.append(name)
    return out


def cmd_survey() -> int:
    c = collections.Counter()
    for mn, rel, old, new in sites():
        o_clean = strip_comments(old)
        if is_pure_removal(new):
            m = IF_HEAD.match(o_clean)
            k = ("T1  删整个 if" if m and "\n" not in m.group(2)
                 else "T1b 删单条语句" if o_clean.endswith(";")
                 and "\n" not in o_clean.strip() else "T3a 删整段")
        else:
            decls = declared_names(old) | declared_names(new)
            path = ROOT / rel
            src = path.read_text(encoding="utf-8") if path.exists() else ""
            at = src.index(old) if old in src else 0
            leaked = used_after(src, at, at + len(old), decls)
            k = "跳过（作用域外泄）" if leaked else "T2/T3b 换内容"
        c[k] += 1
    for k, v in c.most_common():
        print(f"{v:4d}  {k}")
    print(f"\n合计 {sum(c.values())} 个补丁点")
    return 0


def cmd_check() -> int:
    """漂移守卫：站点集合必须与 id 表一致，且锚点仍能对得上。"""
    assert_ids_consistent()
    ids = current_ids()
    if GEN_HEADER.exists():
        txt = GEN_HEADER.read_text(encoding="utf-8")
        rev = enum_to_name()
        enums = re.findall(r'^\s+(k_\w+) = \d+,', txt, re.M)
        in_hdr = [rev.get(e, '?' + e) for e in enums]
        miss = sorted(set(ids) - set(in_hdr))
        extra = sorted(set(in_hdr) - set(ids))
        if miss or extra:
            print(f"FAIL：id 表与站点不一致\n  站点有、表里没有：{miss}"
                  f"\n  表里有、站点没有：{extra}")
            print("⇒ 重跑 negctl_instrument.py（表是生成的，不该手改）")
            return 1
    # 每条已插桩的变异：它的**原始锚点**必须仍能在 HEAD 里找到
    # （工作树已被插桩，所以拿 git 的原始版本核）
    drift = []
    for mn in ids:
        m = next((x for x in negctl.MUTATIONS if x["name"] == mn), None)
        if m is None:
            drift.append(f"{mn}: MUTATIONS 里已经没有这条了")
            continue
        for rel, old, _new in negctl.patches_of(m):
            r = subprocess_run(["git", "show", f"HEAD:{rel}"])
            if r is None or old not in r:
                drift.append(f"{mn}: 锚点在 HEAD:{rel} 里已不存在"
                             " ⇒ 原始代码被改过，else 支不再等价")
    if drift:
        print("FAIL：以下站点与原始代码漂移")
        for d in drift:
            print("  " + d)
        return 1
    print(f"ok：{len(ids)} 个站点，id 表一致，锚点未漂移")
    return 0


def subprocess_run(cmd: list[str]):
    import subprocess
    r = subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True)
    return r.stdout if r.returncode == 0 else None


def cmd_revert() -> int:
    rels = sorted({r for _, r, _, _ in sites()})
    n = 0
    for rel in rels:
        p = ROOT / rel
        if not p.exists():
            continue
        import subprocess
        before = p.read_text(encoding="utf-8")
        subprocess.run(["git", "checkout", "--", rel], cwd=str(ROOT),
                       capture_output=True)
        if p.read_text(encoding="utf-8") != before:
            n += 1
    print(f"还原 {n} 个文件")
    return 0


def selftest() -> int:
    """生成器自己的判据也得有负对照——`continues_into_else` 就刚被抓出**从写下起
    永远返回 False**（拿 6 字符切片比 4 字符串）。没有下面这些用例，那条防线还能
    再躺三天。**能被证伪的才是判据。**
    """
    bad = 0

    def want(label, got, exp):
        nonlocal bad
        ok = got == exp
        if not ok:
            bad += 1
        print(f"  {'✓' if ok else '✗'} {label}：{got!r}" + ("" if ok else f"（要 {exp!r}）"))

    E = "  if (a) f();\n  else if (b) g();\n"
    at = E.index("if (a) f();")
    want("锚点后紧跟 else ⇒ True",
         continues_into_else(E, at + len("if (a) f();")), True)
    N = "  if (a) f();\n  g();\n"
    at = N.index("if (a) f();")
    want("锚点后是普通语句 ⇒ False",
         continues_into_else(N, at + len("if (a) f();")), False)
    W = "  if (a) f();\n  elsewhere = 1;\n"
    at = W.index("if (a) f();")
    want("同前缀标识符 elsewhere ⇒ False",
         continues_into_else(W, at + len("if (a) f();")), False)
    B = "  if (a) { f();\n  } else if (b) g();\n"
    at = B.index("f();")
    want("块内末条语句后才是 } else ⇒ False（块没被搬）",
         continues_into_else(B, at + len("f();")), False)
    C = "  if (a) f();  // 注释\n  else g();\n"
    at = C.index("if (a) f();")
    want("行尾注释后紧跟 else ⇒ True",
         continues_into_else(C, at + len("if (a) f();  // 注释")), True)

    # minimize：两类实测被它救回来的形状
    p1, co1, cn1, sf1 = minimize("case X: {\n  if (c) {\n",
                                  "case X: {\n  if (false) {\n")
    want("剥公共首行 ⇒ 前缀 1 行", (p1, co1.strip(), cn1.strip()),
         ("case X: {\n", "if (c) {", "if (false) {"))
    p2, co2, cn2, sf2 = minimize("a(b))\n  return;\n  finish();\n",
                                 "a(b))\n  return;\n")
    want("剥公共前缀后核心自包含",
         (co2.strip(), cn2.strip(), sf2), ("finish();", "", ""))
    p3, co3, cn3, sf3 = minimize("x = 1;\n", "x = 1;\n")
    want("两侧全同 ⇒ 核心两边都空（由 build_replacement 报等价变异）",
         (co3.strip(), cn3.strip()), ("", ""))
    _p, _co, _cn, _sf = minimize(
        "const bool d =\n  k + 1 < n;", "const bool d =\n  true;")
    want("前缀断在 `=` 上 ⇒ 不剥（否则生成 `= if(…)`）",
         (_p, _co.split("\n")[0]), ("", "const bool d ="))

    # T5：只换表达式。三条实测形状 + 两条必须**不**误判的（比较运算符）。
    want("T5 声明换初始化式",
         split_decl_or_return("  static constexpr std::uint32_t kMaxHBits = 30;"),
         ("static constexpr std::uint32_t kMaxHBits = ", "30"))
    want("T5 return 换表达式",
         split_decl_or_return("    return is_integer(r) ? 1 : 2;"),
         ("return ", "is_integer(r) ? 1 : 2"))
    want("T5 初始化式里的 == 不算分隔点",
         split_decl_or_return("int x = a == b;"), ("int x = ", "a == b"))
    want("T5 比较语句不被误认成声明",
         split_decl_or_return("if (a == b) x();"), None)
    want("T5 多行 return 也能拆",
         split_decl_or_return("return static_cast<double>(li) <\n  (c ? 1 : 2);")[0],
         "return ")
    want("T5 不是语句 ⇒ None", split_decl_or_return("x = 1"), None)
    _src = "  constexpr int k = 1;\n"
    _r, _why = build_replacement("k_x", "  constexpr int k = 1;",
                                 "  constexpr int k = 2;", _src, 0,
                                 len("  constexpr int k = 1;"))
    want("T5 拒绝 constexpr（运行期开关不是常量表达式）", _r, None)
    want("T5 拒收含 `;` 的『表达式』（那是两条语句）",
         split_decl_or_return("const char* k = nullptr; (void)x;"), None)
    want("T5 拒收花括号初始化列表",
         split_decl_or_return("return {true, i - init, 0};"), None)
    want("T5 拒收多返回值（顶层逗号）",
         split_decl_or_return("return a, b;"), None)
    want("T5 不把参数里的逗号当多返回值",
         split_decl_or_return("return f(a, b);"), ("return ", "f(a, b)"))
    _src2 = "  if (const int* p = f(); p != 0) {\n"
    _r2, _w2 = build_replacement(
        "k_y", "  if (const int* p = f(); p != 0) {",
        "  if (const int* p = f(); p != 0 && g(p)) {", _src2, 0, len(_src2) - 1)
    want("T1c 对 init-statement 只换后半段", _w2, "T1c-init+min")

    print("== negctl_instrument 自测:", "有失败 ==" if bad else "全过 ==")
    return 1 if bad else 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--selftest", action="store_true",
                    help="验生成器自己的判据（不碰工作树）")
    ap.add_argument("--survey", action="store_true")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--only", default=None)
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--revert", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    # **`--all` 默认带 verify**：不带的话会留下编不过的树（实测 122 个 id 里
    # 有 11 个是编译器会撤的），而"跑一下生成器"是最自然的用法——happy path
    # 不该把树弄坏。
    ap.add_argument("--verify", action=argparse.BooleanOptionalAction,
                    default=None,
                    help="生成后让编译器+八网+插桩构建裁决（--all 时默认开）")
    # **整树构建当裁决**：一次 `ninja` 就够（test.sh 本来也要建这一步）。
    # 逐文件编译裁决是"隔离坏站点"的手段，不是常态——它要按文件重置整棵树
    # 再单独编译，实测 ~180s。整树通过时那 180s 纯属浪费。
    ap.add_argument("--build-dir", default=None,
                    help="已 configure 的插桩构建目录；给了就先整树构建，"
                         "通过则跳过逐文件裁决")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 8)
    a = ap.parse_args()

    if a.selftest:
        return selftest()

    if a.survey:
        return cmd_survey()
    if a.check:
        return cmd_check()
    if a.revert:
        return cmd_revert()

    # `instrument()` 用 None 表示"全部"，所以这里必须用**独立的标志**判断
    # "用户到底给没给范围"——上一版拿 `names is None` 兼作两义，`--all` 直接
    # 走进了"要 --all 或 --only"的报错分支。
    if a.all:
        names = None
    elif a.only:
        names = set(x for x in a.only.split(",") if x)
    else:
        cur = current_ids()
        if not cur:
            print("没给范围，且当前没有已插桩站点：要 --all 或 --only=a,b")
            return 2
        names = set(cur)

    # **开工前必须是一棵干净树**。上一版在"树里已经带着插桩"时什么也不做、
    # 0.1 秒就退 0——看起来像"生成器跑过了"，实际是把插桩态的源码当成原始
    # 源码（那次还把它提交了，于是并行分片的 worktree 里全是 MUT 标记，源码
    # 档整档拒绝开工）。宁可当场炸：残留的修法是 `git checkout -- src/`。
    if not a.dry_run:
        dirty = []
        for rel in sorted({r for _, r, _, _ in sites()}):
            p = ROOT / rel
            if p.exists() and "NEGCTL" in p.read_text(encoding="utf-8"):
                dirty.append(rel)
        if dirty:
            print("这些源文件里已经有 NEGCTL 插桩标记（上一轮没还原，或被提交了）：")
            for rel in dirty:
                print(f"  {rel}")
            print("先 `git checkout -- src/` 再跑生成器——插桩要从未改动的源码出发。")
            return 2

    done, skipped = instrument(names, dry=a.dry_run)
    do_verify = a.verify if a.verify is not None else bool(a.all)
    # **先验"问的是不是对的目标"**（2026-11-17）：`obj_target` 曾把 lua_core
    # 写死，`src/main.cpp`（属于 luacpp）的 5 条因此被 `compile_ok` 全判死，
    # 插桩档静默少覆盖 5 条。缺这一格，"根本没问对目标"与"编译器拒绝了这个
    # 形状"在输出上一模一样。
    if not a.dry_run and do_verify:
        missing = missing_object_targets()
        if missing:
            print("\n这些源文件找不到对象目标（obj_target 的归属映射坏了？）：")
            for rel in missing:
                print(f"  {rel}")
            print("先 configure/构建，或修正映射；别读成'编译器拒绝了这个形状'。")
            return 2
    # **原子性收敛**：有变异只插上一半 ⇒ 撤掉它、重做一遍（把已写进去的半个也
    # 撤干净），否则 id 表里会留着"半个变异"。循环到没有新的被撤为止。
    while not a.dry_run:
        done2, skipped = enforce_atomic(names, done, skipped)
        if len(done2) == len(done):
            break
        done = done2
        print(f"原子性撤下若干站点，重做插桩（剩 {len(done)} 处）…")
        subprocess.run(["git", "checkout", "--", "src/"], cwd=str(ROOT),
                       capture_output=True)
        done, skipped2 = instrument({d[0] for d in done}, dry=False)
        skipped = skipped + [s for s in skipped2 if s not in skipped]
    print(f"插桩 {len(done)} 处，跳过 {len(skipped)} 处")
    for mn, rel, tmpl in done:
        print(f"  ✓ {mn:38s} {tmpl:8s} {rel}")
    for mn, why in skipped:
        print(f"  · 跳过 {mn:36s} {why}")
    if done and not a.dry_run:
        # **先按候选全集发 id 表，再让编译器裁决**：机制头 include 了 id 表，
        # 表不在 ⇒ 每个文件都"编不过"，verify 会把 132 条全判死（实测就是这么
        # 翻车的：`fatal error: 'lua.negctl_gen.h' file not found` × 7 个文件）。
        emit_header([(n, id_name(n)) for n in sorted(current_ids())])
    if done and not a.dry_run and do_verify:
        rels = sorted({d[1] for d in done})
        built_ok = False
        if a.build_dir:
            print(f"\n=== 整树构建裁决：{a.build_dir}（-j{a.jobs}）===")
            try:
                rb = subprocess.run(["ninja", "-C", a.build_dir, f"-j{a.jobs}"],
                                    capture_output=True, text=True, timeout=3600)
                built_ok = rb.returncode == 0
                if built_ok:
                    print(f"  ✓ 整树构建通过 ⇒ {len(done)} 处插桩全部合法"
                          "（跳过逐文件裁决）")
                else:
                    errs = [l for l in (rb.stdout or "").split("\n")
                            if "error:" in l][:5]
                    print("  整树构建失败 ⇒ 退回逐文件裁决（隔离坏站点是必要的）")
                    for e in errs:
                        print("   " + e)
            except subprocess.TimeoutExpired:
                print("  整树构建超时 ⇒ 退回逐文件裁决")
        if not built_ok:
            print(f"\n=== 编译器裁决：逐文件语法检查（{len(rels)} 个文件）===")
            done, skipped = verify_files(rels, done, skipped)
            print(f"验完：{len(done)} 处通过编译器，{len(skipped)} 处被撤下/跳过")

    if not a.dry_run:
        ids = [(n, id_name(n)) for n in sorted(current_ids())]
        emit_header(ids)
        assert_ids_consistent()
        print(f"\n写 {GEN_HEADER.relative_to(ROOT)}：{len(ids)} 个 id")
        print("下一步：cmake ... -DCMAKE_CXX_FLAGS=-DLUACPP_NEGCTL && ninja")
    return 0


if __name__ == "__main__":
    sys.exit(main())
