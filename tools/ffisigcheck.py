#!/usr/bin/env python3
"""extern 签名的**编译期**闭合判据：不支持的类型必须编不过。

为什么单独一个工具（而不是塞进 ffi_host）：ffi_host 是"跑起来验语义"的宿主，
而这一条判据的成立形式是**编译失败**——它没有运行期。

**为什么必须有"必须编过"的那几格**（本仓的老规矩：正向判据要配"机制缺席必挂"
的负对照）：编译失败类测试天然容易造假。头文件路径写错、modmap 过期、模块名
拼错，都会让**所有**片段编译失败，于是"每个坏签名都被拦下"看起来全绿。所以
每个坏片段旁边都放一个**只差一个类型**的好片段：它必须编过。两者一起才说明
"拦下"是判据在起作用，而不是环境坏了。

**它读的是已构建的 `.pcm`，不是源码**——所以必须排在构建步骤之后跑，否则判据
是上一轮的。这条不是洁癖：第一次做负对照时我把 `is_supported_v` 的算术类型排除
整段摘掉，工具照样"全过"，因为模块没重建。加上"先 `cmake --build build --target
lua_core` 再跑"之后，摘掉判据立刻 7 格红。**一个不会因源码变红而变红的检查，
就是没有检查。**

踩过的现场（2026-11-02）：`is_supported_v` 原来只要求"平凡可复制 + 平凡可析构
+ ≤16B"，于是 `int`/`float`/`char`/裸指针全被当成合法**聚合体**放过编译期，
到运行期注册时才 abort（消息还是 mangled 的 `typeid=i`）。写 `int` 而不是
`int64_t` 恰是最容易犯的错，而 ADR-0015 说类型表生成器要从"签名闭合"出发。
"""

import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BUILD = os.environ.get("LUACPP_BUILD") or os.path.join(ROOT, "build")
# 普通构建里 ffi_host 是直接目标（CMakeFiles/ffi_host.dir）；插件工装里
# ffi_host.cpp 属于探针插件目标 lua_probe_ffi_host（shim 可执行文件本身只
# 编 tools/probe_host.cpp）。两棵树的 `.modmap` 都要能找到。
_MODMAP_CANDIDATES = (
    "CMakeFiles/ffi_host.dir/spikes/m7/ffi_host.cpp.o.modmap",
    "CMakeFiles/lua_probe_ffi_host.dir/spikes/m7/ffi_host.cpp.o.modmap",
)
MODMAP = next(
    (os.path.join(BUILD, p) for p in _MODMAP_CANDIDATES
     if os.path.exists(os.path.join(BUILD, p))),
    os.path.join(BUILD, _MODMAP_CANDIDATES[0]))
# 必须与构建 `.pcm` 的编译器一致（build.sh 传 `-DCMAKE_CXX_COMPILER=clang++`，即 PATH 上的
# clang++）。写死某个版本会随机器升级漂：22 会读不了 23 产出的 PCM，报 "module file uses a
# newer format"，看起来像签名判据红，其实编译器都不是同一套。
CXX = os.environ.get("CXX") or shutil.which("clang++") or "/usr/lib/llvm/22/bin/clang++"

PREAMBLE = """
#include <cstdint>
#include <string>
#include <string_view>
import lua.core;
import lua.obj;
import lua.state;
import lua.gc;
import lua.ffi;
using namespace lua;

enum class Col : std::uint8_t { red, green };        // 强类型标量
struct Agg { double x, y; };                          // 聚合体
"""

