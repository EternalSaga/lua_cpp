#!/usr/bin/env python3
"""netcheck — "有哪些网要跑" 这件事不许靠人记得。

**为什么要有它**：本仓库的测试面是"磁盘上的一堆可执行网"，而"跑哪些"此前写在
`build.sh` 里、写在文档里、写在我的记忆里。三处不一致时没有任何东西会响：
**新增一张网而没人跑它，与那张网不存在，在 CI 输出上一模一样。** 这是 AGENTS
§1.3 那类病的更前面一层——它连检查都没有，是"检查的清单"漏了。

## 清单从磁盘派生，不手抄

手抄的清单一定会腐化（§4 那三条写死的内存帽梯子是同一个病，而且方向不固定）。
所以网清单 = `tools/reftable/*diff.py` + `difftest.py` + `memcap.py`，
**减去一份被管着的排除表**：

  * 排除表里的每一项必须**被某张网 import**（共享库的定义），且**不在注册表里**。
    于是"把一张真网塞进排除表让它不被跑"会当场判红——没人 import 它。
    这条是排除表能存在的前提，否则它就是个后门。

判据四条：

  A 清单闭合   磁盘网 ↔ 配置层注册表（`testconfig.DEFAULTS["nets"]`）互相对得上；
               排除表被管着。**注册表读配置层，不在这里重解析 toml**——一份判据
               只许有一处实现（§4）。
  B 单测闭合   CMakeLists 里每个 `*_tests` 都在八网清单里，反向也成立。
  C 资产预检   refdir 有 `refrun`（锁种子的参考侧运行器）、testsdir **非空**、
               参考侧驱动在。**空语料必须判红**：实测 `lexdiff` 在空 `TESTSDIR`
               下全绿——那是最坏的一种假绿。
  D 复用       配置层自测（"判据不可配""脚手架门控"）归 `testconfig_selftest.py`，
               这里只调用。

`--negctl` 给 A/B/C 各造一个"机制缺席必挂"的现场。**没跑过负对照的判据等于没有
判据**，而这三条的失效模式全是"安静地少跑一张网"。
"""
from __future__ import annotations

import argparse

import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))

# 排除表：磁盘上叫 *diff.py 但**不是网**的东西。每一项都要被机器核（见
# `check_exclusions_are_libraries`），所以这张表不能用来藏网。
LIBRARIES = ("libdiff",)
# 额外两张不叫 *diff.py 的网（git:AGENTS.md §2 的差分网清单里有它们的位置）
EXTRA_NETS = ("difftest", "memcap")
UNIT_NETS = ("gc_tests", "str_tests", "num_tests", "lex_tests",
             "parse_tests", "dump_tests", "code_tests", "vm_tests",
             "data_tests", "data_bridge_tests")
# refdriver 在 .gitignore 里（其余是入库的静态二进制），所以 `build_ref.sh`
# 之后必须手工重建它——git:AGENTS.md §3 记着这个坑，这里把它变成机器检查。
REF_DRIVERS = ("refdriver", "strdriver", "parsedriver", "tokdump_ref",
               "floatdriver")


class Fail(Exception):
    pass


# ---------------------------------------------------------------- 清单
def nets_on_disk() -> list[str]:
    """磁盘上的网 = `*diff.py` + 两张额外的，减去排除表。"""
    out = {p.stem for p in HERE.glob("*diff.py")}
    out |= set(EXTRA_NETS)
    return sorted(out - set(LIBRARIES))


def importers_of(mod: str) -> list[str]:
    """`tools/reftable/` 里 import 了 `mod` 的文件（排除表靠它来管）。"""
    pat = re.compile(r"^\s*(?:from|import)\s+" + re.escape(mod) + r"\b", re.M)
    hits = []
    for p in sorted(HERE.glob("*.py")):
        if p.stem == mod:
            continue
        if pat.search(p.read_text(encoding="utf-8")):
            hits.append(p.stem)
    return hits


def check_exclusions_are_libraries(nets: list[str]) -> int:
    """排除表里的每一项必须真的是共享库。

    **这是这张表能存在的前提。** 不加这条，排除表就是"让某张网不被跑"的后门，
    而本文件立身要防的恰恰是"某张网没被跑而没人发现"。判据取"库的定义"：
    被至少一张网 import，且自己不在注册表里。
    """
    bad = []
    for lib in LIBRARIES:
        if not (HERE / f"{lib}.py").exists():
            bad.append(f"{lib}：文件不存在（排除表过期，删掉这一项）")
            continue
        users = [u for u in importers_of(lib) if u in nets]
        if not users:
            bad.append(f"{lib}：**没有任何网 import 它** ⇒ 它不是库。"
                       "把它塞进排除表等于让一张网永远不被跑")
    if bad:
        print("  ✗ 排除表不合法：")
        for b in bad:
            print(f"      {b}")
        raise Fail("排除表越权")
    users = [u for u in importers_of(LIBRARIES[0]) if u in nets] \
        if LIBRARIES else []
    print(f"  ✓ 排除表 {list(LIBRARIES)} 确为库（被 {len(users)} 张网 import）")
    return 0


