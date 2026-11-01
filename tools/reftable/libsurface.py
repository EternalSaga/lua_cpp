#!/usr/bin/env python3
"""列一张"标准库还差几个"的表：参考侧的注册面 vs 本侧的注册点。

**为什么不是凭记忆数**：参考每个库的对外名字散在 `luaL_Reg` 数组与
`lua_setfield` 两处，而 io/debug 还有一组挂在**元表**上的方法（file handle 的
read/write/close、metatable 的 `__gc`/`__close`），混在一起数会串。所以：

  * 参考侧：按 `static const luaL_Reg <名字>[] = {...}` 分块抽，块名决定它属于
    "库表"还是"元表方法"；再加显式 `lua_setfield(L, -2, "x")` 的常量。
  * 本侧：按**注册函数体**分域（`open_string` 里注册的才算 string 的），
    避免 `string.len` 被算成 `utf8.len` 这种跨库误判。

用法：python3 tools/reftable/libsurface.py [--ref DIR]
"""
import argparse
import os
import re
import sys

from testconfig import load_config, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))

# 参考侧：库 → (源文件, 属于"库表"的 luaL_Reg 数组名, 属于"元表方法"的数组名)
REF_LIBS = [
    ("base",      "lbaselib.c",  ["base_funcs"],              []),
    ("coroutine", "lcorolib.c",  ["coroutinefuncs"],           []),
    ("string",    "lstrlib.c",   ["strlib"],                   []),
    ("table",     "ltablib.c",   ["tablib"],                   []),
    ("math",      "lmathlib.c",  ["mathlib"],                  []),
    ("utf8",      "lutf8lib.c",  ["utf8lib"],                  []),
    ("io",        "liolib.c",    ["files", "iolib"],           ["iomethods"]),
    ("os",        "loslib.c",    ["oslib"],                    []),
    ("debug",     "ldblib.c",    ["base_funcs", "dbg_funcs"],  ["debugmetafuncs"]),
    ("package",   "loadlib.c",   ["pkglib", "ll_funcs"],       []),
]
# 本侧：库 → 注册它的函数体名（在 lua.libs.impl.cpp / lua.vm.cppm 里）
OUR_SCOPES = {
    # base 的注册体在 open_base（第八批把 open() 拆成逐库入口时，这里跟着搬；
    # 指错的话 base 会显示 3/24——脚本自己不会报错，只会安静地少算）
    "base":      [("src/lib/lua.libs.impl.cpp", "open_base"),
                  ("src/vm/lua.vm.cppm", "register_base_stub")],
    "coroutine": [("src/vm/lua.vm.cppm", "register_coroutine_lib")],
    "string":    [("src/lib/lua.libs.impl.cpp", "open_string")],
    "table":     [("src/lib/lua.libs.impl.cpp", "open_table")],
    "math":      [("src/lib/lua.libs.impl.cpp", "open_math")],
    "utf8":      [("src/lib/lua.libs.impl.cpp", "open_utf8")],
    "io":        [("src/lib/lua.libs.impl.cpp", "open_io"),
                  ("src/lib/lua.libs.impl.cpp", "create_meta")],
    "os":        [("src/lib/lua.libs.impl.cpp", "open_os")],
    "debug":     [("src/lib/lua.libs.impl.cpp", "open_debug")],
    "package":   [("src/lib/lua.libs.impl.cpp", "open_package")],
}
NAME_RE = re.compile(r'"([A-Za-z_][A-Za-z_0-9]*)"')


def reg_array(src: str, name: str) -> list:
    """抽 `static const luaL_Reg <name>[] = { ... };` 里的第一个字符串字段。"""
    m = re.search(r"luaL_Reg\s+%s\[\]\s*=\s*\{(.*?)\n\};" % re.escape(name),
                  src, re.S)
    if not m:
        return []
    out = []
    for line in m.group(1).split("\n"):
        line = line.strip()
        if not line.startswith('{"'):
            continue
        n = NAME_RE.search(line)
        if n and "NULL" not in line.split(",")[1:2] and "/*" not in line:
            out.append(n.group(1))
    return out


