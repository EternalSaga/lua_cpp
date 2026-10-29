#!/usr/bin/env python3
"""floatdiff — 浮点 I/O 差分编排：floatgen → {floatdriver, ourfloat} → 逐字节。

引擎可换性证明面（ADR-0009）：本 fuzz 在 snprintf/strtod 后端下转绿后，
M7 换 dragon4/fast_float 后端必须**原样重跑**通过——算法层零改动即安全。
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REFDIR = open(os.path.join(HERE, "..", ".refdir")).read().strip()
FLOATDRIVER = os.path.join(HERE, "floatdriver")
OURFLOAT = os.path.join(
    os.environ.get("OURDIR", os.path.join(HERE, "..", "..", "build")), "ourfloat")


def main() -> int:
    n = os.environ.get("FLOAT_N", "400")
    seed = os.environ.get("FLOAT_SEED", "7")
    cases = subprocess.run(
        [sys.executable, os.path.join(HERE, "floatgen.py"),
         "--seed", seed, "--n", n],
        capture_output=True, text=True, check=True).stdout
    inp = "\n".join(cases.splitlines()) + "\n"
    outs = []
    for drv in (FLOATDRIVER, OURFLOAT):
        p = subprocess.run([drv], input=inp, capture_output=True, text=True,
                           timeout=120)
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