def check_registry_closes(cfg, nets: list[str]) -> int:
    """磁盘网 ↔ 配置层注册表互相对得上。

    注册表读 `cfg`（即 `testconfig.DEFAULTS` 合并 toml 之后的结果），**不在这里
    重解析 toml**：那样就有两份"有哪些网"的实现，它们会漂移，而漂移的后果是检查
    本身在骗人（§4 的"一份判据只许有一处实现"）。

    "登记过"的判据是**参数在配置层里**，而不是"在 `nets.` 底下"：`memcap` 有自己的
    顶层段 `[memcap]`（它的帽梯子是推导值，形状与差分网不同）。要求它挤进
    `nets.` 只是把形式当判据。
    """
    reg = {k for k in cfg.get("nets") if k != "default"}
    top = set(cfg.values) - {"nets"}
    known = reg | top
    disk = set(nets)
    unreg = sorted(n for n in disk - known if n not in top)
    ghost = sorted(reg - disk)
    if unreg:
        print("  ✗ 磁盘上有、配置层里没有（⇒ 拿不到参数，跑起来才炸）：")
        for n in unreg:
            print(f"      {n}.py  缺 [nets.{n}]（或顶层段）")
    if ghost:
        print("  ✗ 配置层里有、磁盘上没有（配置在骗人）：")
        for n in ghost:
            print(f"      [nets.{n}] → tools/reftable/{n}.py 不存在")
    if unreg or ghost:
        raise Fail("注册表与磁盘不闭合")
    print(f"  ✓ {len(nets)} 张网与配置层闭合（{len(reg)} 张在 nets.*，"
          f"{len([n for n in disk if n in top])} 张有顶层段）")
    return 0


# ---------------------------------------------------------------- B
def check_unit_targets_close(cmake_text: str) -> int:
    # 探针目标统一经 `lua_probe(name src)` 登记（普通构建里它自己调
    # `add_executable`；插件构建里先建 `libprobe_<name>.so` 再建同名 shim）。
    # 只认 `add_executable(` 会把 lua_probe 之后的单测全判成"已不存在"。
    targets = set(
        re.findall(r"(?:add_executable|lua_probe)\(([A-Za-z0-9_]+)", cmake_text))
    tests = sorted(t for t in targets if t.endswith("_tests"))
    unrun = sorted(set(tests) - set(UNIT_NETS))
    stale = sorted(set(UNIT_NETS) - set(tests))
    if unrun:
        print(f"  ✗ CMake 里有 {len(unrun)} 个 *_tests 不在八网清单里"
              f"（⇒ 永远没人跑）：{unrun}")
    if stale:
        print(f"  ✗ 八网清单里的 {stale} 在 CMake 里已不存在（清单过期）")
    if unrun or stale:
        raise Fail("单测目标不闭合")
    print(f"  ✓ {len(tests)} 个单测目标 == 八网清单")
    return 0


# ---------------------------------------------------------------- C
def check_assets(cfg) -> int:
    """资产预检。**语料为空必须判红**——实测 lexdiff 在空 TESTSDIR 下全绿。"""
    ref, tests = cfg.refdir(), cfg.testsdir()
    bad = []
    if not ref.is_dir():
        bad.append(f"refdir 不存在：{ref}（bash tools/build_ref.sh）")
    else:
        # refrun 是**锁了 hash 种子**的参考侧运行器。用官方 CLI 跑参考会让
        # `pairs` 顺序与带洞表的 `#t` 每进程随机（git:AGENTS.md §3）⇒ 差分不可复现。
        if not (ref / "refrun").exists():
            bad.append(f"{ref}/refrun 缺（bash tools/build_ref.sh 产出）")
    if not tests.is_dir():
        bad.append(f"testsdir 不存在：{tests}（bash tools/fetch_tests.sh）")
    elif not any(tests.iterdir()):
        bad.append(f"testsdir 是**空目录**：{tests}"
                   " ⇒ 语料类网会全绿，那是假绿")
    for d in REF_DRIVERS:
        if not (HERE / d).exists():
            bad.append(f"参考侧驱动缺：tools/reftable/{d}"
                       "（refdriver 不入库，重建命令见 git:AGENTS.md §3）")
    if bad:
        print("  ✗ 资产预检失败：")
        for b in bad:
            print(f"      {b}")
        raise Fail("资产不齐")
    print(f"  ✓ refdir={ref}  testsdir={tests}"
          f"（{len(list(tests.iterdir()))} 项）  驱动 {len(REF_DRIVERS)} 个齐")
    return 0


# ---------------------------------------------------------------- D
def check_selftest_reused() -> int:
    """配置层自测必须**存在且被调用**，而不是在这里重写一遍。"""
    st = HERE / "testconfig_selftest.py"
    if not st.exists():
        raise Fail("testconfig_selftest.py 不在 ⇒ 判据边界没人守")
    r = subprocess.run([sys.executable, str(st)], capture_output=True,
                       text=True, timeout=600)
    if r.returncode != 0:
        print("  ✗ 配置层自测失败：")
        print("\n".join(r.stdout.strip().split("\n")[-12:]))
        raise Fail("selftest")
    print(f"  ✓ {r.stdout.strip().splitlines()[-1]}")
    return 0


