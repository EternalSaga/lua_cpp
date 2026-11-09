#!/usr/bin/env python3
"""宿主侧代码只许碰**窄接口** `lua.embed`（ADR-0015 决策 11）。

为什么需要机器判据而不是注释：把 `VM` 递给宿主的理由永远现成（"就这一处"、
"这是测试"），而每一次递出去都在悄悄扩大 ABI 面与错误通道的可达性。实测过
两种"看着能拦住"的做法都拦不住：

* **private + friend**：跨模块 friend **不给授权**（声明附到 lua.state、定义附到
  lua.ltm，clang 按两个实体做访问检查），而且**对跨模块重复声明不报任何诊断**
  ——写了 friend、看着像对、实际没拦住。
* **只靠约定**：`detail::` 在 C++ 里拦不住任何人。

所以判据落在**目录**上：宿主侧的 .cpp 里出现内部模块或内部名字就判红。C++ 的
访问控制不是目录感知的，而"哪些文件是宿主写的"恰好是目录能回答的问题。

**这个检查自己也有负对照**（`--negctl`，默认跑）：
① 一个违规的片段**必须**被判红——否则规则可能压根没生效（正则写错、路径没匹配、
   文件列表为空都会"全绿"）；
② 一个合规的片段**必须**不被判红——否则"见谁杀谁"也算通过，而它会在有人真需要
   加宿主示例时把这条路堵死；
③ **真实目录里必须扫得到宿主文件**。①② 只验 `check_file`，验不到 `scan` 的
   目录清单——`HOST_DIRS` 写错、目录改名、后缀过滤写死，都会让它扫到 0 个文件
   然后"全过"。**一个什么都没扫的检查器是满分选手。**
"""

import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# 宿主侧目录（相对仓库根）。新增加宿主示例的地方就往这里添。
HOST_DIRS = ["spikes"]
# 允许 import 的模块：只有窄接口。lua.embed 自己 `export import lua.ffi`，
# 所以宿主的类型词汇表（Borrowed/Attrs/TypeBuilder）跟着进来，而 `state::VM`
# 不会——它在 lua.state 里，embed 只是 import，不导出。
ALLOWED_IMPORTS = {"lua.embed"}
# 内部名字。宁可少而准：每条都要能说出"宿主碰它会发生什么"。
FORBIDDEN = [
    (r"\bimport\s+lua\.(?!embed)\w+", "import 了内部模块（宿主只许 lua.embed）"),
    (r"\bstate::VM\b", "拿到 VM 就能走异常通道：Raise 会上宿主的栈"),
    (r"\bvm\.cis\s*\(", "读解释器内部帧表"),
    (r"\bvm\.cur\b", "读线程内部状态"),
    (r"\bgc::Collector\b", "收集器由 embed::State 拥有"),
    (r"\bload::(open|load_main|set_cfn)\b", "装配是 embed::State 的事"),
    (r"\bparse::Parser\b", "解析是 embed::State::run 的事"),
    (r"\bffi::(Extern|Scalar|Aggregate|Borrowable)\s*[<(]",
     "注册走 embed::State 的成员（直接调要 VM 引用）"),
]
# 豁免必须在**文件里**声明，检查会把豁免项打出来——豁免不许静默。
EXEMPT = re.compile(r"//\s*hostsurface:\s*exempt\s*[—-]?\s*(.*)")


def check_file(path):
    """返回违规列表 [(行号, 说明, 原文)]。"""
    with open(path, encoding="utf-8") as fh:
        text = fh.read()
    if EXEMPT.search(text):
        return None            # None = 豁免（调用方负责打印）
    out = []
    for i, line in enumerate(text.split("\n"), 1):
        stripped = line.strip()
        if stripped.startswith("//") or stripped.startswith("*"):
            continue           # 注释里提到内部名字是允许的（常常正是在解释规则）
        for pat, why in FORBIDDEN:
            if re.search(pat, line):
                out.append((i, why, stripped[:88]))
    return out


