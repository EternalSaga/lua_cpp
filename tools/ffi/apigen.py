#!/usr/bin/env python3
"""apigen — 从 C++ 的 AST 生成**类型表注册代码**与 **Lua 注解 stub**。

用户的原话："看见硬字符串就头痛。" 这里要消掉的是两类手抄：

  1. `Aggregate<T>("T").Field<&T::x>().Field<&T::y>()...` —— 字段名与顺序。
     它们 100% 可从类型定义推出来，手抄只会抄错。
  2. Lua 侧的 `---@param x number` / `---@return Vec3` —— 参数名与类型。

**两个来源，职责不重叠**（这是本题最容易做错的地方）：

  * **语义**（脚本侧名字、arity、返回值、可失败、所有权、`has_context`）：
    运行时契约清单（`<producer> --dump-contract`，从注册表现场生成）。
    注册表是唯一真相源（ADR-0008/0015），生成器**不许**另造一份。
  * **参数名**：只能来自 AST（`tools/ffi/sig_dump.cpp`）。C++ 的函数指针
    类型里没有参数名，`__PRETTY_FUNCTION__` 也只有类型。手写一份名字表就是
    要消掉的那种硬字符串，而且会漂移。

两者一对账，漂移就在**跑脚本之前**响：清单里的 arity 与头文件的参数个数
（`has_context` 时扣掉第一个）不一致 ⇒ 红；清单里有的函数头文件里没有 ⇒ 红；
头文件里有的类型字段生成器不支持 ⇒ 红并给原因码。

**策略仍然在人手里**（工具只倒事实，不猜）：
  * 暴露哪些函数、Lua 侧叫什么 → 注册点 + `/// @lua <name>`；
  * 哪些类型不进生成物 → `/// @ffi skip`；
  * 用 `Aggregate` 还是 `Borrowable`/`Boxed`：当前生成器一律 `Aggregate`
    （≤16B 平凡聚合体）。需要别的所有权档时手写那一行——那是策略。

用法：

    # 生成类型表（默认头文件与输出见 DEFAULTS）
    python3 tools/ffi/apigen.py fields
    # 生成 Lua stub（要一个已构建的 producer 能 dump 清单）
    python3 tools/ffi/apigen.py stub
    # 闸里跑：两份都重新生成并逐字节比对
    python3 tools/ffi/apigen.py check
    # 工具自己的六格负对照
    python3 tools/ffi/apigen.py --negctl

`LUACPP_BUILD` 选构建目录（与 ffisigcheck/fficontract 同一约定）。
"""

import argparse
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
BUILD = os.path.abspath(os.environ.get("LUACPP_BUILD") or os.path.join(ROOT, "build"))

DEFAULTS = {
    "header": os.path.join(ROOT, "tests", "ffi_shapes", "api_types.hpp"),
    "fields": os.path.join(ROOT, "tests", "ffi_shapes",
                           "api_registration.gen.hpp"),
    "stub": os.path.join(ROOT, "tests", "m7", "api_stub.lua"),
    "producer": "generated_api",
}

GENERATED_BANNER = (
    "// 由 tools/ffi/apigen.py 从 C++ AST 生成；**不要手改**。\n"
    "// 来源：{header}\n"
    "// 重新生成：python3 tools/ffi/apigen.py fields\n"
    "//\n"
    "// 字段名与顺序来自 AST（tools/ffi/sig_dump.cpp）；闸里的 `apigen check`\n"
    "// 重新生成后逐字节比对，漂移即红。\n"
)

STUB_BANNER = (
    "-- 由 tools/ffi/apigen.py 生成；**不要手改**。\n"
    "-- 语义来自运行时契约清单（{producer} --dump-contract），\n"
    "-- 参数名来自 C++ AST（{header}）。重新生成：\n"
    "--   python3 tools/ffi/apigen.py stub\n"
    "-- 闸里的 `apigen check` 重新生成后逐字节比对，漂移即红。\n"
)


class GenError(Exception):
    pass


