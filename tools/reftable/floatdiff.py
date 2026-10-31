#!/usr/bin/env python3
"""floatdiff — 浮点 I/O 差分编排：floatgen → {floatdriver, ourfloat} → 逐字节。

引擎可换性证明面（ADR-0009）：本 fuzz 在 snprintf/strtod 后端下转绿后，
M7 换 dragon4/fast_float 后端必须**原样重跑**通过——算法层零改动即安全。

参数：`--seeds=7 --per=400`；也读 `[nets.floatdiff]`，旧变量 `FLOAT_SEED/FLOAT_N`
仍生效（`FLOAT_SEED` 只取一个种子，与旧行为一致）。
"""
import os
import subprocess
import sys

from testconfig import load_config, net_value, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
CFG = None
FLOATDRIVER = os.path.join(HERE, "floatdriver")
OURFLOAT = None
TIMEOUT = 120


def init_config(argv):
    global CFG, OURFLOAT, TIMEOUT
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    OURFLOAT = os.path.join(str(CFG.path("paths.build")), "ourfloat")
    TIMEOUT = int(net_value(CFG, "floatdiff", "timeout_s", argv=rest,
                            default=120))
    return rest


def main(argv=None) -> int:
    argv = init_config(sys.argv[1:] if argv is None else argv)
    n = str(net_value(CFG, "floatdiff", "per", argv=argv, env=("FLOAT_N",),
                      default="400"))
    # 旧变量是单种子；配置里的 seeds 取第一个，语义不变（这张网本来就跑一颗）。
    seeds = str(net_value(CFG, "floatdiff", "seeds", argv=argv,
                          env=("FLOAT_SEED",), default="7"))
    seed = str(seeds.split(",")[0]).split("-")[0]
    cases = subprocess.run(
        [sys.executable, os.path.join(HERE, "floatgen.py"),
         "--seed", seed, "--n", n],
        capture_output=True, text=True, check=True).stdout
    inp = "\n".join(cases.splitlines()) + "\n"
    outs = []
    for drv in (FLOATDRIVER, OURFLOAT):
        p = subprocess.run([drv], input=inp, capture_output=True, text=True,
                           timeout=TIMEOUT)
        if p.returncode != 0:
            print(f"driver {drv} rc={p.returncode}: {p.stderr[:200]}")
            return 1
        outs.append(p.stdout.splitlines())
    ref, our = outs
    if len(ref) != len(our):
        print(f"FAIL 行数不同 ref={len(ref)} our={len(our)}")
        return 1
    bad = 0
    clines = inp.splitlines()
    for ln, (a, b) in enumerate(zip(ref, our)):
        if a != b:
            bad += 1
            if bad <= 10:
                print(f"FAIL L{ln} case[{clines[ln][:60]}]\n  ref|{a}\n  our|{b}")
    total = len(ref)
    print(f"== floatdiff: {total - bad}/{total} 一致 ==")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