# ---------------------------------------------------------------- 主
def run_all() -> int:
    import testconfig
    cfg = testconfig.load_config()
    rc = 0
    nets = nets_on_disk()
    steps = (
        ("A1 排除表被管着", lambda: check_exclusions_are_libraries(nets)),
        ("A2 清单闭合", lambda: check_registry_closes(cfg, nets)),
        ("B 单测目标闭合", lambda: check_unit_targets_close(
            (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"))),
        ("C 资产预检", lambda: check_assets(cfg)),
        ("D 配置层自测", check_selftest_reused),
    )
    for label, fn in steps:
        print(f"{label}:")
        try:
            fn()
        except Fail:
            rc = 1
        except Exception as e:                       # noqa: BLE001
            # 检查自己炸了也算失败：静默的"跳过"正是本文件要防的东西。
            print(f"  ✗ 检查本身炸了：{type(e).__name__}: {e}")
            rc = 1
    return rc


# ------------------------------------------------------------ 负对照
def negctl() -> int:
    """给 A/B/C 各造一个"机制缺席必挂"的现场。

    **不碰工作树**（git:AGENTS.md §5：跑别的网时也可能执行这条）——A 用内存里的清单
    与临时目录，C 用改过的 cfg 副本。
    """
    global LIBRARIES
    import testconfig
    cfg = testconfig.load_config()
    bad = 0

    def expect_fail(label, fn):
        nonlocal bad
        print(f"{label}:")
        try:
            fn()
            print("  ✗ 漏网了（这类缺陷会安静地少跑一张网）")
            bad += 1
        except Fail:
            print("  ✓ 抓到")
        except Exception as e:                       # noqa: BLE001
            print(f"  ✗ 检查炸了而不是判红：{type(e).__name__}: {e}")
            bad += 1

    real = nets_on_disk()
    # 直接往排除表里加一张**真网**：这是"让某张网永远不被跑"的那条路，也是
    # 排除表唯一可能被滥用的方式。
    keep = LIBRARIES
    LIBRARIES = keep + ("vmdiff",)
    expect_fail("A1 把真网 vmdiff 塞进排除表（没有任何网 import 它）",
                lambda: check_exclusions_are_libraries(nets_on_disk()))
    LIBRARIES = keep
    if nets_on_disk() != real:
        print("  ✗ 排除表改了却没影响清单 ⇒ nets_on_disk 没在读它")
        bad += 1

    expect_fail("A2 磁盘有张新网而注册表没有",
                lambda: check_registry_closes(cfg, real + ["brandnewdiff"]))
    expect_fail("A2' 注册表有条目而磁盘没有",
                lambda: check_registry_closes(cfg, real[1:]))

    expect_fail("B 造一个没人跑的单测目标",
                lambda: check_unit_targets_close(
                    "add_executable(gc_tests x)\nadd_executable(new_tests x)\n"))
    expect_fail("B' 八网清单里有个已删除的目标",
                lambda: check_unit_targets_close("\n".join(
                    f"add_executable({t} x)" for t in UNIT_NETS
                    if t != "vm_tests")))

    empty = Path(tempfile.mkdtemp(prefix="netcheck.empty."))
    real_tests = cfg.testsdir()

    def empty_testsdir():
        cfg.values["paths"]["testsdir"] = str(empty)
        try:
            check_assets(cfg)
        finally:
            cfg.values["paths"]["testsdir"] = str(real_tests)
    expect_fail("C 空 testsdir（实测 lexdiff 在这种目录上全绿）", empty_testsdir)

    noref_dir = Path(tempfile.mkdtemp(prefix="netcheck.noref."))
    real_ref = cfg.refdir()

    def check_without_refrun():
        # 变量名别叫 noref：内层的 `def noref()` 会把外层同名绑定改掉，于是
        # `str(noref)` 打出来的是**函数对象**而不是目录。上一版就是这么"抓到了"，
        # 但抓的理由是"路径字符串是垃圾"而不是"缺 refrun"——git:AGENTS.md §5：
        # 探针抓到了 ≠ 按登记的道理抓到了。
        cfg.values["paths"]["refdir"] = str(noref_dir)
        try:
            check_assets(cfg)
        finally:
            cfg.values["paths"]["refdir"] = str(real_ref)
    expect_fail("C' 缺 refrun（参考侧种子会退回每进程随机）",
                check_without_refrun)

    print("== netcheck 负对照:", "有失败 ==" if bad else "全部会响 ==")
    return 1 if bad else 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--negctl", action="store_true",
                    help="验这些判据自己会响（不碰工作树）")
    ap.add_argument("--nets", action="store_true",
                    help="只打印网清单（给 test.sh 用）")
    a = ap.parse_args()
    if a.nets:
        print("\n".join(nets_on_disk()))
        return 0
    if a.negctl:
        return negctl()
    rc = run_all()
    print("== netcheck:", "不通过 ==" if rc else "通过 ==")
    return rc


if __name__ == "__main__":
    sys.exit(main())
