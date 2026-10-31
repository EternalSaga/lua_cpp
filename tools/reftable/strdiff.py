#!/usr/bin/env python3
"""strdiff — 字符串位置差分编排（ADR-0009 站点清单的验证面）。

映射（参考 1-based ↔ 方言 0-based）：
  输入位置：p>0 → p-1；p≤0 → p（0 与负数两侧语义重合：0=参考特例→首、
  -k=倒数）；"n" 透传。
  find 输出：参考闭区间 (s,e) ↔ 方言半开 [s-1, e)——本侧 s+1 映回。
  u/b 输出为字符串/字节值，直接比。

参数：`--seeds=5,17,23 --per=800`；也读 `[nets.strdiff]`，旧变量
`STR_SEEDS/STR_N` 仍生效。
"""
import os
import subprocess
import sys

from testconfig import load_config, net_value, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
CFG = None
STRDRIVER = os.path.join(HERE, "strdriver")
OURSTR = None
TIMEOUT = 120


def init_config(argv):
    global CFG, OURSTR, TIMEOUT
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    OURSTR = os.path.join(str(CFG.path("paths.build")), "ourstr")
    TIMEOUT = int(net_value(CFG, "strdiff", "timeout_s", argv=rest, default=120))
    return rest


def shift(tok: str) -> str:
    if tok == "n":
        return tok
    p = int(tok)
    return str(p - 1 if p > 0 else p)


def to_dialect(log: str) -> str:
    out = []
    for ln in log.splitlines():
        p = ln.split()
        if p and p[0] in ("u", "b") and len(p) == 4:
            p[2], p[3] = shift(p[2]), shift(p[3])
        elif p and p[0] == "f" and len(p) == 4:
            p[3] = shift(p[3])
        out.append(" ".join(p))
    return "\n".join(out) + "\n"


def from_dialect(out: str) -> str:
    res = []
    for ln in out.splitlines():
        p = ln.split()
        if p[0] == "F" and len(p) == 3:
            res.append(f"F {int(p[1]) + 1} {p[2]}")  # 半开→闭（参考系）
        else:
            res.append(ln)
    return "\n".join(res) + "\n"


def run(drv: str, inp: str) -> list[str]:
    r = subprocess.run([drv], input=inp, capture_output=True, text=True,
                       timeout=TIMEOUT)
    if r.returncode != 0:
        raise RuntimeError(f"{drv} rc={r.returncode}: {r.stderr[:300]}")
    return r.stdout.splitlines()


def main(argv=None) -> int:
    argv = init_config(sys.argv[1:] if argv is None else argv)
    n = str(net_value(CFG, "strdiff", "per", argv=argv, env=("STR_N",),
                      default="800"))
    seeds = str(net_value(CFG, "strdiff", "seeds", argv=argv,
                          env=("STR_SEEDS",), default="5,17,23"))
    fails = 0
    for seed in seeds.split(","):
        cases = subprocess.run(
            [sys.executable, os.path.join(HERE, "strgen.py"),
             "--seed", seed, "--n", n],
            capture_output=True, text=True, check=True).stdout
        ref = run(STRDRIVER, cases)
        our = from_dialect("\n".join(run(OURSTR, to_dialect(cases))))
        our = our.splitlines()
        if len(ref) != len(our):
            print(f"FAIL[seed={seed}] 行数 {len(ref)} vs {len(our)}")
            fails += 1
            continue
        bad = 0
        cl = cases.splitlines()
        for ln, (a, b) in enumerate(zip(ref, our)):
            if a != b:
                bad += 1
                if bad <= 8:
                    print(f"FAIL[{seed}] L{ln} case[{cl[ln][:70]}]\n"
                          f"  ref|{a[:90]}\n  our|{b[:90]}")
        print(f"seed={seed}: {len(ref) - bad}/{len(ref)} 一致")
        fails += 1 if bad else 0
    print("== strdiff:", "全部通过 ==" if not fails else f"{fails} 组失败 ==")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