def our_names(path: str, func: str) -> set:
    """本侧某个 open_* 函数体里注册的名字（按大括号配平取函数体）。"""
    full = os.path.join(ROOT, path)
    if not os.path.exists(full):
        return set()
    src = open(full, encoding="utf-8").read()
    m = re.search(r"\b(?:inline )?void %s\s*\([^)]*\)\s*\{" % re.escape(func), src)
    if not m:
        return set()
    i, depth = m.end() - 1, 0
    while i < len(src):
        depth += src[i].count("{") - src[i].count("}")
        if depth == 0:
            break
        i += 1
    body = src[m.end():i]
    out = set()
    for g in re.findall(r'reg\w*\(\s*"([^"]+)"', body):
        out.add(g)
    # 常量与元表钩子在本侧是 `set_str(vm, &k, "_VERSION")` + t_set 的形状
    for g in re.findall(r'set_str\(\s*vm\s*,\s*&\w+\s*,\s*"([^"]+)"', body):
        out.add(g)
    # 注册体的形状不止 set_field/set_const：package 的 path/cpath 走 set_path
    # （环境变量 + 默认值那套），所以这里匹配**任何** `set_xxx(vm, 表, "名字"`。
    # 波 1-B 实测：只认 set_field/set_const 时 package 显示 6/9，把已经实现的
    # path/cpath/require 算成缺的——记分板少算和不算一样是撒谎。
    for g in re.findall(r'\bset_\w+\(\s*vm\s*,\s*\w+\s*,\s*"([^"]+)"', body):
        out.add(g)
    # 成员形式的 vm.set_str(&k, "name")（open_package 注册 require 用它）
    for g in re.findall(r'vm\.set_str\(\s*&\w+\s*,\s*"([^"]+)"', body):
        out.add(g)
    # alias_flat(vm, "coroutine", {"create", "status", ...})：一串名字打包注册
    for g in re.findall(r'alias_flat\(\s*vm\s*,\s*"[^"]+"\s*,\s*\{([^}]*)\}',
                        body, re.S):
        out |= set(NAME_RE.findall(g))
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", default="")
    ap.add_argument("--json", action="store_true",
                    help="给 gapcheck.py 用：{库: [缺的名字]} 的 JSON，不打印表")
    argv, opts = split_config_args(sys.argv[1:])
    cfg = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(cfg)
        return 0
    a = ap.parse_args(argv)
    # --ref 仍在最上层；没给就走配置（配置的 refdir 空时再退回指针文件）
    refdir = a.ref or str(cfg.refdir())
    srcdir = os.path.join(refdir, "src")
    if not os.path.isdir(srcdir):
        print(f"找不到参考源码 {srcdir}（先 bash tools/build_ref.sh）")
        return 2
    td = tm = 0
    result = {}
    if not a.json:
        print(f"{'库':10s} {'库表':>10s}  {'元表方法':>8s}   缺的")
        print("-" * 78)
    for lib, file_, _arrays, _metas in REF_LIBS:
        src = open(os.path.join(srcdir, file_), encoding="utf-8",
                   errors="replace").read()
        # **剥掉 compat 块**：math 的 atan2/pow/log10/cosh/sinh/tanh 在 5.5 要
        # LUA_COMPAT_MATHLIB 才有，算进"缺的"就是虚账（实测 math.pow 报
        # "attempt to call a nil value"）
        src = re.sub(r"#if[^\n]*COMPAT[^\n]*\n.*?#endif", "", src, flags=re.S)
        # **数组名自动发现**（猜名字会静默漏整张表：第一版把 coroutine/os 猜成
        # 不存在的名字，直接显示 0/0，看着像"做完了"）
        arrays = re.findall(r"luaL_Reg\s+(\w+)\[\]\s*=", src)
        metas = [a for a in arrays
                 if re.search(r"method|metafunc|metatable|^(meth|metameth)$",
                              a, re.I)]
        arrays = [a for a in arrays if a not in metas]
        want = []
        for arr in arrays:
            for n in reg_array(src, arr):
                if n not in want:
                    want.append(n)
        # **参考侧一个注册数组都没抓到 ⇒ 这张表在骗人**（0/0 看着像"做完了"）。
        # 第一版就是因为猜错数组名踩过这个（coroutine/os 显示 0/0）。
        if not want and not a.json:
            print(f"!! {lib}: 在 {file_} 里没找到任何 luaL_Reg 注册数组 ⇒ "
                  f"这一行不可信（0/0 不等于做完了）")
        # 常量（lua_setfield）只算库表侧，且**只认 luaopen_* 函数体里的**：
        # 全文扫会把函数体内部的表字段当成库函数——实测 debug 因此多算两个
        # （db_getinfo 里的 "source"、hooktable 的 "__mode"），永远到不了满分，
        # 还会让 gapcheck 去要两条根本不存在的口子。**多算与少算一样是撒谎。**
        consts = []
        for m in re.finditer(r"luaopen_\w+\s*\([^)]*\)\s*\{(.*?)\n\}", src, re.S):
            for n in re.findall(r'lua_setfield\(L, -2, "([^"]+)"\)', m.group(1)):
                if n not in want and n not in consts:
                    consts.append(n)
        ours = set()
        for path, func in OUR_SCOPES[lib]:
            ours |= our_names(path, func)
        lib_names = want + consts
        done = [n for n in lib_names if n in ours]
        miss = [n for n in lib_names if n not in ours]
        meta_names = []
        for arr in metas:
            meta_names += [n for n in reg_array(src, arr) if n not in meta_names]
        meta_done = sum(1 for n in meta_names if n in ours)
        td += len(done); tm += len(lib_names)
        mark = "".join("✓" if n in ours else "·" for n in lib_names)
        if a.json:
            result[lib] = {"missing": miss, "total": len(lib_names)}
        metatxt = (f"   元表 {meta_done}/{len(meta_names)}" if meta_names else "")
        if not a.json:  # --json 时连表行都不打，保证 stdout 是纯 JSON
            print(f"{lib:10s} {len(done):3d}/{len(lib_names):<3d} {mark}{metatxt}  "
                  f"{'—' if not miss else ', '.join(miss[:9])}"
                  f"{' …' if len(miss) > 9 else ''}")
    if a.json:
        import json
        json.dump(result, sys.stdout, ensure_ascii=False)
        return 0
    print("-" * 78)
    print(f"合计 {td}/{tm}（不含 io 文件句柄方法与 debug 的 getmetatable 之类别名）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
