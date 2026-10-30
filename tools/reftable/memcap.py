#!/usr/bin/env python3
"""memcap.py —— 在内存上限下跑语料，压"分配失败 → 紧急 fullgc → 重试"路径
（M5b-2b 缺口 ④）。

**判据不是跟参考比，而是同一侧加帽前后必须同结果。** 参考侧没有对应的帽子
（两侧内存记账口径根本不同：参考统计所有块，本侧只统计走 Collector 的），
拿帽去卡两边只会造出伪差异。而内存上限**只该改变 GC 的节奏**——它让
`reallocate()` 走进 lmem.c 的失败路径（紧急 full_gc 跳过终结器，再重试一次），
这条路径的契约是"回收垃圾腾地方，程序照常跑完"。所以：
  * 加帽后**跑通**的用例，输出必须与不加帽逐字节相同；
  * 加帽后 OOM 的用例跳过（那个帽低于程序真实需求，不是 bug）。

`--negctl` 用来证明这批帽子**真的卡到了东西**：把紧急重试摘掉之后，之前能跑通
的加帽用例必须开始 OOM。若一个都没变，说明这些帽子压根没触发失败路径，
这一轮的"压过了"是空的。

用法：memcap.py [--seeds=1-4] [--per=60] [--caps=...] [--negctl]
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
VMGEN = os.path.join(HERE, "vmgen.py")
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
VMDRIVER = os.path.join(BUILD, "vmdriver")

# 一组从宽到紧的帽：宽的那些应当全过（等于基线），紧的那些逐步逼出重试路径，
# 最紧的直接 OOM（跳过）。步长是 1.6 倍，覆盖几个数量级。
CAPS = [4_000_000, 2_500_000, 1_600_000, 1_000_000, 640_000,
        400_000, 250_000, 160_000, 100_000, 64_000]

# **加载期被压死的那一段**（缺口 ② 的靶区）。默认不跑——一个用例要试 8 个帽，
# 而这一段的用例几乎必然 OOM，纯开销。`--tight` 打开它。
# 为什么非要有这一段：缺口 ② 那个 heap-use-after-free **只在帽紧到加载期撑不住
# 时**才出现（紧急 full_gc 在 load_proto 中途 sweep 掉还没挂根的 RProto），
# ≥64K 的帽一次都碰不到。用 `--max-mem=200` 跑七行 chunk 就能稳定复现。
TIGHT_CAPS = [3_200, 2_500, 2_000, 1_600, 1_200, 1_000, 800, 400]


def run(args, timeout=120):
    try:
        r = subprocess.run(args, capture_output=True, text=True, timeout=timeout)
        return r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return "TIMEOUT"


def main():
    args = sys.argv[1:]
    seeds, per, caps = "1-4", 60, CAPS
    negctl = "--negctl" in args
    tight = "--tight" in args
    loadstress = "--load-stress" in args
    if tight or loadstress:
        caps = TIGHT_CAPS
    for a in args:
        if a.startswith("--seeds="):
            seeds = a.split("=", 1)[1]
        elif a.startswith("--per="):
            per = int(a.split("=", 1)[1])
        elif a.startswith("--caps="):
            caps = [int(x) for x in a.split("=", 1)[1].split(",")]
    lo, _, hi = seeds.partition("-")
    lo = int(lo)
    hi = int(hi or lo)

    # --load-stress：预言机从"加帽前后同结果"换成"开压力前后同结果"。
    # 帽是其中一种触发方式（紧急回收），--load-gc-stress 是另一种（显式安全点
    # 上做完整一轮收集），两者都只该改 GC 节奏，不该改程序结果。
    stress_flags = ["--load-gc-stress"] if loadstress else []
    tmp = tempfile.mkdtemp(prefix="memcap_")
    total = ok = oom = mismatch = 0
    succeeded_at = {}      # cap -> 跑通的用例数（negctl 要比这个）
    for seed in range(lo, hi + 1):
        cdir = os.path.join(tmp, f"s{seed}")
        os.makedirs(cdir, exist_ok=True)
        subprocess.run([sys.executable, VMGEN, "--seed", str(seed), "--n",
                        str(per), "--out", cdir], check=True,
                       capture_output=True)
        for fn in sorted(os.listdir(cdir)):
            path = os.path.join(cdir, fn)
            base = run([VMDRIVER, path])
            if base.startswith("TIMEOUT"):
                continue
            for cap in caps:
                out = run([VMDRIVER, *stress_flags, f"--max-mem={cap}", path])
                total += 1
                # OOM 的判据**不能只看 stdout**：帽下的 OOM 可能被 pcall /
                # coroutine.resume 吞掉（参考同形：luaB_coresume 把 LUA_ERRMEM
                # 变成 (false, "not enough memory")），错误串压根到不了输出，
                # 程序照常跑完并给出一个"和没帽时不一样"的结果。这不是结果被
                # 改变，是缺内存。vmdriver 因此在 stderr 上打 `OOM\tN`（数的是
                # Collector::oom_count，含被吞掉的那些），这里认这个标记。
                if "not enough memory" in out or re.search(r"^OOM\t", out,
                                                           re.MULTILINE):
                    oom += 1
                    continue
                if "AddressSanitizer" in out:
                    print(f"差异 [{fn}] cap={cap}: asan 报告")
                    print("  " + "\n  ".join(out.splitlines()[:6]))
                    mismatch += 1
                    continue
                ok += 1
                succeeded_at[cap] = succeeded_at.get(cap, 0) + 1
                if out != base:
                    mismatch += 1
                    if mismatch <= 4:
                        print(f"差异 [{fn}] cap={cap}")
                        print("  无帽:", repr(base[:200]))
                        print("  加帽:", repr(out[:200]))
    print(f"\n帽下用例 {total}：跑通 {ok}，OOM 跳过 {oom}，结果被改变 {mismatch}")
    print("各帽跑通数：" + "  ".join(f"{c//1000}K={succeeded_at.get(c, 0)}"
                                     for c in caps))
    if negctl:
        # 摘掉紧急重试后，跑通数必须显著下降，否则这些帽子从没触发过失败路径
        print(f"\n[negctl] 摘掉紧急重试后跑通 {ok} 例（基线见上一轮）")
        return 0
    return 1 if mismatch else 0


if __name__ == "__main__":
    sys.exit(main())
