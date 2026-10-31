#!/usr/bin/env python3
"""negctl_instr_ab — 插桩档与源码变异档的**等价性**门。

要验的命题：**"把 183 次编译收敛成 1 次"没有改变任何一条变异的结论。**

不是"插桩版也能跑通"，也不是"探针没变瞎"——那些都太弱。判据是：

    对每条变异 m、每条探针 p：
        源码变异档判定(m, p)  ==  插桩档判定(m, p)

差集里的变异就是"插桩改变了它"的证据，必须**留在源码变异通道**，或者改插桩形状。

## 为什么必须分两相、且不能并行

生成器把锚点文本替换成了插桩形式，于是 `MUTATIONS[].old` 在插桩后的源码里
**已不存在** ⇒ 源码变异档在插桩树上会锚点失配。所以：

    相 1：src/ 恢复干净 → 跑源码变异档 → 存判定
    相 2：生成插桩 + 编插桩构建 → 跑插桩档 → 存判定
    相 3：比对

两相共用一棵树，**顺序执行**，收尾把树恢复成相 2 之前的样子（除非 --keep）。

## 为什么这件事值得单独一个文件

因为它是那种"不成立时看起来像成功"的检查。如果插桩把某条 GC 屏障变异的窗口
糊掉了，插桩档会**安静地不响**，而汇总里那条变异显示"漏了"——只有跟源码档比
才知道这是插桩的错而不是网的错。少了这道门，"1 次编译"这个收益是拿判据换的。
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))

INSTR_BUILD_DEFAULT = "/tmp/opencode/bneg"
SRC_RELS = ("src",)


def sh(cmd, **kw):
    return subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True,
                          **kw)


def phase(label: str) -> None:
    print(f"\n{'=' * 66}\n{label}\n{'=' * 66}")


def run_negctl(names: list[str], out_json: Path, extra: list[str],
               timeout: int, channel: str) -> dict | None:
    cmd = [sys.executable, str(HERE / "negctl.py"),
           f"--only={','.join(names)}", f"--emit-verdicts={out_json}", *extra]
    # **先自报通道**。上一轮 42 条跑完打"一致 40/42"，我却无法从日志判断相 2
    # 到底走没走插桩档——`run_negctl` 只留子进程输出的最后 1200 行字符，把
    # "插桩档：111 条可运行期激活"那行截掉了。万一 `--instrumented` 哪天没生效，
    # 两相同通道 ⇒ "一致"是拿自己跟自己比，**必然全绿**。这次靠 verdict 文件里
    # 的 `instrumented` 字段事后证伪了（True ⇒ 确实是两条通道），但那是运气：
    # 一个 A/B 门不该需要读者去翻临时目录才知道自己比的是什么。
    print(f"[通道] {channel}")
    r = subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True,
                       timeout=timeout)
    print((r.stdout or "").strip()[-1200:])
    if r.stderr:
        print("stderr:", r.stderr.strip()[-400:])
    if not out_json.exists():
        print(f"!! 没交卷（rc={r.returncode}）⇒ 这一相的判定不可用")
        return None
    v = json.loads(out_json.read_text(encoding="utf-8"))
    got_instr = bool(v.get("instrumented"))
    want_instr = channel == "插桩档"
    if got_instr != want_instr:
        print(f"!! 通道不符：要 {channel}，verdict 里 instrumented={got_instr}"
              f" ⇒ 这一相根本没走它声称的那条路，比对无意义")
        return None
    print(f"[通道] 已核实 instrumented={got_instr}")
    return v


def revert_src() -> None:
    r = sh(["git", "checkout", "--", *SRC_RELS])
    if r.returncode != 0:
        raise SystemExit(f"git checkout src/ 失败：{r.stderr[:200]}")


def compare(names, va, vb, uncatchable):
    """比对两相判定，返回 (退出码, 打印行)。

    **四档记账，分母必须等于 len(names)。** 上一版把"两相都没跑成"的变异用
    `continue` 从分母里静默丢掉——打印"一致 40/42"却报"完全一致"并 rc=0。那 2 条
    恰好是登记过 `uncatchable` 的，结论碰巧没错，**但推理不成立**：一个把证据从
    分母里删掉的门，报的"一致"没有任何内容（AGENTS §5"零工作量也算通过"长在了
    自己身上）。所以这里：登记压不到 ⇒ 显式计入一致；没登记却没跑 ⇒ 判红。
    """
    ra, rb = va.get("results", {}), vb.get("results", {})
    same, diffs, registered, unexplained = [], [], [], []
    for n in names:
        a_, b_ = ra.get(n) or {}, rb.get(n) or {}
        if not a_ and not b_:
            (registered if n in uncatchable else unexplained).append(n)
            continue
        if a_ == b_:
            same.append(n)
            continue
        keys = sorted(set(a_) | set(b_))
        detail = [f"{k}:{'抓到' if a_.get(k) else '漏'}→"
                  f"{'抓到' if b_.get(k) else '漏'}"
                  for k in keys if a_.get(k) != b_.get(k)]
        diffs.append((n, detail))

    out = []
    total = len(same) + len(diffs) + len(registered) + len(unexplained)
    if total != len(names):
        # 走到这里就是记账本身坏了，比差集更严重：结论没有任何依据。
        out.append(f"!! 记账不闭合：{len(same)}+{len(diffs)}+{len(registered)}"
                   f"+{len(unexplained)} != {len(names)}")
        return 1, out
    out.append(f"一致 {len(same)}/{len(names)}"
               + (f"（另有 {len(registered)} 条两相都登记为压不到，算一致）"
                  if registered else ""))
    if registered:
        out.append("  登记压不到（两相都无探针可跑）：" + ", ".join(registered))
    bad = False
    if diffs:
        bad = True
        out.append("\n差集 {n} 条（插桩改变了结论 ⇒ 这些必须留在源码变异档）："
                   .format(n=len(diffs)))
        for n, d in diffs:
            out.append(f"  {n:38s} {'; '.join(d)}")
    if unexplained:
        # 与差集同罪：门没有比出任何东西。宁可判红，不许打印"一致"。
        bad = True
        out.append(f"\n!! {len(unexplained)} 条两相都没跑探针，且都没登记 "
                   f"uncatchable：{unexplained[:8]}")
        out.append("   ⇒ 这些不是「一致」，是「没比」。查 negctl 为什么跳过它们。")
    out.append("\n== negctl 插桩 A/B: " + ("不通过 ==" if bad
                                           else
                                           "两档逐条判定一致（含登记压不到的"
                                           "显式计数） =="))
    return (1 if bad else 0), out


def selftest_compare() -> int:
    """`compare` 自己的负对照：喂进真实形状，验它**会**为正确的理由判红。

    为什么要有：`compare` 是这套机制的最终裁判，而它上一版的缺陷恰好是
    "打绿字掩盖没比"。只验 happy path 等于把同一个 bug 留在原地。
    用例来自实测：42 条里 2 条两相都空（登记 uncatchable）+ 1 条差集。
    """
    uc = {"m-uc"}
    cases = [
        # (名字, 相1, 相2, uncatchable, 期望 rc, 期望"一致"计数)
        ("全一致", ["a", "b"],
         {"results": {"a": {"p": True}, "b": {"p": False}}},
         {"results": {"a": {"p": True}, "b": {"p": False}}}, uc, 0, 2),
        ("差集必须判红", ["a"],
         {"results": {"a": {"p": True}}},
         {"results": {"a": {"p": False}}}, uc, 1, 0),
        ("登记压到 ⇒ 算一致且明说", ["a", "m-uc"],
         {"results": {"a": {"p": True}, "m-uc": {}}},
         {"results": {"a": {"p": True}, "m-uc": {}}}, uc, 0, 1),
        # ↑ 这条就是上一版静默丢掉的那一格：现在它进分母、且被点名
        ("未登记的空 ⇒ 必须判红（上一版的 bug）", ["a", "m-ghost"],
         {"results": {"a": {"p": True}, "m-ghost": {}}},
         {"results": {"a": {"p": True}, "m-ghost": {}}}, uc, 1, 1),
        ("单相为空也算差集", ["a"],
         {"results": {"a": {"p": True}}}, {"results": {}}, uc, 1, 0),
    ]
    bad = 0
    for label, names, va, vb, u, want_rc, want_same in cases:
        rc, lines = compare(names, va, vb, u)
        same_n = next((int(l.split()[1].split("/")[0]) for l in lines
                       if l.startswith("一致 ")), 0)
        ok = rc == want_rc and same_n == want_same
        print(f"  {'✓' if ok else '✗'} {label}：rc={rc}（要 {want_rc}）"
              f" 一致={same_n}（要 {want_same}）")
        if not ok:
            bad += 1
    # 反向：把"未登记的空"当成一致 ⇒ 门坏了。这条专门盯上一版那个缺陷。
    rc, _ = compare(["m-ghost"], {"results": {}}, {"results": {}}, uc)
    if rc == 0:
        print("  ✗ 门仍然把「没比」报成通过")
        bad += 1
    else:
        print("  ✓ 「没比」被判红（上一版会打「完全一致」）")
    print("== A/B 记账自测:", "有失败 ==" if bad else "全过 ==")
    return 1 if bad else 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default=None,
                    help="逗号分隔的变异名；默认取 id 表里的全部")
    ap.add_argument("--limit", type=int, default=0,
                    help="只跑前 N 条（先拿危险类试水时用）")
    ap.add_argument("--instr-build", default=INSTR_BUILD_DEFAULT)
    ap.add_argument("--timeout", type=int, default=7200)
    ap.add_argument("--selftest", action="store_true",
                    help="只验 compare() 的记账（不跑 negctl）")
    ap.add_argument("--revert-dirty", action="store_true",
                    help="明确表态：src/ 现有改动可以全部丢掉")
    ap.add_argument("--keep", action="store_true",
                    help="跑完保留插桩源码与插桩构建（默认恢复干净树）")
    a = ap.parse_args()

    if a.selftest:
        return selftest_compare()

    import negctl  # noqa: PLC0415  (要在这里 import，相 1 之前树是干净的)
    negctl.init_config([])

    if a.only:
        names = [x for x in a.only.split(",") if x]
    else:
        names = sorted(negctl.instrumented_ids())
    if a.limit:
        names = names[:a.limit]
    if not names:
        print("没有可比的变异（id 表为空？先跑 negctl_instrument.py --all --verify）")
        return 2
    known = {m["name"] for m in negctl.MUTATIONS}
    ghost = sorted(set(names) - known)
    if ghost:
        print(f"id 表里有 MUTATIONS 不认的名字：{ghost}")
        return 2
    print(f"比对 {len(names)} 条变异的两种跑法")

    tmp = Path(tempfile.mkdtemp(prefix="instrab."))
    # 只拦**已跟踪文件**的改动。`git checkout -- <path>` 不会删未跟踪文件，
    # 把未跟踪也算进"会丢掉"是过严的守卫——实测它直接拦下了本机制自己的两个
    # 头文件（`src/core/lua.negctl*.h`），A/B 一步都跑不动。
    dirty = sh(["git", "status", "--porcelain", "--untracked-files=no",
                "--", *SRC_RELS]).stdout.strip()
    if dirty and not a.revert_dirty:
        # 默认拒绝，且**不去猜**"这些改动是不是插桩"。试过用"原始文件仍是插桩文件的
        # 子串"来判，直接错：生成器既改原行（T1 把 `if (c)` 换成 `if (!MUT(id) && c)`）
        # 又在文件中间插 include，原文件立刻不再是连续子串，七个文件全被误判成
        # "含插桩以外的改动"。判据不可靠就别装聪明——要丢工作树改动这种事，
        # 让人明确表态（--revert-dirty）。
        print("src/ 有已跟踪文件的改动。A/B 会 checkout src/ 来切相，会丢掉它们：")
        print(dirty[:600])
        print("先提交/stash；若那些改动就是插桩本身，加 --revert-dirty 明确表态。")
        return 2
    if dirty:
        print("!! --revert-dirty：src/ 现有改动将被全部丢弃（含可能混在里面的手工改动）")
    untracked = sh(["git", "status", "--porcelain", "--untracked-files=all",
                    "--", *SRC_RELS]).stdout.strip()
    if untracked:
        print(f"（src/ 有 {len(untracked.splitlines())} 个未跟踪文件，"
              f"checkout 不动它们）")


    try:
        # ── 相 1：源码变异档（干净树）──
        phase("相 1/3 源码变异档：改码 → 增量重建 → 探针（慢，这是基准）")
        revert_src()
        va = run_negctl(names, tmp / "a.json", [], a.timeout, "源码变异档")
        if va is None:
            return 1

        # ── 相 2：插桩档 ──
        phase("相 2/3 生成插桩 + 编插桩构建")
        revert_src()
        r = subprocess.run([sys.executable, str(HERE / "negctl_instrument.py"),
                            "--all", "--verify"], cwd=str(ROOT),
                           capture_output=True, text=True)
        print((r.stdout or "").strip()[-900:])
        if r.returncode != 0:
            print("生成器失败")
            return 1
        ids = sorted(negctl.instrumented_ids())
        missing = sorted(set(names) - set(ids))
        if missing:
            print(f"!! {len(missing)} 条没能插桩（编译器拒绝），本相无法与相 1 比：")
            print("   " + ", ".join(missing[:12]))
            print("   ⇒ 它们本来就该留在源码变异通道；从比对集里去掉。")
            names = [n for n in names if n not in missing]

        cfg = ["cmake", "-S", str(ROOT), "-B", a.instr_build, "-G", "Ninja",
               "-DCMAKE_CXX_COMPILER=clang++",
               "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
               "-DLUACPP_SANITIZERS=ON",
               "-DCMAKE_CXX_FLAGS=-DLUACPP_NEGCTL"]
        if sh(cfg).returncode != 0:
            print("cmake 配置插桩构建失败")
            return 1
        if sh(["ninja", "-C", a.instr_build]).returncode != 0:
            print("插桩构建失败")
            return 1
        phase("相 2/3 插桩档：只换环境变量，不重建")
        vb = run_negctl(names, tmp / "b.json",
                        [f"--instrumented={a.instr_build}"], a.timeout,
                        "插桩档")
        if vb is None:
            return 1
    finally:
        if not a.keep:
            revert_src()
            print("\n（src/ 已恢复干净；插桩构建留在", a.instr_build, "）")

    # ── 相 3：比对 ──
    phase("相 3/3 比对逐条判定")
    ra, rb = va.get("results", {}), vb.get("results", {})
    # **四档记账，分母必须等于 len(names)。** 上一版在这里写了
    # `if not a_ and not b_: continue`，于是"两相都没跑成"的变异被从分母里静默
    # 丢掉——打印"一致 40/42"却报"完全一致"并 rc=0。那 2 条恰好是登记过
    # `uncatchable` 的，结论碰巧没错，**但推理不成立**：一个把证据从分母里删掉的
    # 门，报的"一致"没有任何内容（AGENTS §5"零工作量也算通过"长在了自己身上）。
    uncatchable = {m["name"] for m in negctl.MUTATIONS if m.get("uncatchable")}
    rc, lines = compare(names, va, vb, uncatchable)
    for ln in lines:
        print(ln)
    return rc


if __name__ == "__main__":
    sys.exit(main())