# (说明, 片段, 期望编过, 期望诊断子串)
CASES = [
    ("int64_t 进出（基线：必须编过）",
     "std::int64_t f(std::int64_t a) { return a; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, " "\"f\", &f); }",
     True, ""),
    ("int 参数（该拦：常见笔误，不是 int64_t）",
     "std::int64_t f(int a) { return a; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported argument type"),
    ("int 返回值（该拦）",
     "int f(std::int64_t a) { return static_cast<int>(a); }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported return type"),
    ("float（该拦：Lua 的 number 只有 double）",
     "float f(float a) { return a; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported argument type"),
    ("unsigned char（该拦：算术类型一律不进聚合体那一支）",
     "std::int64_t f(unsigned char a) { return a; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported argument type"),
    ("const char*（该拦：跨界的串是 string_view）",
     "std::int64_t f(const char* a) { return a[0]; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported argument type"),
    ("void*（该拦：裸指针不是借用）",
     "std::int64_t f(void* a) { return a != nullptr; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported argument type"),
    ("double + bool + string_view（基线：必须编过）",
     "bool f(double a, std::string_view b) { return a > b.size(); }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     True, ""),
    ("enum class 参数（基线：必须编过）",
     "std::int64_t f(Col c) { return static_cast<int>(c); }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     True, ""),
    ("聚合体进出（基线：必须编过）",
     "Agg f(Agg a) { return a; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     True, ""),
    ("Result<int64, 枚举> 返回（基线：必须编过）",
     "ffi::Result<std::int64_t, Col> f(std::int64_t a)\n"
     "  { return ffi::Result<std::int64_t, Col>::ok(a); }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     True, ""),
    ("Result<void, 枚举>（基线：必须编过）",
     "ffi::Result<void, Col> f() { return ffi::Result<void, Col>::ok(); }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     True, ""),
    ("Result 的错误载荷是 std::string（该拦：失败路径不许分配）",
     "ffi::Result<std::int64_t, std::string> f(std::int64_t a)\n"
     "  { return ffi::Result<std::int64_t, std::string>::ok(a); }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "的错误载荷必须是枚举"),
    ("Result 的值类型是 std::string（该拦：递归到普通判据）",
     "ffi::Result<std::string, Col> f(std::string a)\n"
     "  { return ffi::Result<std::string, Col>::ok(a); }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported return type"),
    ("Result 套 Result（该拦）",
     "using R = ffi::Result<std::int64_t, Col>;\n"
     "ffi::Result<R, Col> f(std::int64_t a) { return ffi::Result<R, Col>::ok(R::ok(a)); }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "Result 不能套 Result"),
    ("std::string（该拦：非平凡类型）",
     "std::string f(std::string a) { return a; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported argument type"),
    ("std::int64_t[4] 数组参数（该拦：退化成指针也不给）",
     "std::int64_t f(std::int64_t a[4]) { return a[0]; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported argument type"),
    # ---- extern 的宿主上下文（需求 B）----
    # 强类型那一档必须真的编得过；否则"上下文"这个功能只存在于文档里。
    ("带强类型上下文的 extern（基线：必须编过）",
     "struct Ctx { std::int64_t n = 0; };\n"
     "std::int64_t f(Ctx& c, std::int64_t a) { return c.n + a; }\n"
     "void use(state::VM& vm, Ctx& c) { ffi::Extern(vm, \"f\", c, &f); }",
     True, ""),
    ("void* 上下文的 extern（基线：必须编过）",
     "std::int64_t f(void* p, std::int64_t a)\n"
     "  { return static_cast<std::int64_t>(p != nullptr) + a; }\n"
     "void use(state::VM& vm, void* p) { ffi::Extern(vm, \"f\", p, &f); }",
     True, ""),
    ("无捕获 lambda + 强类型上下文（基线：必须编过，`+` 是承重的）",
     "struct Ctx { std::int64_t n = 0; };\n"
     "void use(state::VM& vm, Ctx& c) {\n"
     "  ffi::Extern(vm, \"f\", c, +[](Ctx& s, double x) -> std::int64_t\n"
     "    { return s.n + static_cast<std::int64_t>(x); });\n}",
     True, ""),
    # 这一格是上一格的反面：**上下文不能靠隐式转换混进脚本签名**。
    # 没有 supported_impl 里的引用拒绝，`Ctx&` 会被 decay 成 Ctx 而当成
    # "按值聚合体"放过编译期，运行期按值拷贝（注册能过，语义全错）。
    ("带上下文的函数按无上下文注册（该拦：Ctx& 会被 decay 成按值聚合体）",
     "struct Ctx { std::int64_t n = 0; };\n"
     "std::int64_t f(Ctx& c, std::int64_t a) { return c.n + a; }\n"
     "void use(state::VM& vm) { ffi::Extern(vm, \"f\", &f); }",
     False, "unsupported argument type"),
    ("无上下文的函数按带上下文注册（该拦：首参不是 C&）",
     "struct Ctx { std::int64_t n = 0; };\n"
     "std::int64_t f(std::int64_t a) { return a; }\n"
     "void use(state::VM& vm, Ctx& c) { ffi::Extern(vm, \"f\", c, &f); }",
     False, ""),
    # v1 的边界：成员函数指针不是函数指针（Itanium ABI 上 16B，带 vtable
    # 偏移与 this 调整）。要支持它得另开一档（模板值参数或 16B upvalue），
    # 在那一档出现之前，误用必须在编译期就被拦下，而不是"碰巧编得过"。
    ("成员函数指针按上下文注册（v1 该拦）",
     "struct Ctx { std::int64_t n = 0;\n"
     "  std::int64_t f(std::int64_t a) { return n + a; } };\n"
     "void use(state::VM& vm, Ctx& c) { ffi::Extern(vm, \"f\", c, &Ctx::f); }",
     False, ""),
]


def compile_one(src, tmp):
    path = os.path.join(tmp, "case.cpp")
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(src)
    if not os.path.exists(MODMAP):
        return None, f"找不到 modmap：{MODMAP}（先 cmake --build build）"
    cmd = [CXX, "-std=c++23", "-fsyntax-only", f"@{MODMAP}", path]
    # **cwd 必须是构建目录**：modmap 里的 pcm 路径是相对的。少了这一句所有片段
    # 都"编译失败"，于是每个坏签名都"被拦下"、全绿——正是文件头写的那种假绿，
    # 而它当场被四格"必须编过"的基线抓出来了（判据设计有效）。
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=BUILD)
    return r.returncode, r.stdout + r.stderr


def main():
    tmp = "/tmp/opencode/ffisigcheck"
    os.makedirs(tmp, exist_ok=True)
    fails = []
    n_ok = n_bad = 0
    for desc, body, expect_ok, needle in CASES:
        src = PREAMBLE + body + "\n"
        rc, out = compile_one(src, tmp)
        if rc is None:
            print(f"  ✗ {out}")
            return 2
        got_ok = rc == 0
        if got_ok != expect_ok:
            fails.append(
                f"{desc}：期望{'编过' if expect_ok else '编不过'}，"
                f"实得{'编过' if got_ok else '编不过'}")
            if not expect_ok:
                fails[-1] += "\n      " + out.strip().replace("\n", "\n      ")[:400]
        elif not expect_ok and needle and needle not in out:
            # 编不过还不够，还得是**这条判据**让它编不过：别的错误（拼写、
            # 模块缺失）也会红，那时判据其实没生效。
            fails.append(f"{desc}：编不过，但不是被签名判据拦的"
                         f"（诊断里没有 {needle!r}）\n      "
                         + out.strip().replace("\n", "\n      ")[:400])
        if got_ok == expect_ok:
            n_ok += 1
        else:
            n_bad += 1
    for f in fails:
        print(f"  ✗ {f}")
    if fails:
        print(f"== ffisigcheck: {n_bad} 格不符 ==")
        return 1
    print(f"== ffisigcheck: 全过（{n_ok} 格，含 "
          f"{sum(1 for c in CASES if c[2])} 格'必须编过'的负对照）==")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
