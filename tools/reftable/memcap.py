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

from testconfig import load_config, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
VMGEN = os.path.join(HERE, "vmgen.py")
CFG = None
BUILD = None
VMDRIVER = None


def init_config(argv):
    global CFG, BUILD, VMDRIVER
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    BUILD = str(CFG.path("paths.build"))
    VMDRIVER = os.path.join(BUILD, "vmdriver")
    return rest

# 帽**必须相对基线算**，不能写死。写死的那版（64K…4M）在波 4 之后已经悄悄
# 全部高于峰值用量：装配期（load::open + libs::open）现在占 ~24-28K，语料本身
# 只再要几 K ⇒ 没有一个帽触发失败路径，"压过了"变成空话（实测：摘掉紧急重试
# 之后 2400 例照样全过）。**库越长越大，固定的帽会越来越松**——这条是
# git:AGENTS.md §1.3"不可能失败的检查"在工具侧的又一个实例。
# 现在：先量基线（`return 1` 能跑通的最小帽），再取"基线的一半 → 基线 + 几 MB"
# 的梯子，并在收尾**要求至少有一例真的 OOM 过**（否则退出码非 0）。
def measure_baseline():
    """`return 1` 能跑通的最小帽 = 装配期 + 一条 return 的用量。二分。"""
    import tempfile

    with tempfile.NamedTemporaryFile("w", suffix=".lua", delete=False) as f:
        f.write("return 1\n")
        path = f.name
    lo = int(CFG.get("memcap.baseline_min", 1024))
    hi = int(CFG.get("memcap.baseline_max", 8_000_000))
    step = int(CFG.get("memcap.baseline_step", 512))
    # **判据是"跑出了 OK"，不是"没报 not enough memory"**：asan 构建下驱动可能
    # 超时（run() 返回 TIMEOUT），按后者算会把"超时"当成"跑通"，二分直接塌到
    # 1024，于是整轮帽都紧到什么都跑不了（实测 asan 档 2400 例只过 1 个）。
    def fits(cap):
        return run([VMDRIVER, f"--max-mem={cap}", path]).startswith("OK")
    if not fits(hi):
        raise SystemExit(f"基线量不出来：{hi} 都跑不通")
    while lo + step < hi:
        mid = (lo + hi) // 2
        if fits(mid):
            hi = mid
        else:
            lo = mid + 1
    os.unlink(path)
    return hi


