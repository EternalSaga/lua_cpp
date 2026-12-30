#!/usr/bin/env python3
"""Benchmarks Game 的三个题，作为**外部锚**（不进 ./test.sh）。

## 为什么需要它

`tools/perf/gen_bench.py` 那 19 个格子是**微基准**：它们把分配、函数调用、真实
混合都剥掉了。2026-11-19 同一台机器：微基准几何均值 **1.89x**，三道真程序
**1.69–2.15x**。微基准回答"我刚才那一刀改了什么"，外部锚回答**"到底算不算能用"**。
两个都要，别拿一个替代另一个（两个数的相对关系会随优化阶段变，别预设哪个更大）。

## 判据（PLAN §0.1）

- 主判据：`ours / CPython ≤ 2.0`
- 归一：若 `参考Lua / CPython ≥ 0.8`（参考 Lua 相对 Python 的优势不到 25%，
  即这题上 Lua **没有实质优势**），该题放宽到 **3.0** —— 这是用户定的：
  "可以比标准 lua 慢，但不能比标准 python 慢太多，除非标准 lua 也慢很多。"
  **阈值取 0.8 而不是 1.0**：`trees` 实测 0.86，是"Lua 只快 17%"；
  卡在 1.0 会让这一格跨机器随机翻面，而"随机翻面的判据"比没有判据更糟。"

数字会漂 ⇒ **不进 `./test.sh`**，只在改动后手动跑。这与 `ffi_bench`/`run_bench`
同一档。

## 三题怎么选出来的

- **不用 numpy 的 Python**：用 numpy 的那几题我们绝对打不过，等 glm 标准库。
- **不用 bignum**（`pidigits`）：Python 有原生大整数，我们没有。
- **不用 regex**（`regex-redux`）：标准库是薄壳，会把"库薄"混进"VM 慢"。
- 都只碰**数值 + 表 + 分配**，且**两侧 Lua 跑同一份源码**：唯一的差别是下标基
  `B`（本侧 0、参考 1），由本脚本 sed 一个 token 得到。**没有转换器** ——
  转换器是 M8 验收预言机的事，拿它跑基准会把"VM 慢"和"转换器歪"混成一个数。
- `spectral` 没有 `B`：它只用显式键 `u[i] = 1.0` 且下标从 1 数起，
  两侧本来就同形。**表构造器 `{...}` 不能用**（本侧是 0-based），`#t`/`ipairs`
  同理 —— 那是方言与参考的规格差异，不是性能。

## 一条硬要求

**三侧输出必须逐字节相同**，否则这个秒数没有意义。脚本先比输出，不通过就判红
并在这一步停下。

用法: python3 tools/perf/bg/run_bg.py [--rounds=3] [--only=spectral,nbody,trees]
"""
import argparse
import os
import pathlib
import subprocess
import sys

ROOT = str(pathlib.Path(__file__).resolve().parents[3])
HERE = os.path.dirname(os.path.abspath(__file__))
REF_LUA = os.path.join(open(os.path.join(ROOT, "tools", ".refdir")).read().strip(),
                       "src", "lua")
OUR_LUA = os.path.join(ROOT, os.environ.get("LUACPP_BUILD_NAME", "build"), "luacpp")

BENCHES = ["spectral", "nbody", "trees"]

# 主判据 + 归一上限（见模块文档）
ABS_LIMIT = 2.0
RELAXED_LIMIT = 3.0
# 触发放宽的阈值：参考 Lua 相对 Python 的优势不到 25% 就算"没有实质优势"
NO_ADVANTAGE = 0.8


def run_once(cmd, timeout=600):
    import time
    t0 = time.perf_counter()
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    dt = time.perf_counter() - t0
    if r.returncode != 0:
        raise RuntimeError(f"{cmd[0]} 退出码 {r.returncode}：{r.stderr[:200]}")
    return dt, r.stdout


def ref_variant(name, tmpdir):
    """把本侧源码里的下标基改成参考的 1。**只换一个 token**（`local B = 0`）。"""
    src = pathlib.Path(HERE, name + ".lua").read_text()
    out = pathlib.Path(tmpdir, name + "_ref.lua")
    if "local B = 0" in src:
        out.write_text(src.replace("local B = 0", "local B = 1", 1))
    else:
        out.write_text(src)  # spectral：本来就同形
    return str(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--only", default="")
    a = ap.parse_args()
    want = set(a.only.split(",")) if a.only else set(BENCHES)

    import tempfile
    rows = []
    bad = []
    with tempfile.TemporaryDirectory() as td:
        for name in BENCHES:
            if name not in want:
                continue
            ours_f = os.path.join(HERE, name + ".lua")
            ref_f = ref_variant(name, td)
            py_f = os.path.join(HERE, name + ".py")
            # ---- 先比输出：三侧必须逐字节相同，否则秒数没有意义 ----
            _, o_out = run_once([OUR_LUA, ours_f])
            _, r_out = run_once([REF_LUA, ref_f])
            _, p_out = run_once([sys.executable, py_f])
            if not (o_out == r_out == p_out):
                bad.append(f"{name}: 三侧输出不一致\n"
                           f"  本侧 {o_out.strip()[:60]!r}\n"
                           f"  参考 {r_out.strip()[:60]!r}\n"
                           f"  python {p_out.strip()[:60]!r}")
                continue
            # ---- 再量时间（各 rounds 轮取最小）----
            def best(cmd):
                return min(run_once(cmd)[0] for _ in range(a.rounds))
            t_ref = best([REF_LUA, ref_f])
            t_our = best([OUR_LUA, ours_f])
            t_py = best([sys.executable, py_f])
            rows.append((name, t_ref, t_our, t_py))

    if bad:
        print("\n".join(bad))
        return 1

    print(f"{'题':<10}{'参考Lua':>10}{'本侧':>10}{'CPython':>10}"
          f"{'本侧/参考':>12}{'本侧/Python':>13}{'参考/Python':>13}  判定")
    print("-" * 96)
    fails = 0
    for name, t_ref, t_our, t_py in rows:
        r_over_ref = t_our / t_ref
        r_over_py = t_our / t_py
        ref_over_py = t_ref / t_py
        # 归一：参考自己都不比 Python 快 ⇒ 这题的上限放宽
        limit = RELAXED_LIMIT if ref_over_py >= NO_ADVANTAGE else ABS_LIMIT
        ok = r_over_py <= limit
        if not ok:
            fails += 1
        print(f"{name:<10}{t_ref:10.3f}{t_our:10.3f}{t_py:10.3f}"
              f"{r_over_ref:11.2f}x{r_over_py:12.2f}x{ref_over_py:12.2f}x"
              f"  {'✓' if ok else '✗ 超 %.1fx 线' % limit}")

    print(f"\n判据：本侧/CPython ≤ {ABS_LIMIT:.1f}x；"
          f"若 参考/CPython ≥ {NO_ADVANTAGE:.1f}（Lua 没有实质优势）则放宽到 "
          f"{RELAXED_LIMIT:.1f}x")
    print("**数字会漂，不进闸** —— 它回答的是'算不算能用'，不是'刚才那一刀有没有用'。")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