# ---------------------------------------------------------------- 数据来源
def run_json(cmd, what):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise GenError(f"{what} 失败（rc={r.returncode}）：\n{r.stdout}{r.stderr}")
    try:
        return json.loads(r.stdout)
    except json.JSONDecodeError as e:
        raise GenError(f"{what} 的输出不是 JSON：{e}\n{r.stdout[:400]}")


def load_sig(header):
    tool = os.path.join(BUILD, "sig_dump")
    if not os.path.exists(tool):
        # **缺工具判红，不跳过**：一张跑不了的网与不存在的网在输出上一模一样。
        raise GenError(
            f"找不到 {tool}（先构建 sig_dump；它需要 libclang）。"
            "缺 libclang 时 configure 不会失败，但这里必须响。")
    return run_json([tool, header], f"sig_dump {header}")


def load_manifest(producer, manifest):
    if manifest:
        with open(manifest, encoding="utf-8") as fh:
            return json.load(fh)
    exe = os.path.join(BUILD, producer)
    if not os.path.exists(exe):
        raise GenError(f"找不到 {exe}（先构建 {producer}）")
    return run_json([exe, "--dump-contract"], f"{producer} --dump-contract")


# ---------------------------------------------------------------- 类型表
def _base_type(spelling):
    """`ns::Vec3` / `const Vec3` / `Vec3 *` → `Vec3`；只为依赖排序用。"""
    s = spelling.strip()
    while s.startswith("const "):
        s = s[len("const "):]
    s = s.split("::")[-1]
    for suffix in (" *", "*", " &", "&"):
        if s.endswith(suffix):
            s = s[: -len(suffix)]
    return s.strip()


def gen_fields(sig, header):
    types = [t for t in sig.get("types", []) if not t.get("skip")]
    skipped = {t["name"] for t in sig.get("types", []) if t.get("skip")}
    if not types:
        raise GenError("语料里一个类型都没有 ⇒ 生成器在空转（空语料判红）")

    by_name = {}
    for t in types:
        if t["kind"] == "union":
            raise GenError(f"{t['name']}：union 不是 FFI 聚合体（ADR-0015）")
        if t["kind"] not in ("struct", "enum"):
            raise GenError(f"{t['name']}：不认识的类型种类 {t['kind']!r}")
        by_name[t["name"]] = t

    # 拓扑排序：字段类型若是另一个**要注册**的类型，必须先注册它
    # （`registered_id` 在注册期查不到就当场炸——所以顺序是承重的）。
    order, done, visiting = [], set(), set()

    def visit(t):
        n = t["name"]
        if n in done:
            return
        if n in visiting:
            raise GenError(f"类型依赖成环：{n}")
        visiting.add(n)
        for f in t.get("fields", []):
            if f["kind"] == "unsupported":
                raise GenError(
                    f"{n}.{f['name']}：不支持的字段类型 {f['type']!r}"
                    f"（原因：{f['why']}）")
            dep = _base_type(f["type"])
            if dep in skipped:
                raise GenError(
                    f"{n}.{f['name']} 依赖 {dep}，但 {dep} 被 `@ffi skip` 了")
            if dep in by_name and dep != n:
                visit(by_name[dep])
        visiting.discard(n)
        done.add(n)
        order.append(t)

    for t in sorted(types, key=lambda x: x["name"]):
        visit(t)

    lines = [GENERATED_BANNER.format(header=os.path.relpath(header, ROOT)),
             "#pragma once\n\n"
             "// 调用点必须已经 `import lua.embed;`（这里不带 include/import：\n"
             "// 否则每个使用它的 TU 都要重复一遍装配）。\n"
             "inline void register_generated_api(lua::embed::State& st) {"]
    for t in order:
        n = t["name"]
        if t["kind"] == "enum":
            lines.append(f'  st.Scalar<{n}>("{n}");')
            continue
        # 所有权档**由尺寸推出来**，不是猜的（ADR-0015 决策 3）：
        #   ≤16B ⇒ Aggregate（内联进 Value，零分配）
        #   >16B ⇒ Boxed（VM 持有一个 UData 拷贝，不可变）
        # 非平凡类型（有析构器/不可复制）会在生成物的 static_assert 上编不过——
        # 那是 Borrowable/Owned/Shared 的策略，工具不许猜，也不假装能猜。
        size = int(t.get("size", 0))
        if size <= 0:
            raise GenError(f"{n}：AST 拿不到 sizeof（前向声明或未实例化模板）")
        kind = "Aggregate" if size <= 16 else "Boxed"
        fields = t.get("fields", [])
        if not fields:
            lines.append(f'  st.{kind}<{n}>("{n}");')
            continue
        lines.append(f'  st.{kind}<{n}>("{n}")')
        chain = [f"      .Field<&{n}::{f['name']}>()" for f in fields]
        lines.append("\n".join(chain) + ";")
    lines.append("}\n")
    return "\n".join(lines)


