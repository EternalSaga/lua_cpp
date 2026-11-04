#!/usr/bin/env python3
"""债-P4 的称量台：**一次只摘一项**，数机器指令。

为什么用消融而不是剖析器归因：`instructions:u` 有 skid（样本会漂到后面的指令上），
这台 AMD 又不支持 `instructions:pp`；而 `perf annotate` 在这台机器上按"局部周期"
归一化（单样本行显示成 100%）、`perf report --sort=srcline` 会把内联行归错
（实测把 42% 记到空循环里不可能执行的 `hook::mask_string` 头上）。
**指令条数是确定性的**：摘掉一项看它掉多少，比任何归因都硬。

量的是同一条纯分发骨架：`for i = 1, 4e7 do end`（每次迭代恰好 1 条 FORLOOP ——
用步长 1 的计数钩子数准，见 instr_audit.py 的说明）。启动常数**每个变体自己
现量**（同一二进制跑一个几乎什么都不做的程序），不写死：锚在常量上的判据
一定会失效。

**两道护栏，缺一条这个工具就会骗人**：
1. 锚点必须**恰好出现一次**，否则报错 —— 静默跳过会把"没摘成功"读成"摘了没用"。
2. 骨架必须**真的跑完**（检查输出里的哨兵）—— 消融很容易把程序改成"提前报错
   退出"，那时长得很像"省了 100% 的指令"。实测抓到两个这样的退化项。

**这些变体全部语义错误，只用来称重量级，一个都不许落地。**

用法: python3 tools/perf/ablate.py [--only=名字] [--jobs=4]
"""
import argparse
import concurrent.futures
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
WORK = pathlib.Path("/tmp/opencode/ablate")
SKELETON = "/tmp/opencode/perf/opcode/skel4.lua"
NIL = "/tmp/opencode/perf/opcode/_nil.lua"
ITERS = 40_000_000
REF_PER_BYTECODE = 29.0
SENTINEL = "RAN-40"  # 骨架跑完才会打
VM = "src/vm/lua.vm.cppm"

# 循环头：每条字节码都要过的 5 个检查。它们**全都是"极少为真"**的，
# 所以每一项单独摘掉都省，合起来才是"折成一个标志"这个改造的上限。
CHECKS = {
    "gc-flags": (
        "    if ((vm.gc_.stress() || vm.gc_.inv_check_on()) && !vm.gc_.stopped()) {",
        "    if (false) {",
        "循环头的 GC 三标志 stress()/inv_check_on()/stopped()"),
    "pending": (
        "    if (vm.pending().has_value()) {",
        "    if (false) {",
        "循环头的 pending().has_value()（值驱动展开状态机入口）"),
    "interrupt": (
        "      if (vm.interrupt_requested.load(std::memory_order_relaxed)) {",
        "      if (false) {",
        "每轮的中断原子读（Ctrl-C 检查点）"),
    "yield-pc": (
        "    if (ci.yield_pc >= 0) {",
        "    if (false) {",
        "每轮的 ci.yield_pc >= 0（resume 后补做 finish_op）"),
    "close-level": (
        "    if (ci.close_level >= 0) {  // M5c-2 Stage 3：重入卡在关闭中的帧",
        "    if (false) {  // M5c-2 Stage 3：重入卡在关闭中的帧",
        "每轮的 ci.close_level >= 0（<close> 续关重入）"),
}

# 交叉验证：多项**一起**摘。它们不可加（摘掉一个之后编译器能顺手剪掉别的），
# 所以"合起来值多少"必须单独称。
EXTRA = [
    ("loophead-all", [(old, new) for old, new, _ in CHECKS.values()],
     "循环头 5 个检查**一起**摘（看它们是否重叠）"),
    # 按"改造风险"分组称，不是按功能称：
    #   低频组 = 只在控制流转移处检查就够了（参考也是这么干的：它的 trap 只在
    #            跳转/Protect 处刷新）。**不需要新增任何置位点。**
    #   合并组 = 两个">= 0 就处理"的整数，可以折成一次分支。也**不新增置位点**。
    #   pending 单独一组：它只能靠置位点，是最贵的那类改法。
    ("rare-only", [(CHECKS[k][0], CHECKS[k][1]) for k in ("gc-flags", "interrupt")],
     "低频组：GC 三标志 + 中断原子读（可只在控制流转移处查）"),
    ("mergeable", [(CHECKS[k][0], CHECKS[k][1]) for k in ("close-level", "yield-pc")],
     "合并组：close_level + yield_pc（两个「>= 0 就处理」的整数）"),
    ("pending-only", [(CHECKS["pending"][0], CHECKS["pending"][1])],
     "pending 单独（只能靠置位点，改法最贵）"),
]