def scan(root=ROOT):
    """扫全部宿主侧目录，返回 (违规列表, 豁免文件列表, 扫到的全部文件)。

    第三个返回值是**扫到的清单**而不是个数：负对照要查"验收程序在不在里面"，
    个数答不了这个问题（而"干净文件既不在违规也不在豁免里"，拿那两个列表
    推也会推错——第一版就是这么误报的）。
    """
    bad, exempt, files = [], [], []
    for d in HOST_DIRS:
        base = os.path.join(root, d)
        if not os.path.isdir(base):
            continue
        # **循环变量不能叫 files**：那会把上面的累加器覆盖成 os.walk 的
        # 最后一批文件名，scan() 于是只返回一个目录的内容。这个 bug 在
        # 目录项顺序恰好以 m7 结尾的树上一直是绿的（worktree 的新 inode
        # 顺序把它翻了出来）——正是负对照③要防的"扫了个寂寞"。
        for dirpath, _dirs, fnames in os.walk(base):
            for fn in sorted(fnames):
                if not fn.endswith((".cpp", ".cc", ".cppm")):
                    continue
                p = os.path.join(dirpath, fn)
                r = check_file(p)
                rel = os.path.relpath(p, root)
                files.append(rel)
                if r is None:
                    exempt.append(rel)
                elif r:
                    bad.append((rel, r))
    return bad, exempt, files


CLEAN_FIXTURE = """\
import lua.embed;
static void use(lua::embed::State& st) { st.Extern("f", &f); }
// 注释里写 state::VM 不算违规：规则正是在解释为什么不能用它。
"""
DIRTY_FIXTURES = [
    ("import lua.state;", r"\bimport\s+lua\.(?!embed)\w+"),
    ("static state::VM* g;", r"\bstate::VM\b"),
    ("  auto x = vm.cis().size();", r"\bvm\.cis\s*\("),
    ("  ffi::Extern(vm, \"f\", &f);", r"\bffi::(Extern|Scalar)\b"),
]


def negctl():
    """两条：违规必须响、合规必须不响。少了任一条，正判据都可能是假的。"""
    import tempfile
    fails = []
    with tempfile.TemporaryDirectory() as td:
        # ① 合规片段必须不被判红（否则"见谁杀谁"也算通过）
        clean = os.path.join(td, "clean.cpp")
        with open(clean, "w", encoding="utf-8") as fh:
            fh.write(CLEAN_FIXTURE)
        if check_file(clean):
            fails.append("负对照①：合规的宿主片段被判红 ⇒ 规则过宽，"
                         "以后没人加得进宿主示例")
        else:
            print("  ✓ 负对照①：合规片段不响（规则不是见谁杀谁）")
        # ② 每个违规片段必须各自被抓住（一条正则漏了不会被别的掩盖）
        for j, (line, _pat) in enumerate(DIRTY_FIXTURES):
            dirty = os.path.join(td, f"dirty{j}.cpp")
            with open(dirty, "w", encoding="utf-8") as fh:
                fh.write(f"#include <cstdint>\n{line}\n")
            hits = check_file(dirty)
            if not hits:
                fails.append(f"负对照②：违规片段 {line!r} 没被判红 ⇒ "
                             "那条规则是死的（正则/路径/文件列表空）")
            else:
                print(f"  ✓ 负对照②：{line.strip()!r} 被判红"
                      f"（{hits[0][1][:26]}…）")
    # ③ 真实目录扫得到东西（否则"全过"= 什么都没扫）
    _bad, _exempt, files = scan()
    if len(files) < 3:
        fails.append(f"负对照③：只扫到 {len(files)} 个宿主侧文件 ⇒ HOST_DIRS "
                     "或后缀过滤失效，'全过'是空的")
    elif "spikes/m7/ffi_host.cpp" not in files:
        fails.append("负对照③：宿主验收程序没被扫到 ⇒ 它不在 HOST_DIRS 覆盖"
                     "范围内，对它来说这条规则等于不存在")
    else:
        print(f"  ✓ 负对照③：真实目录扫到 {len(files)} 个宿主侧文件（含验收程序）")
    return fails


def main():
    argv = sys.argv[1:]
    only_negctl = "--negctl" in argv
    fails = negctl()
    if fails:
        for f in fails:
            print(f"  ✗ {f}")
        print("== hostsurface: 负对照失败 ==")
        return 1
    if only_negctl:
        print("== hostsurface: 负对照全过 ==")
        return 0
    bad, exempt, files = scan()
    n = len(files)
    for rel, hits in bad:
        for line, why, src in hits:
            print(f"  ✗ {rel}:{line}: {why}\n      {src}")
    if exempt:
        print(f"  豁免（文件里声明了理由）：{' '.join(exempt)}")
    if bad:
        print(f"== hostsurface: {len(bad)} 个文件越界（扫了 {n} 个）==")
        return 1
    print(f"== hostsurface: 全过（{n} 个宿主侧文件只碰窄接口，"
          f"{len(exempt)} 个已声明豁免）==")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