# ---------------------------------------------------------------- Lua stub
# 契约清单的标签来自 `ffi::Label<T>`：四个原始值是**写死的**
# `int64` / `double` / `bool` / `string`（不是 Lua 的类型名），外部类型是短名，
# 借用带尾随 `&`。别照 Lua 的类型名去猜——那会把 `double` 漏成未知类型。
LUA_TYPE = {
    "int64": "number",
    "double": "number",
    "bool": "boolean",
    "string": "string",
}


# 契约清单里**字段**的 kind 是另一套名字（`FieldInfo::kind` →
# `integer/number/float/boolean/extern`），与 Label 的 `int64/double/bool/string`
# 不是一回事。两套都见过一次才不会把 `float` 当成未知类型。
LUA_FIELD_TYPE = {
    "integer": "number",
    "number": "number",
    "float": "number",
    "boolean": "boolean",
    "string": "string",
}


def lua_field_type(label):
    return LUA_FIELD_TYPE.get(label, label)


def lua_type(label):
    # 借用标签是 `Transform&`（Label<Borrowed<T>> 的形状）；脚本侧看到的是值。
    base = label[:-1] if label.endswith("&") else label
    return LUA_TYPE.get(base, base)


def gen_stub(sig, manifest, header, producer):
    fns = manifest.get("functions", [])
    if not fns:
        raise GenError("契约清单里一个 extern 都没有 ⇒ stub 会生成空文件"
                       "（空语料判红）")

    header_fns = {}
    for f in sig.get("functions", []):
        if f.get("skip"):
            continue
        name = f.get("lua") or f["name"]
        if name in header_fns:
            raise GenError(f"头文件里 {name} 有两条声明（`@lua` 撞名？）")
        header_fns[name] = f

    types = manifest.get("types", [])
    out = [STUB_BANNER.format(producer=producer,
                              header=os.path.relpath(header, ROOT)),
           "---@meta\n"]

    for t in types:
        name = t["name"]
        fields = t.get("fields", [])
        if fields:
            out.append(f"---@class {name}")
            for f in fields:
                # `extern` 字段的真名在 `type` 里（字段类型是已注册的外部类型）。
                label = f.get("type") if f["kind"] == "extern" else f["kind"]
                out.append(f"---@field {f['name']} {lua_field_type(label)}")
            out.append(f"local {name} = {{}}\n")
        else:
            # 标量/不透明句柄：没有字段可描述。
            out.append(f"---@class {name}\n")

    for f in fns:
        name = f["name"]
        hf = header_fns.get(name)
        if hf is None:
            raise GenError(
                f"清单里的 extern `{name}` 在头文件里找不到 ⇒ 参数名没有来源。"
                "要么补声明，要么用 `/// @lua {name}` 把它映射到某个 C++ 函数。")
        params = [p["name"] for p in hf.get("params", [])]
        if f.get("has_context"):
            if not params:
                raise GenError(
                    f"`{name}` 在清单里是 has_context，但头文件里的声明没有参数")
            params = params[1:]  # 第一个是宿主上下文，脚本面没有它
        if len(params) != f["arity"]:
            raise GenError(
                f"`{name}` 的 arity 对不上：清单 {f['arity']}，头文件 "
                f"{len(params)}（{'已' if f.get('has_context') else '未'}扣掉上下文）。"
                "这条对账是 stub 与注册点之间唯一的漂移判据。")
        if len(f["params"]) != f["arity"]:
            raise GenError(
                f"`{name}`：清单自相矛盾（arity={f['arity']}，params={len(f['params'])}）")

        for label, pname in zip(f["params"], params):
            out.append(f"---@param {pname} {lua_type(label)}")
        returns = f.get("returns", [])
        if f.get("may_fail"):
            # 失败是 `(nil, code)`；成功是值或 true（`Result<void,E>`）。
            if returns:
                out.append(f"---@return {lua_type(returns[0])}|nil value, "
                           f"{f.get('error') or 'integer'}|nil err")
            else:
                out.append(f"---@return true|nil ok, "
                           f"{f.get('error') or 'integer'}|nil err")
        elif returns:
            out.append(f"---@return {lua_type(returns[0])}")
        args = ", ".join(params)
        out.append(f"function {name}({args}) end\n")

    for m in manifest.get("methods", []):
        owner = m["owner"]
        params = [f"a{i}" for i in range(m["arity"])]
        for label, pname in zip(m["params"], params):
            out.append(f"---@param {pname} {lua_type(label)}")
        returns = m.get("returns", [])
        if m.get("may_fail"):
            if returns:
                out.append(f"---@return {lua_type(returns[0])}|nil value, "
                           f"{m.get('error') or 'integer'}|nil err")
            else:
                out.append(f"---@return true|nil ok, "
                           f"{m.get('error') or 'integer'}|nil err")
        elif returns:
            out.append(f"---@return {lua_type(returns[0])}")
        # 冒号方法：LuaLS 会隐式补 self
        out.append(f"function {owner}:{m['name']}({', '.join(params)}) end\n")

    return "\n".join(out)


