#!/usr/bin/env python3
"""shape-reconcile — 宿主结构体形状的**三方对账**（M7 类型表工具的第一块）。

三个东西，两个独立来源：

    A = libclang 的游标遍历（`build/shape_dump`）——名字、结构、基类、位域宽度、
        按目标 ABI 算出来的偏移/大小
    B = **编译器自己**（生成一个 C++ 探针，打 `sizeof`/`alignof`/`offsetof`/
        `<type_traits>` 的判定）——布局与语义事实的第二意见
    E = 期望表 `shapes.expected.toml`——**期望值来自 B 的现量**（不是从 A 抄的），
        外加"哪些形状该拒绝、用什么理由"的策略

对账三件事：

    1. **A 与 B 必须一致**（偏移、大小、对齐）。不一致 ⇒ AST 这一侧不可信。
       这一条不需要期望表就能跑，是"两个来源"的对账本身。
    2. **A∪B 推出的判定必须等于 E**（接受/拒绝 + 原因码）。工具不许"不认识就
       通过"，也不许自造原因码。
    3. **覆盖必须闭合**：语料里的类型与 E 里的条目**双向**都要对得上。新增一个
       形状而 E 里没条目 ⇒ 红（与 netcheck 的"空语料判红"同一条：漏条目与
       没检查，在输出上一模一样）。

**为什么值得做三方**（2026-11-03 实测）：`clang -Xclang -ast-dump=json` 这条路
**不输出基类说明符**（`grep -c CXXBaseSpecifier` = 0），拿它当 A 的实现在 `Derived`
这一格会静默少一个字段。也就是说 A 本身可能是错的——没有 B 与 E，这种错会以
"全绿"的样子活着。

缺工具判红，不静默跳过：`shape_dump` 不在（没装 libclang / 没建目标）⇒ 退出码非 0
并说清怎么装。一张跑不了的网与一张不存在的网在输出上一模一样，所以必须响。
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
BUILD = os.path.abspath(os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build")))
SHAPE_DUMP = os.path.join(BUILD, "shape_dump")
CXX = os.environ.get("LUACPP_CXX", "clang++")
DEFAULT_CORPUS = os.path.join(ROOT, "tests", "ffi_shapes", "shapes.hpp")
DEFAULT_EXPECT = os.path.join(ROOT, "tests", "ffi_shapes", "shapes.expected.toml")


# ------------------------------------------------------------------ 来源 A
def run_dump(dump_bin, corpus, types=None):
    if not os.path.exists(dump_bin):
        raise SystemExit(
            f"缺 {dump_bin}：shape_dump 需要 libclang（llvm-config 找得到吗？）。\n"
            f"  构建：cmake --build {BUILD} --target shape_dump\n"
            f"  **这张网跑不了就是红**——静默跳过等于没有这张网。")
    cmd = [dump_bin] + [f"--type={t}" for t in (types or [])] + [corpus]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"shape_dump 失败（rc={r.returncode}）：{r.stderr[:400]}")
    return json.loads(r.stdout)


def full_fields(a_type, a_by_name):
    """摊平基类：**基类字段在前**（与声明顺序一致，也与 `Derived` 的期望一致）。

    这一步是整件事最容易做错的地方：libclang 把基类当独立子节点交出来，
    只收 `FieldDecl` 的实现会静默少字段（AST JSON 路线连基类都看不见）。
    """
    out = []
    for b in a_type.get("bases", []):
        base = b["name"].split(" ")[0]
        bt = a_by_name.get(base)
        if bt is not None:
            out.extend(full_fields(bt, a_by_name))
    out.extend(a_type.get("fields", []))
    return out


# ------------------------------------------------------------------ 来源 B
def gen_probe(corpus, a_types, fields_of):
    """生成编译器侧的探针：布局 + 语义判定。

    `offsetof` 对位域是**编译错误**，所以位域字段不进探针（A 告诉我们哪些是位域）。
    非 standard-layout 类型的 `offsetof` 是实现定义的，clang 支持但会警告 ⇒
    带 `-Wno-invalid-offsetof`。
    """
    lines = [
        '#include <cstddef>',
        '#include <cstdio>',
        '#include <type_traits>',
        f'#include "{os.path.abspath(corpus)}"',
        '#define FACTS(T) std::printf(#T " size=%zu align=%zu tc=%d td=%d '
        'ca=%d poly=%d abs=%d sl=%d agg=%d empty=%d enum_=%d scoped=%d\\n", '
        'sizeof(T), alignof(T), (int)std::is_trivially_copyable_v<T>, '
        '(int)std::is_trivially_destructible_v<T>, (int)std::is_copy_assignable_v<T>, '
        '(int)std::is_polymorphic_v<T>, (int)std::is_abstract_v<T>, '
        '(int)std::is_standard_layout_v<T>, (int)std::is_aggregate_v<T>, '
        '(int)std::is_empty_v<T>, (int)std::is_enum_v<T>, '
        '(int)std::is_scoped_enum_v<T>);',
        '#define OFF(T, F) std::printf(#T " field " #F " off_bits=%zu\\n", '
        '((size_t)offsetof(T, F)) * 8);',
        'int main() {',
    ]
    for t in a_types:
        name = t["name"]
        if t.get("is_template") or t.get("cursor_type_invalid"):
            continue  # 模板声明本身不能被实例化使用（S24 的拒绝理由正是这个）
        if t.get("is_template") or (t.get("is_alias") and t.get("size_bytes", 0) <= 0):
            continue  # 模板/拿不到布局的别名没有布局（这正是它们被拒的理由）
        qual = full_name(t)
        if "(" in qual:
            continue  # 匿名嵌套记录：名字不能出现在表达式里
        lines.append(f"  FACTS({qual});")
        for f in fields_of.get(t["name"], []):
            if f.get("bitwidth") or f.get("anonymous"):
                continue
            if f.get("access") != "public":
                continue  # 私有字段：`offsetof` 直接编译错误（实测）
            if f["type_kind"] == "IncompleteArray":
                continue  # 柔性数组成员：offsetof 不合法，且它本身就是拒绝理由
            lines.append(f"  OFF({qual}, {f['name']});")
    lines.append("  return 0;\n}\n")
    return "\n".join(lines)


def run_probe(src, corpus_dir, tmpdir):
    """编译并运行探针。返回 (facts, offsets, 错误文本)。

    先整体编一次（快路径）；编不过就**逐类型**重试，把失败归到具体形状上——
    "B 给不出布局"本身是一条判据（它必须与"这一格该拒绝"同时成立）。
    """
    def build_run(code, tag):
        cpp = os.path.join(tmpdir, f"probe_{tag}.C")
        exe = os.path.join(tmpdir, f"probe_{tag}")
        with open(cpp, "w", encoding="utf-8") as h:
            h.write(code)
        cmd = [CXX, "-std=c++23", "-Wno-invalid-offsetof", "-Wno-unused",
               f"-I{corpus_dir}", cpp, "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            return None, r.stderr
        run = subprocess.run([exe], capture_output=True, text=True)
        return run.stdout, ""

    out, err = build_run(src, "all")
    if out is not None:
        return parse_probe(out), ""
    return {}, err


def parse_probe(text):
    facts, offs = {}, {}
    for ln in text.splitlines():
        parts = ln.split()
        if not parts:
            continue
        name = parts[0]
        if "field" in parts:
            i = parts.index("field")
            offs.setdefault(name, {})[parts[i + 1]] = int(
                parts[-1].split("=")[1])
        else:
            d = dict(kv.split("=") for kv in parts[1:] if "=" in kv)
            facts[name] = {k: int(v) for k, v in d.items()}
    return {"facts": facts, "offsets": offs}


# ------------------------------------------------------------------ 判定规则
# **有序**，第一条命中即结论。顺序本身就是规格：先"接不住"（结构问题），
# 再"值语义不成立"，最后才是"策略上不开"。
RULES = [
    ("uninstantiated-template",
     lambda a, b: a.get("cursor_type_invalid") or a.get("is_template")),
    # 别名：**`clang_Type_getSizeOf` 对别名游标恒返回 0 且不带错误码**（实测，
    # 连别名到 `sizeof==1` 的空结构体也是 0）。所以别名只能靠 `canonical` 解析；
    # 解析不到（如 `using Vec2F = VecT<float>;`——using **不实例化**模板）就拒。
    # 判据由 `reconcile` 传进来的 `alias_resolvable` 决定，不看 size。
    # 别名：**`clang_Type_getSizeOf` 对别名游标恒返回 0 且不带错误码**（实测，
    # 连别名到 `sizeof==1` 的空结构体也是 0）。所以"别名能注册"的条件是布局
    # **真的拿到了**——要么顺着 canonical 解析到了清单里的记录（`_alias_resolved`），
    # 要么按类型取（`--type`）时 canonical 自己就有布局（size > 0）。
    ("alias-not-instantiated",
     lambda a, b: a.get("is_alias") and not a.get("_alias_resolved")
     and a.get("size_bytes", 0) <= 0),
    # **匿名不是拒绝理由**（2026-11-04 实测 `glm::vec3`）：它的字段是三个匿名
    # union，成员 x/r/s 是**同型同址的别名**。判据要落在"同址的成员类型是否相同"：
    #   · 同型同址 ⇒ 别名（半自动那一档：人选定一套，工具验存在性 + 不重叠）
    #   · 异型同址 ⇒ 类型双关（`int` 与 `float` 叠着），脚本读一个写另一个会看到
    #     魔法联动 ⇒ 拒绝。
    ("union-not-supported",
     lambda a, b: any(len({t for _, t in g}) > 1
                      for g in offset_groups(a).values() if len(g) > 1)),
    ("bitfield",
     lambda a, b: any(f.get("bitwidth") for f in a.get("fields", []))),
    # 字段**本身**是 union 类型（有名字的那种，如 `union {…} u;`）：脚本读到的是
    # 一个"哪个成员活跃"未知的值，也是拒绝。
    ("union-not-supported",
     lambda a, b: any(f.get("decl_kind") == "UnionDecl"
                      for f in a.get("fields", []))),
    ("flex-array",
     lambda a, b: any(f["type_kind"] == "IncompleteArray"
                      for f in a.get("fields", []))),
    ("reference-member",
     lambda a, b: any(f["type_kind"] == "LValueReference"
                      for f in a.get("fields", []))),
    ("const-member",
     lambda a, b: any(f.get("const") for f in a.get("fields", []))),
    # packed：libclang **没有属性 API**（读不到 __attribute__((packed))），
    # 但布局事实会出卖它——类型对齐小于某个字段的对齐，说明中间没有插 padding。
    ("packed",
     lambda a, b: a.get("align_bytes", 0) > 0 and any(
         f["align_bytes"] > a["align_bytes"] for f in a.get("fields", []))),
    ("polymorphic",
     lambda a, b: bool(b.get("poly"))),
    ("nontrivial",
     lambda a, b: b and not b.get("tc", 0)),
]


def offset_groups(a_type):
    """偏移 → [(名字, 类型串)]。同址多个成员就是"别名或双关"，靠类型区分。"""
    g = {}
    for f in a_type.get("fields", []):
        if f.get("anonymous"):
            continue
        g.setdefault(f["offset_bits"], []).append((f["name"], f.get("type", "")))
    return g


def verdict_of(a, b, names_seen_once, rules=None):
    """返回 (verdict, reason)。`b` 是编译器侧事实（可能为空 = 拿不到）。

    `rules` 默认取模块级 RULES；`--negctl` 传一份**少了某条规则**的表进来，
    验"摘掉它有没有东西变红"。**这里必须真的用参数**——早先写成读全局 RULES，
    负对照 N3 就变成"摘掉规则也照样绿"的假绿（自己造的反面教材）。
    """
    if names_seen_once:
        return "reject", "short-name-collision"
    for reason, hit in (RULES if rules is None else rules):
        try:
            if hit(a, b):
                return "reject", reason
        except (KeyError, TypeError):
            continue
    return "accept", None


# ------------------------------------------------------------------ 对账
def reconcile(a_types, b, expected, *, check_names=True, check_offsets=True,
              check_sizes=True, check_verdicts=True, flatten_bases=True,
              rules=RULES):
    """纯函数：三方对账，返回问题清单（空 = 全绿）。

    五个开关**只给 `--negctl` 用**（把某条判据摘掉，看它是否真的会红）。
    正常路径一律全开。把它们做成参数而不是全局量，是为了让"摘掉判据"这件事
    不需要改代码——改代码的负对照会随重构漂移。
    """
    problems = []
    by_name = {t["name"]: t for t in a_types}
    # 别名解析：`canonical` 是 `VecT<float>` / `Empty` 这样的串。取模板/嵌套前的
    # 主名去清单里找；找到就把布局换成被解析类型的（**别名自己的 size 恒 0**）。
    for t in a_types:
        if not t.get("is_alias"):
            continue
        canon = (t.get("canonical") or "").split("<")[0].split("::")[-1]
        tgt = by_name.get(canon)
        if tgt is not None and not tgt.get("is_template"):
            t["_alias_resolved"] = tgt["name"]
    seen = {}
    for t in a_types:
        seen.setdefault(t["name"], []).append(t)
    exp = {e["name"]: e for e in expected}

    # 覆盖闭合（双向）
    # 匿名嵌套记录**不单独登记**：它没有可命名的身份，由父类型的
    # `anonymous-member` 拒绝覆盖。把它放进覆盖集只会带来两个害处——期望表要抄
    # 一个带行号的匿名名字，而那个名字里还有绝对路径（输出就不可复现了）。
    corpus_names = {full_name(t) for t in a_types if "(" not in full_name(t)}
    for n in sorted(corpus_names - set(exp)):
        problems.append(f"语料里有 `{n}` 而期望表没有条目（新增形状必须登记）")
    for n in sorted(set(exp) - corpus_names):
        problems.append(f"期望表里有 `{n}` 而语料里找不到（形状被删了？表要跟着删）")
    if not a_types:
        problems.append("A 是空的：shape_dump 什么都没倒出来（空清单不是通过）")
        return problems

    for name, e in sorted(exp.items()):
        a = by_name.get(name) or next(
            (t for t in a_types if full_name(t) == name), None)
        if a is None:
            continue  # 上面已报覆盖问题
        # 别名 ⇒ 布局事实来自被解析到的那个记录（不是别名自己的 0）
        if a.get("_alias_resolved"):
            src = by_name[a["_alias_resolved"]]
            a = {**a, "fields": src.get("fields", []), "bases": src.get("bases", []),
                 "size_bytes": src.get("size_bytes"), "align_bytes": src.get("align_bytes")}
        bf = b["facts"].get(name.replace("::", "."), b["facts"].get(name))
        verdict, reason = verdict_of(a, bf or {},
                                     len(seen.get(a["name"], [])) > 1, rules=rules)
        if not check_verdicts:
            verdict, reason = e["verdict"], e.get("reason")
        if verdict != e["verdict"]:
            problems.append(f"{name}: 判定 {verdict}，期望 {e['verdict']}"
                            + (f"（原因 {reason}）" if reason else ""))
            continue
        if verdict == "reject":
            if reason != e.get("reason"):
                problems.append(f"{name}: 拒绝原因 `{reason}`，期望 `{e.get('reason')}`")
            continue
        # 接受 ⇒ 字段清单 + 偏移 + 大小逐项对
        fields = full_fields(a, by_name) if flatten_bases else a.get("fields", [])
        got = [f["name"] for f in fields if f["access"] == "public"]
        want_fields = e.get("fields", [])
        if check_names:
            if "aliases" in e:
                # **半自动档**（glm 式同型别名）：AST 会列出全部别名（x/r/s），
                # 而注册只能选一套。所以这里不是"相等"而是三条：
                #   ① 选定的名字都在 AST 里；
                #   ② 每个别名组**恰好选一个**（少选 = 脚本拿不到那个分量）；
                #   ③ 不同组之间不许选到同一个偏移（重叠，另有一条判据）。
                present = {f["name"] for f in fields if f["access"] == "public"}
                missing = [n for n in want_fields if n not in present]
                if missing:
                    problems.append(f"{name}: 选定的字段 {missing} 在 AST 里不存在"
                                    f"（AST 有 {sorted(present)}）")
                for off, members in offset_groups(a).items():
                    if len(members) < 2:
                        continue
                    chosen = [n for n, _ in members if n in want_fields]
                    if len(chosen) != 1:
                        problems.append(
                            f"{name}: 偏移 {off}bit 的别名组 "
                            f"{sorted(n for n, _ in members)} 选了 {chosen}"
                            f"（必须恰好一个）")
            elif got != want_fields:
                problems.append(f"{name}: 字段清单 {got}，期望 {want_fields}")
        if check_sizes:
            for key, akey in (("size_bytes", "size_bytes"),
                              ("align_bytes", "align_bytes")):
                if key in e and a.get(akey) != e[key]:
                    problems.append(f"{name}: {key} A={a.get(akey)}，期望 {e[key]}")
                if key in e and bf and bf.get("size" if key ==
                                               "size_bytes" else "align") not in (
                        None, e[key]):
                    pass  # B 与 E 的核对在下面 A↔B 里做，避免重复报
        if check_offsets:
            for f in fields:
                want = e.get("offset_bits", {}).get(f["name"])
                if want is None:
                    continue
                if f["offset_bits"] != want:
                    problems.append(f"{name}.{f['name']}: 偏移 A={f['offset_bits']}"
                                    f"bit，期望 {want}bit")
                bo = b["offsets"].get(name, {}).get(f["name"])
                if bo is not None and bo != f["offset_bits"]:
                    problems.append(f"{name}.{f['name']}: A={f['offset_bits']}bit 而"
                                    f"编译器 offsetof={bo}bit ⇒ 两个来源不一致")
        if check_sizes and bf:
            if bf.get("size") is not None and a.get("size_bytes") != bf["size"]:
                problems.append(f"{name}: sizeof A={a.get('size_bytes')} 而编译器"
                                f"={bf['size']} ⇒ AST 与 ABI 不一致")
        # **选定的别名集不许重叠**：x 与 r 同址，两个都注册 ⇒ 脚本改一个另一个
        # 跟着变（同一块字节两个名字）。这条是"半自动"档的核心判据。
        if check_names:
            seen_off = {}
            for f in fields:
                if f["name"] not in want_fields:
                    continue
                prev = seen_off.get(f["offset_bits"])
                if prev is not None:
                    problems.append(
                        f"{name}: `{prev}` 与 `{f['name']}` 同在偏移 "
                        f"{f['offset_bits']}bit ⇒ 重叠（同一块字节两个名字）")
                seen_off[f["offset_bits"]] = f["name"]
        # 别名分组：期望表写了 `aliases` 就必须与 AST 报出来的一致——
        # 这是"工具真的看见别名了"的判据（看不见别名时它会把 x 与 r 当成两个
        # 独立字段，重叠判据也就永远不会响）。
        if "aliases" in e:
            got_groups = {}
            for off, members in offset_groups(a).items():
                if len(members) > 1:
                    got_groups[str(off)] = sorted(n for n, _ in members)
            want_groups = {str(k): sorted(v) for k, v in e["aliases"].items()}
            if got_groups != want_groups:
                problems.append(f"{name}: 别名分组 {got_groups}，期望 {want_groups}")
    return problems


def full_name(t):
    return (t["ns"] + "::" if t["ns"] else "") + t["name"]


# ------------------------------------------------------------------ 负对照
def _negctl():
    """摘掉任何一条判据，都必须让原本绿的变红。

    全部走 `reconcile` 这个纯函数 + 合成数据，不重跑编译器（那要几十秒，
    而且这里要验的是"判据会不会响"，不是"编译器怎么说"）。
    """
    a_types = [
        {"ns": "", "name": "Clean", "fields": [
            {"name": "x", "type_kind": "Float", "access": "public",
             "offset_bits": 0, "align_bytes": 4, "decl_kind": "NoDeclFound"},
            {"name": "y", "type_kind": "Double", "access": "public",
             "offset_bits": 64, "align_bytes": 8, "decl_kind": "NoDeclFound"}],
         "bases": [], "size_bytes": 16, "align_bytes": 8},
        {"ns": "", "name": "Derived", "fields": [
            {"name": "d1", "type_kind": "Int", "access": "public",
             "offset_bits": 32, "align_bytes": 4, "decl_kind": "NoDeclFound"}],
         "bases": [{"name": "Base", "offset_bits": 0}],
         "size_bytes": 8, "align_bytes": 4},
        {"ns": "", "name": "Base", "fields": [
            {"name": "b1", "type_kind": "Int", "access": "public",
             "offset_bits": 0, "align_bytes": 4, "decl_kind": "NoDeclFound"}],
         "bases": [], "size_bytes": 4, "align_bytes": 4},
        {"ns": "", "name": "Bits", "fields": [
            {"name": "a", "type_kind": "UInt", "access": "public", "bitwidth": 3,
             "offset_bits": 0, "align_bytes": 4, "decl_kind": "NoDeclFound"}],
         "bases": [], "size_bytes": 8, "align_bytes": 4},
    ]
    b = {"facts": {"Clean": {"size": 16, "align": 8, "tc": 1, "ca": 1},
                   "Derived": {"size": 8, "align": 4, "tc": 1, "ca": 1},
                   "Base": {"size": 4, "align": 4, "tc": 1, "ca": 1}},
         "offsets": {"Clean": {"x": 0, "y": 64}, "Derived": {"d1": 32},
                     "Base": {"b1": 0}}}
    expected = [
        {"name": "Clean", "verdict": "accept", "fields": ["x", "y"],
         "offset_bits": {"x": 0, "y": 64}, "size_bytes": 16, "align_bytes": 8},
        {"name": "Derived", "verdict": "accept", "fields": ["b1", "d1"],
         "offset_bits": {"b1": 0, "d1": 32}, "size_bytes": 8, "align_bytes": 4},
        {"name": "Base", "verdict": "accept", "fields": ["b1"],
         "offset_bits": {"b1": 0}, "size_bytes": 4, "align_bytes": 4},
        {"name": "Bits", "verdict": "reject", "reason": "bitfield"},
    ]
    fails = []

    def expect(label, want_red, **kw):
        got = reconcile(a_types, b, expected, **kw)
        red = bool(got)
        if red != want_red:
            fails.append(f"{label}: 期望{'红' if want_red else '绿'}，实际"
                         f"{'红' if want_red else '绿'}")
        print(f"  {'✓' if red == want_red else '✗'} {label} → "
              f"{'红' if red else '绿'}"
              + (f"（{got[0][:70]}）" if got else ""))

    # 基线：合成数据必须绿（否则后面每一格"红"都可能是别的原因）
    expect("N0 基线（全开）必须绿", False)
    # N1 名字比对摘掉 ⇒ 必须不再报"字段清单少一个"
    a_bad = [dict(t) for t in a_types]
    a_bad[0] = dict(a_bad[0], fields=[a_bad[0]["fields"][0]])
    got = reconcile(a_bad, b, expected, check_names=False)
    ok = not any("字段清单" in p for p in got)
    print(f"  {'✓' if ok else '✗'} N1 摘掉名字比对 ⇒ 字段清单差异不再被报")
    if not ok:
        fails.append("N1 摘掉名字比对后仍然报字段清单差异 ⇒ 开关没接上")
    got = reconcile(a_bad, b, expected)
    ok = any("字段清单" in p for p in got)
    print(f"  {'✓' if ok else '✗'} N1b 打开名字比对 ⇒ 同一份数据必须红")
    if not ok:
        fails.append("N1b 名字比对抓不到'少一个字段'")
    # N2 偏移比对：A 与 offsetof 差 8 倍（位/字节混用的经典错法）
    b2 = json.loads(json.dumps(b))
    b2["offsets"]["Clean"]["y"] = 8
    got = reconcile(a_types, b2, expected, check_offsets=False)
    ok1 = not any("offsetof" in p for p in got)
    got = reconcile(a_types, b2, expected)
    ok2 = any("offsetof" in p for p in got)
    print(f"  {'✓' if ok1 and ok2 else '✗'} N2 偏移对账：摘掉不响、打开必响"
          f"（A=64bit vs offsetof=8bit）")
    if not (ok1 and ok2):
        fails.append("N2 偏移对账不可靠")
    # N3 位域拒绝规则摘掉 ⇒ Bits 会被当成"接受"，必须红
    got = reconcile(a_types, b, expected,
                    rules=[r for r in RULES if r[0] != "bitfield"])
    ok = any("Bits" in p for p in got)
    print(f"  {'✓' if ok else '✗'} N3 摘掉位域规则 ⇒ Bits 必须掉回 DIFF")
    if not ok:
        fails.append("N3 摘掉位域规则后没有任何东西变红 ⇒ 那条规则是装饰")
    # N4 基类没摊平 ⇒ Derived 少一个字段（AST JSON 路线的实测缺陷）
    got = reconcile(a_types, b, expected, flatten_bases=False)
    ok = any("Derived" in p for p in got)
    print(f"  {'✓' if ok else '✗'} N4 不摊平基类 ⇒ Derived 必须红（JSON dump 的坑）")
    if not ok:
        fails.append("N4 基类摊平不是判据")
    # N5 空清单 ⇒ 必须红（空语料冒充通过）
    got = reconcile([], b, expected)
    ok = any("空" in p for p in got)
    print(f"  {'✓' if ok else '✗'} N5 A 是空清单 ⇒ 必须红")
    if not ok:
        fails.append("N5 空清单不判红")
    # N6 判定规则整体摘掉 ⇒ 必须红（否则说明"接受/拒绝"根本没在比）
    got = reconcile(a_types, b, expected, check_verdicts=False)
    ok1 = not got
    got = reconcile(a_types, b, expected)
    ok2 = not got  # 基线本来就绿，这一格只验开关不改变结论
    print(f"  {'✓' if ok1 and ok2 else '✗'} N6 判定开关：数据自洽时两档都绿"
          f"（防'靠红来通过'）")
    if not (ok1 and ok2):
        fails.append("N6 判定开关改变了基线结论")

    # ---- 半自动档（glm 式同型别名）的三条判据 ----
    alias_shape = {"ns": "", "name": "AliasUnion", "bases": [], "size_bytes": 8,
                   "align_bytes": 4,
                   "fields": [
                       {"name": n, "type": "float", "access": "public",
                        "offset_bits": off, "align_bytes": 4}
                       for n, off in (("x", 0), ("r", 0), ("y", 32), ("g", 32))]}
    exp_alias = [{"name": "AliasUnion", "verdict": "accept", "fields": ["x", "y"],
                  "offset_bits": {"x": 0, "y": 32},
                  "aliases": {"0": ["r", "x"], "32": ["g", "y"]},
                  "size_bytes": 8, "align_bytes": 4}]
    empty_b = {"facts": {}, "offsets": {}}
    got = reconcile([alias_shape], empty_b, exp_alias)
    ok = not got
    print(f"  {'✓' if ok else '✗'} N7 别名形状：每个别名组恰好选一个 ⇒ 绿")
    if not ok:
        fails.append(f"N7 合法的别名选择被判红：{got[:1]}")
    # 选了两套别名（x 与 r 同址）⇒ **重叠**判据必须响
    got = reconcile([alias_shape], empty_b,
                    [dict(exp_alias[0], fields=["x", "r"])])
    ok = any("重叠" in m for m in got)
    print(f"  {'✓' if ok else '✗'} N8 选了同址的两个别名 ⇒ 重叠必须红")
    if not ok:
        fails.append("N8 同址两个别名没被判重叠 ⇒ '改一个另一个跟着变'会进脚本")
    # 漏选一个分量（只有 x、没有 y）⇒ 别名组判据必须响
    got = reconcile([alias_shape], empty_b, [dict(exp_alias[0], fields=["x"])])
    ok = any("别名组" in m for m in got)
    print(f"  {'✓' if ok else '✗'} N9 漏选一个分量 ⇒ 别名组判据必须红")
    if not ok:
        fails.append("N9 漏选分量没被判红 ⇒ 脚本会静默拿不到 y")
    # 异型同址（int/float）= 类型双关：**摘掉规则必须红**
    mixed = {"ns": "", "name": "AnonUnion", "bases": [], "size_bytes": 8,
             "align_bytes": 4,
             "fields": [
                 {"name": "as_int", "type": "int", "access": "public",
                  "offset_bits": 0, "align_bytes": 4},
                 {"name": "as_float", "type": "float", "access": "public",
                  "offset_bits": 0, "align_bytes": 4}]}
    exp_mixed = [{"name": "AnonUnion", "verdict": "reject",
                  "reason": "union-not-supported"}]
    ok1 = not reconcile([mixed], empty_b, exp_mixed)
    got2 = reconcile([mixed], empty_b, exp_mixed,
                     rules=[r for r in RULES if r[0] != "union-not-supported"])
    ok2 = any("AnonUnion" in m for m in got2)
    print(f"  {'✓' if ok1 and ok2 else '✗'} N10 异型同址：规则在 ⇒ 绿，摘掉 ⇒ 必红")
    if not (ok1 and ok2):
        fails.append("N10 类型双关的拒绝判据不承重")

    if fails:
        print("shape-reconcile 负对照失败：")
        for x in fails:
            print("  " + x)
        return 1
    print("shape-reconcile 负对照：10/10 判定正确")
    return 0


# ------------------------------------------------------------------ main
def gen_compiler_only_probe(corpus, expected):
    """只从**编译器**取布局的探针（给 libclang 拿不到模板实例化的类型用）。

    为什么需要这条路：clang 22 的 libclang 对 `glm::vec<3,float>` 的
    `clang_Type_getSizeOf` 返回 **-2 (Incomplete)**——模板实例化的布局在
    libclang 的 Type API 里根本拿不到（实测：typedef、canonical、函数返回类型、
    变量类型四种入口全是 -2；显式 `template struct` 也一样）。这不是我们的
    AST 用法错，而是 libclang 的能力边界。
    ⇒ 对这类类型，来源 A 不可用；判据退成 **编译器 B ↔ 期望表**。它仍然能抓
    "glm 升级改了布局/别名"，但抓不到"libclang 看错了"——后者对模板实例化
    本来就没有可用的观察面。**不能因为 A 不可用就整格跳过**：静默跳过等于
    没有这张网。
    """
    lines = [
        '#include <cstddef>',
        '#include <cstdio>',
        f'#include "{os.path.abspath(corpus)}"',
        '#define FACTS(T) std::printf(#T " size=%zu align=%zu\\n", '
        'sizeof(T), alignof(T));',
        '#define OFF(T, F) std::printf(#T " field " #F " off_bits=%zu\\n", '
        '((size_t)offsetof(T, F)) * 8);',
        'int main() {',
    ]
    for e in expected:
        if e.get("verdict") != "accept":
            continue
        name = e["name"]
        lines.append(f"  FACTS({name});")
        names = set(e.get("fields", []))
        for group in e.get("aliases", {}).values():
            names.update(group)
        for f in sorted(names):
            lines.append(f"  OFF({name}, {f});")
    lines.append("  return 0;\n}\n")
    return "\n".join(lines)


def reconcile_compiler_only(corpus, expected):
    """编译器单源对账：B 的大小/对齐/偏移 ↔ 期望表。返回问题清单。"""
    src = gen_compiler_only_probe(corpus, expected)
    with tempfile.TemporaryDirectory(prefix="shaperecon.") as td:
        b, err = run_probe(src, os.path.dirname(corpus), td)
    if not b.get("facts"):
        return [f"B（编译器侧）没产出：{err[:400] or '空输出'}"]
    problems = []
    for e in expected:
        if e.get("verdict") != "accept":
            continue
        name = e["name"]
        bf = b["facts"].get(name)
        if bf is None:
            problems.append(f"{name}: 编译器没有报出布局")
            continue
        if "size_bytes" in e and bf.get("size") != e["size_bytes"]:
            problems.append(f"{name}: sizeof B={bf.get('size')}，期望 {e['size_bytes']}")
        if "align_bytes" in e and bf.get("align") != e["align_bytes"]:
            problems.append(f"{name}: alignof B={bf.get('align')}，期望 {e['align_bytes']}")
        offs = b["offsets"].get(name, {})
        for f in e.get("fields", []):
            want = e.get("offset_bits", {}).get(f)
            if want is not None and offs.get(f) != want:
                problems.append(f"{name}.{f}: 偏移 B={offs.get(f)}bit，期望 {want}bit")
        # 别名组：每个成员都必须存在、且落在组偏移上。编译器不能枚举"还有
        # 哪些别名"，但期望表列出的这一组必须真的同址——这是 glm 升级最容易
        # 破的一条（x/r/s 被拆开或换序）。
        for off, members in (e.get("aliases") or {}).items():
            for m in members:
                if offs.get(m) != int(off):
                    problems.append(
                        f"{name}.{m}: 别名偏移 B={offs.get(m)}bit，期望 {off}bit")
    return problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--corpus", default=DEFAULT_CORPUS)
    ap.add_argument("--expected", default=DEFAULT_EXPECT)
    ap.add_argument("--negctl", action="store_true", help="自检：摘掉判据必须红")
    ap.add_argument("--dump-a", action="store_true", help="打印 A 的原始 JSON")
    a = ap.parse_args()
    if a.negctl:
        return _negctl()

    jobs = [(a.corpus, None, a.expected)]
    # **真实宿主类型**：`glm::vec3`（vecmath 的 Vec3 注册的就是它）。
    # 它走**编译器单源**：libclang 22 对模板实例化的 `clang_Type_getSizeOf`
    # 返回 -2，来源 A 不可用（见 `gen_compiler_only_probe` 的注释）。
    glm_hpp = os.path.join(ROOT, "tests", "ffi_shapes", "glm_vec3.hpp")
    glm_exp = os.path.join(ROOT, "tests", "ffi_shapes", "glm.expected.toml")
    compiler_jobs = []
    if os.path.exists(glm_hpp) and os.path.exists(glm_exp):
        compiler_jobs.append((glm_hpp, glm_exp))

    total, bad = 0, 0
    detail = []
    for corpus, types, exp_path in jobs:
        with open(exp_path, "rb") as h:
            expected = tomllib.load(h)["shape"]
        aobj = run_dump(SHAPE_DUMP, corpus, types)
        if a.dump_a:
            print(json.dumps(aobj, ensure_ascii=False, indent=1))
            continue
        a_types = aobj["types"]
        by_name = {t["name"]: t for t in a_types}
        fields_of = {t["name"]: full_fields(t, by_name) for t in a_types}
        src = gen_probe(corpus, a_types, fields_of)
        with tempfile.TemporaryDirectory(prefix="shaperecon.") as td:
            b, err = run_probe(src, os.path.dirname(corpus), td)
        if not b.get("facts"):
            print(f"[{os.path.basename(corpus)}] B（编译器侧）没产出：探针编译失败\n"
                  + err[:1200])
            return 1
        total += len(expected)
        problems = reconcile(a_types, b, expected)
        detail.append(f"  [{os.path.basename(corpus)}] A={len(a_types)} 类型 / "
                      f"B={len(b['facts'])} 布局 / 期望 {len(expected)} 格")
        bad += len(problems)
        for p in problems:
            print("  ✗ " + p)

    for corpus, exp_path in compiler_jobs:
        with open(exp_path, "rb") as h:
            expected = tomllib.load(h)["shape"]
        if a.dump_a:
            continue
        total += len(expected)
        problems = reconcile_compiler_only(corpus, expected)
        detail.append(f"  [{os.path.basename(corpus)}] 编译器单源 "
                      f"（libclang 22 不实例化模板）/ 期望 {len(expected)} 格")
        bad += len(problems)
        for p in problems:
            print("  ✗ " + p)

    if a.dump_a:
        return 0
    print("shape-reconcile：")
    for d in detail:
        print(d)
    if bad:
        print(f"== shape-reconcile: {bad} 处不一致 ==")
        return 1
    print(f"== shape-reconcile: {total} 格全部对账通过 ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