def caps_from(base):
    """从"必挂"到"宽松"的梯子：一半在基线附近（逼出重试），几档在之上。"""
    floor = int(CFG.get("memcap.baseline_min", 1024))
    offsets = [int(x) for x in CFG.get("memcap.relax_offsets", [])]
    return sorted({max(floor, base // 2), max(floor, base * 3 // 4), base,
                   *(base + off for off in offsets)}, reverse=True)


CAPS = None  # None = 用 caps_from(measure_baseline())

# **加载期被压死的那一段**（缺口 ② 的靶区）。默认不跑——一个用例要试 8 个帽，
# 而这一段的用例几乎必然 OOM，纯开销。`--tight` 打开它。
# 为什么非要有这一段：缺口 ② 那个 heap-use-after-free **只在帽紧到加载期撑不住
# 时**才出现（紧急 full_gc 在 load_proto 中途 sweep 掉还没挂根的 RProto），
# ≥64K 的帽一次都碰不到。用 `--max-mem=200` 跑七行 chunk 就能稳定复现。
def tight_caps_from(base):
    """加载期窗口：**刚好够活过装配、不够跑完语料**的那一段。

    写死的旧版是 `[3200, 2500, 2000, 1600, 1200, 1000, 800, 400]`，那是装配期
    只占 1-2K 时定的。库长到 ~28K 之后它**全部低于装配基线** ⇒ 每次都在
    `libs::open` 里就死，根本进不到加载期 —— 这一档于是只压"启动即 OOM"，与它
    立身的缺口 ②（`load_proto` 中途被紧急回收 sweep 掉还没挂根的 RProto）无关了。
    **同一处腐化的第三次**（前两次：本文件写死的松帽、negctl 写死的紧帽）：
    库在长，锚在常量上的判据一定会失效，方向还不固定。
    """
    floor = int(CFG.get("memcap.baseline_min", 1024))
    offsets = [int(x) for x in CFG.get("memcap.tight_offsets", [])]
    return sorted({max(floor, base // 2), base * 3 // 4, base,
                   *(base + off for off in offsets)}, reverse=True)


RETRY_RE = re.compile(r"^RETRY\t\d+", re.MULTILINE)
MARKER = re.compile(r"^(OOM|RETRY)\t\d+\n", re.MULTILINE)


def strip_markers(s):
    """剥掉 stderr 上的机器标记，只留程序自己的输出（比对用）。"""
    return MARKER.sub("", s)


def run(args, timeout=None):
    # asan 构建上**必须关掉 LeakSanitizer**：LSan 在退出时的报告会把 stdout 整段
    # 吞掉（实测 `return 1` 加帽后 stdout 为空、rc=1），于是基线量不出来、
    # 所有用例都"没输出"。本张网要的是 UAF/越界（那些照样会报），不是泄漏。
    if timeout is None:
        timeout = int(CFG.get("memcap.timeout_s", 120)) if CFG else 120
    env = dict(os.environ)
    if "asan" in os.path.basename(os.path.dirname(VMDRIVER)):
        env["ASAN_OPTIONS"] = ",".join(
            x for x in (env.get("ASAN_OPTIONS", ""), "detect_leaks=0") if x)
    try:
        r = subprocess.run(args, capture_output=True, text=True, timeout=timeout,
                           env=env)
        return r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return "TIMEOUT"


def main():
    args = init_config(sys.argv[1:])
    seeds, per, caps = CFG.get("memcap.seeds", "1-4"), \
        CFG.get("memcap.per", 60), CAPS
    negctl = "--negctl" in args
    tight = "--tight" in args
    loadstress = "--load-stress" in args
    if tight or loadstress:
        caps = tight_caps_from(measure_baseline())
    for a in args:
        if a.startswith("--seeds="):
            seeds = a.split("=", 1)[1]
        elif a.startswith("--per="):
            per = int(a.split("=", 1)[1])
        elif a.startswith("--caps="):
            caps = [int(x) for x in a.split("=", 1)[1].split(",")]
        elif a in ("--negctl", "--tight", "--load-stress"):
            pass
        else:
            raise SystemExit(f"{a}：未知参数（值要用 = 连接，如 --per=60）")
    if caps is None:
        base = measure_baseline()
        caps = caps_from(base)
        print(f"基线（装配期 + 一条 return）= {base} 字节；"
              f"帽梯子 = {[c // 1000 for c in caps]}K")
    lo, _, hi = seeds.partition("-")
    lo = int(lo)
    hi = int(hi or lo)

    # --load-stress：预言机从"加帽前后同结果"换成"开压力前后同结果"。
    # 帽是其中一种触发方式（紧急回收），--load-gc-stress 是另一种（显式安全点
    # 上做完整一轮收集），两者都只该改 GC 节奏，不该改程序结果。
    stress_flags = ["--load-gc-stress"] if loadstress else []
    tmp = tempfile.mkdtemp(prefix="memcap_")
    total = ok = oom = mismatch = 0
    # **自检：这批帽到底卡到东西没有。**
    #   oom_hit  = 出现过 OOM 标记的 (用例,帽)；一个都没有 ⇒ 帽全在峰值之上
    #              ⇒ 这一轮的"压过了"是空的。
    #   recovered= 其中**输出与无帽逐字节相同**的那些 ⇒ "分配失败 → 紧急 full_gc →
    #              重试成功 → 语义不变"这条路真的走了一遍。这才是本张网的靶心：
    #              摘掉紧急重试（--negctl）之后这个数必须塌到 0。
    oom_hit = 0
    recovered = 0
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
                    oom_hit += 1
                    # OOM 标记出现过，但程序**照样跑完并给出同样的结果** ⇒
                    # 失败的那次分配被紧急回收救回来了（正是被检的契约）
                    if RETRY_RE.search(out):
                        recovered += 1
                    continue
                if "AddressSanitizer" in out:
                    print(f"差异 [{fn}] cap={cap}: asan 报告")
                    print("  " + "\n  ".join(out.splitlines()[:6]))
                    mismatch += 1
                    continue
                if RETRY_RE.search(out):
                    recovered += 1
                ok += 1
                succeeded_at[cap] = succeeded_at.get(cap, 0) + 1
                if strip_markers(out) != base:
                    mismatch += 1
                    if mismatch <= 4:
                        print(f"差异 [{fn}] cap={cap}")
                        print("  无帽:", repr(base[:200]))
                        print("  加帽:", repr(out[:200]))
    print(f"\n帽下用例 {total}：跑通 {ok}，OOM 跳过 {oom}，结果被改变 {mismatch}")
    print(f"其中报过 OOM {oom_hit} 次；压到“失败→紧急回收→重试成功”"
          f"这条路的用例 {recovered} 个")
    if not oom_hit:
        print("!! 这些帽一次都没触发失败路径 ⇒ 本张网这一轮是空的。"
              "帽要相对基线收紧（见 caps_from 的注释）")
    print("各帽跑通数：" + "  ".join(f"{c//1000}K={succeeded_at.get(c, 0)}"
                                     for c in caps))
    if not oom_hit:
        return 3
    if negctl:
        # **判据是 recovered 而不是跑通数**：摘掉重试后"跑通"的口径会变（少了
        # 一次紧急 GC 反而更省内存，跑通数甚至可能上升），只有"失败后被救回"
        # 这一项必须塌掉——它就是被摘掉的那条机制。
        print(f"\n[negctl] 摘掉紧急重试后：触发失败 {oom_hit}，"
              f"被救回且结果不变 {recovered}（必须是 0，否则重试没被摘干净）")
        return 0 if recovered == 0 else 4
    if recovered == 0 and not (tight or loadstress):
        # tight / load-stress 两档的靶区是**加载期**（用例几乎必然 OOM，见
        # TIGHT_CAPS 的注释），那一段本来就不该有"重试成功"，不套这条判据。
        print("!! 一次都没压到\u201c分配失败→紧急回收→重试成功\u201d那条路 ⇒ 这一轮的"
              "\u201c压过了\u201d是空的（收紧帽：见 caps_from）")
        return 3
    return 1 if mismatch else 0


if __name__ == "__main__":
    sys.exit(main())