def perf_instructions(binary, script):
    out = subprocess.run(["perf", "stat", "-e", "instructions", binary, script],
                         capture_output=True, text=True).stderr
    for ln in out.splitlines():
        f = ln.split()
        if len(f) >= 2 and f[0].isdigit() and f[1].split(":")[0] == "instructions":
            if script == SKELETON:  # 护栏 2：程序必须真的跑完
                run = subprocess.run([binary, script], capture_output=True, text=True)
                if SENTINEL not in run.stdout:
                    raise RuntimeError(
                        f"程序没跑完（退出码 {run.returncode}, "
                        f"stdout {run.stdout[:30]!r} stderr {run.stderr[:46]!r}）")
            return int(f[0])
    raise RuntimeError("读不到 instructions:\n" + out[:200])


def build_and_measure(name, edits):
    """在独立副本里施加消融（edits 为空 = 基线），返回每条字节码的机器指令数。"""
    tree = WORK / name
    if tree.exists():
        shutil.rmtree(tree)
    tree.mkdir(parents=True)
    subprocess.run(
        "git ls-files -z | grep -zv '^build' | xargs -0 tar cf - | (cd %s && tar xf -)" % tree,
        shell=True, cwd=ROOT, check=True)
    for f in ("tools/.refdir", "tools/.testsdir"):
        (tree / f).write_text((ROOT / f).read_text())

    if edits:
        p = tree / VM
        s = p.read_text()
        for old, new in edits:  # 护栏 1：锚点必须恰好一次
            if s.count(old) != 1:
                return name, f"锚点出现 {s.count(old)} 次（必须恰好 1）: {old[:36]!r}"
            s = s.replace(old, new)
        p.write_text(s)

    subprocess.run(["cmake", "-S", str(tree), "-B", str(tree / "build"), "-G", "Ninja",
                    "-DCMAKE_BUILD_TYPE=RelWithDebInfo", "-DCMAKE_CXX_COMPILER=clang++"],
                   capture_output=True, check=True)
    r = subprocess.run(["ninja", "-C", str(tree / "build"), "luacpp"], capture_output=True)
    if r.returncode:
        return name, "编译失败: " + r.stderr.decode()[-150:].replace("\n", " ")
    bin_ = str(tree / "build/luacpp")
    try:
        startup = perf_instructions(bin_, NIL)  # 启动常数：现量
        v = (perf_instructions(bin_, SKELETON) - startup) / ITERS
    except RuntimeError as e:
        return name, f"无效：{e}"
    return name, v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="")
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    WORK.mkdir(parents=True, exist_ok=True)
    pathlib.Path(NIL).write_text("local x = 1\n")
    pathlib.Path(SKELETON).parent.mkdir(parents=True, exist_ok=True)
    if not pathlib.Path(SKELETON).exists():
        pathlib.Path(SKELETON).write_text(
            f"local s = 0\nfor i = 1, {ITERS} do end\n"
            f'print("{SENTINEL}")\n')

    jobs = [("baseline", [])]
    jobs += [(k, [(old, new)]) for k, (old, new, _w) in CHECKS.items()]
    jobs += [(n, e) for n, e, _w in EXTRA]
    if a.only:
        want = set(a.only.split(","))
        jobs = [j for j in jobs if j[0] in want or j[0] == "baseline"]

    res = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        futs = {ex.submit(build_and_measure, n, e): n for n, e in jobs}
        for f in concurrent.futures.as_completed(futs):
            name, val = f.result()
            res[name] = val
            print(f"  {name:<14} " + (val if isinstance(val, str) else f"{val:6.1f} 条/字节码"),
                  file=sys.stderr)

    base = res.get("baseline")
    if not isinstance(base, float):
        sys.exit("基线没量出来（" + str(base) + "）")
    debt = base - REF_PER_BYTECODE
    print(f"\n{'消融项':<14} {'条/字节码':>10} {'省下':>8} {'占该还的账':>11}  摘掉的是什么")
    print("-" * 94)
    for k, (_old, _new, why) in CHECKS.items():
        v = res.get(k, "未跑")
        if not isinstance(v, float):
            print(f"{k:<14} " + str(v))
            continue
        print(f"{k:<14} {v:10.1f} {base - v:8.1f} {100 * (base - v) / debt:10.1f}%  {why}")
    print("-" * 94)
    for n, _e, why in EXTRA:
        v = res.get(n, "未跑")
        if not isinstance(v, float):
            print(f"{n:<14} " + str(v))
            continue
        print(f"{n:<14} {v:10.1f} {base - v:8.1f} {100 * (base - v) / debt:10.1f}%  {why}")
    print(f"\n基线 {base:.1f} 条机器指令/字节码；参考 {REF_PER_BYTECODE:.1f} ⇒ 要还的账 {debt:.1f} 条")
    print("单项之和 > 合起来，是因为摘掉一项后编译器能顺手剪掉别的（不可加）。")
    print("**这些变体语义都是错的，只用来称重量级，一个都不许落地。**")


main()