# ---------------------------------------------------------------- check
def _diff(expected, actual, what):
    exp = expected.splitlines()
    act = actual.splitlines()
    for i in range(max(len(exp), len(act))):
        e = exp[i] if i < len(exp) else "<缺行>"
        a = act[i] if i < len(act) else "<多行>"
        if e != a:
            return (f"{what} 第 {i + 1} 行不一致：\n"
                    f"  仓库里：{e!r}\n  重新生成：{a!r}\n"
                    f"  修复：python3 tools/ffi/apigen.py "
                    f"{'fields' if what == '类型表' else 'stub'}")
    return f"{what} 长度不一致"


def check(args):
    sig = load_sig(args.header)
    failures = []

    fields = gen_fields(sig, args.header)
    try:
        with open(args.fields, encoding="utf-8") as fh:
            old = fh.read()
    except FileNotFoundError:
        old = None
    if old != fields:
        failures.append(_diff(old or "", fields, "类型表"))

    manifest = load_manifest(args.producer, args.manifest)
    stub = gen_stub(sig, manifest, args.header, args.producer)
    try:
        with open(args.stub, encoding="utf-8") as fh:
            old_stub = fh.read()
    except FileNotFoundError:
        old_stub = None
    if old_stub != stub:
        failures.append(_diff(old_stub or "", stub, "stub"))

    for f in failures:
        print("  ✗ " + f)
    if failures:
        return 1
    print(f"  ✓ 类型表与 stub 都与 AST/清单一致"
          f"（{len(manifest['functions'])} 个 extern）")
    return 0


# ---------------------------------------------------------------- 负对照
NEGCTL_SIG = {
    "functions": [
        {"name": "entity_value", "lua": "entity_of",
         "returns": "std::int64_t", "skip": False, "comment": "/// @lua entity_of",
         "params": [{"name": "e", "type": "Entity"}]},
        {"name": "bump_a", "lua": "bump_a", "returns": "std::int64_t",
         "skip": False, "comment": "",
         "params": [{"name": "c", "type": "ScriptContext &"}]},
    ],
    "types": [
        {"name": "Vec3", "kind": "struct", "skip": False, "size": 12,
         "pod": True, "comment": "",
         "fields": [{"name": "x", "type": "float", "kind": "float", "why": ""},
                    {"name": "y", "type": "float", "kind": "float", "why": ""}]},
    ],
}


def negctl():
    """六格：缺任何一格，上面的 ✓ 都只是"今天没响"。"""
    fails = []

    def expect(tag, want_error, fn):
        try:
            fn()
            got = None
        except GenError as e:
            got = str(e)
        ok = (got is not None) == want_error
        print(f"  {'✓' if ok else '✗'} {tag}"
              + ("" if ok else f"：实际 {'报 ' + got if got else '没报'}"))
        if not ok:
            fails.append(tag)

    import copy

    # N1 正确输入 ⇒ 不报（缺这一格，"什么都生成不出来"的实现也全绿）
    expect("N1 正确输入", False,
           lambda: gen_fields(NEGCTL_SIG, DEFAULTS["header"]))

    # N2 空语料 ⇒ 必须报（空语料与"没写检查"在输出上一模一样）
    empty = {"functions": [], "types": []}
    expect("N2 空语料", True, lambda: gen_fields(empty, DEFAULTS["header"]))

    # N3 不支持的字段 ⇒ 必须报，并带原因码（不是悄悄跳过）
    bad = copy.deepcopy(NEGCTL_SIG)
    bad["types"][0]["fields"].append(
        {"name": "ptr", "type": "void *", "kind": "unsupported", "why": "pointer"})
    expect("N3 不支持的字段", True,
           lambda: gen_fields(bad, DEFAULTS["header"]))

    # N4 被依赖的类型被 @ffi skip ⇒ 必须报（否则 registered_id 在运行期炸）
    dep = copy.deepcopy(NEGCTL_SIG)
    dep["types"][0]["fields"].append(
        {"name": "inner", "type": "Hidden", "kind": "extern", "why": ""})
    dep["types"].append({"name": "Hidden", "kind": "struct", "skip": True,
                         "size": 4, "pod": True, "comment": "", "fields": []})
    expect("N4 依赖被 skip 的类型", True,
           lambda: gen_fields(dep, DEFAULTS["header"]))

    def manifest():
        return {"functions": [
            {"name": "entity_of", "arity": 1, "params": ["Entity"],
             "returns": ["integer"], "may_fail": False, "error": "",
             "has_context": False, "invalidates_borrows": False},
            {"name": "bump_a", "arity": 0, "params": [],
             "returns": ["integer"], "may_fail": False, "error": "",
             "has_context": True, "invalidates_borrows": False},
        ], "types": []}

    # N5 `@lua` 映射被用上：生成的 stub 里必须是 entity_of，不能是 entity_value
    stub = gen_stub(NEGCTL_SIG, manifest(), DEFAULTS["header"], "generated_api")
    ok5 = "function entity_of(" in stub and "function entity_value(" not in stub
    print(f"  {'✓' if ok5 else '✗'} N5 @lua 映射"
          + ("" if ok5 else "：生成的 stub 里没有 entity_of"))
    if not ok5:
        fails.append("N5 @lua 映射")

    # N6 arity 对不上 ⇒ 必须报（stub 与注册点之间唯一的漂移判据）
    drift = manifest()
    drift["functions"][0]["arity"] = 2
    drift["functions"][0]["params"] = ["Entity", "integer"]
    expect("N6 arity 漂移", True,
           lambda: gen_stub(NEGCTL_SIG, drift, DEFAULTS["header"],
                            "generated_api"))

    # N7 真实输入（sig_dump 的 AST + 生产者的运行时清单）也要生成得出来。
    #   缺这一格，上面六格只证明"对合成数据有效"——清单 arity 被改坏时
    #   这个探针不会响，negctl 就少了一条真实链路上的判据。
    expect("N7 真实 AST + 清单", False,
           lambda: gen_stub(load_sig(DEFAULTS["header"]),
                            load_manifest(DEFAULTS["producer"], None),
                            DEFAULTS["header"], DEFAULTS["producer"]))

    # N8 写出目标的默认值：不给 --out 时落到**这一模式自己的目标文件**。
    #   修复前的现场（2026-11-17）：`--out` 的默认写死成 DEFAULTS[cmd]，于是
    #   `--stub /tmp/x.lua` 静默写回仓库默认路径（实测把 tests/m7/api_stub.lua
    #   覆盖了）。两半都要：默认跟随 --stub/--fields，且 --out 仍然覆盖。
    class _Args:
        def __init__(self, cmd, out=None, fields="/tmp/f.gen", stub="/tmp/s.lua"):
            self.cmd, self.out, self.fields, self.stub = cmd, out, fields, stub

    ok8 = (resolve_out(_Args("stub")) == "/tmp/s.lua"
           and resolve_out(_Args("fields")) == "/tmp/f.gen"
           and resolve_out(_Args("stub", out="/tmp/o")) == "/tmp/o")
    print(f"  {'✓' if ok8 else '✗'} N8 --out 默认跟 --stub/--fields"
          + ("" if ok8 else "：写出目标没跟随模式自己的参数"))
    if not ok8:
        fails.append("N8 --out 默认")

    if fails:
        print(f"== apigen 负对照：{len(fails)} 格不符 ==")
        return 1
    print("== apigen 负对照：8/8 判定正确 ==")
    return 0


# ---------------------------------------------------------------- main
def resolve_out(a):
    """生成模式的写出路径。

    `--out` 优先；否则落到**这一模式自己的目标文件**（`fields` → `--fields`，
    `stub` → `--stub`）——两者的默认值都是仓库里那份生成物。

    **为什么不给 `--out` 一个非空默认值**（2026-11-17 修的现场）：原来
    `--out` 的默认写死成 `DEFAULTS[cmd]`，于是 `--stub /tmp/x.lua` 这种最直觉的
    写法**静默写到仓库里的默认路径**（实测把 `tests/m7/api_stub.lua` 覆盖了），
    而 `--stub` 明明已经在同一个子命令里出现。现在 `--stub` 既是 `check` 的
    比对目标、也是 `stub` 模式的写出目标：同一个参数只有一个意思。
    """
    if a.out:
        return a.out
    return a.fields if a.cmd == "fields" else a.stub


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd")
    for name in ("fields", "stub", "check"):
        p = sub.add_parser(name)
        p.add_argument("--header", default=DEFAULTS["header"])
        p.add_argument("--fields", default=DEFAULTS["fields"])
        p.add_argument("--stub", default=DEFAULTS["stub"])
        p.add_argument("--producer", default=DEFAULTS["producer"])
        p.add_argument("--manifest", default=None,
                       help="契约清单 JSON；默认跑 <producer> --dump-contract")
        if name in ("fields", "stub"):
            p.add_argument("--out", default=None,
                           help="写到这个文件（默认 = --fields/--stub 给的那份；"
                                "'-' = stdout）")
    ap.add_argument("--negctl", action="store_true", help="工具自己的负对照")
    a = ap.parse_args()

    if a.negctl:
        return negctl()
    if a.cmd is None:
        ap.print_help()
        return 2
    try:
        if a.cmd == "fields":
            text = gen_fields(load_sig(a.header), a.header)
        elif a.cmd == "stub":
            text = gen_stub(load_sig(a.header),
                            load_manifest(a.producer, a.manifest),
                            a.header, a.producer)
        else:
            return check(a)
    except GenError as e:
        print(f"apigen: {e}", file=sys.stderr)
        return 1

    path = resolve_out(a)
    if path == "-":
        sys.stdout.write(text)
    else:
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(text)
        print(f"apigen: 写入 {os.path.relpath(path, ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
