#!/usr/bin/env python3
"""difftest — 差分 harness 编排器。

阶段 A（本次）：参考端自洽性——同 seed 双跑必须逐字节一致（固定 seed 策略
成立）；异 seed 的 pairs 顺序允许漂移（串哈希随 seed），len/成员行必须稳定
（哈希无关观测面）。
阶段 B（M2b UTable 落地后）：同一日志喂 ourdriver（本侧 Collector/UTable），
order 模式全逐字节对拍；mixed 模式对拍 len/成员/取值（键经 k→k-1 映射）。

产物：tests/diff/data/NNN.<mode>.log + .ref —— M2b 的固定语料。
"""
import os
import subprocess
import sys

from testconfig import load_config, net_value, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
CFG = None
REFDIR = None
REFDRIVER = os.path.join(HERE, "refdriver")
OURLIB = None
OURDRIVER = None
DATA = os.path.join(HERE, "..", "..", "tests", "diff", "data")
SEED = "5EED1234"          # 对拍主 seed（双方共用）
ALTSEED = "ABCD0001"       # 异 seed（漂移容许性检验）
OPGEN = os.path.join(HERE, "opgen.py")
TIMEOUT = 60


def init_config(argv):
    """参数进配置层；**seed 必须两侧共用**，所以它是"一次设定"而不是旋钮。"""
    global CFG, REFDIR, OURLIB, OURDRIVER, SEED, ALTSEED, TIMEOUT
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    REFDIR = str(CFG.refdir())
    OURLIB = str(CFG.path("paths.build"))
    OURDRIVER = os.path.join(OURLIB, "ourdriver")
    net = CFG.net("difftest")
    SEED = str(net_value(CFG, "difftest", "seed", argv=rest, default=SEED))
    ALTSEED = str(net_value(CFG, "difftest", "alt_seed", argv=rest,
                            default=ALTSEED))
    TIMEOUT = int(net.get("timeout_s", 60))
    return rest


def run_driver(driver: str, seed: str, log: str) -> str:
    p = subprocess.run([driver, seed], input=log, capture_output=True,
                       text=True, timeout=TIMEOUT)
    if p.returncode != 0:
        raise RuntimeError(f"driver {driver} rc={p.returncode}: {p.stderr[:200]}")
    return p.stdout


def stable_lines(out: str) -> list[str]:
    """seed 无关稳定面：V 行 + K 行多重集（排序）。
    **N 行（#t）不在其中**——hash_search 消费 seed 做随机探测，有洞表的
    #t 是"任一合法 border"，随 seed 变（ltable.c:1241，陷阱 #1 的连带面）。
    跨侧对拍（阶段 B）：order 模式双方同 seed 且哈希部分全同 → N 可比；
    mixed 模式整数键平移改变哈希部分 → 探测序列合法地不同 → N 不可比。"""
    ks, rest = [], []
    for ln in out.splitlines():
        (ks if ln.startswith("K ") else rest).append(ln)
    return sorted(ks) + [x for x in rest if not x.startswith("N ")]


# ---------- 阶段 B：方言平移 ----------
def to_dialect(log: str) -> str:
    """参考日志 → 本侧日志：整数**键** k→k-1（值与 float/串/bool 不动）。"""
    out = []
    for ln in log.splitlines():
        p = ln.split()
        if p and p[0] in ("s", "g") and len(p) > 1 and p[1].startswith("i:"):
            p[1] = f"i:{int(p[1][2:]) - 1}"
        out.append(" ".join(p))
    return "\n".join(out) + "\n"


def from_dialect(out: str) -> str:
    """本侧输出 → 参考系：K 行整数键 x→x+1（V 行值是数据，不平移）。"""
    res = []
    for ln in out.splitlines():
        if ln.startswith("K i:"):
            res.append(f"K i:{int(ln[4:]) + 1}")
        else:
            res.append(ln)
    return "\n".join(res) + "\n"


def compare(mode: str, ref: str, our: str):
    """order：全量逐字节。mixed：V 行逐行 + K 行多重集（N 行不可比，跳过）。"""
    if mode == "order":
        return ref == our
    rk = sorted(l for l in ref.splitlines() if l.startswith("K "))
    ok = sorted(l for l in our.splitlines() if l.startswith("K "))
    rv = [l for l in ref.splitlines() if l.startswith("V ")]
    ov = [l for l in our.splitlines() if l.startswith("V ")]
    return rk == ok and rv == ov


def main(argv=None) -> int:
    argv = init_config(sys.argv[1:] if argv is None else argv)
    os.makedirs(DATA, exist_ok=True)
    fails = 0
    nlogs = int(net_value(CFG, "difftest", "nlogs", argv=argv,
                          env=("DIFF_NLOGS",), default="24"))
    for i in range(nlogs):
        mode = "order" if i % 2 == 0 else "mixed"
        log = subprocess.run(
            [sys.executable, OPGEN, "--seed", str(1000 + i), "--mode", mode],
            capture_output=True, text=True, check=True).stdout + "\n"
        base = os.path.join(DATA, f"{i:03d}.{mode}")
        open(base + ".log", "w").write(log)
        out1 = run_driver(REFDRIVER, SEED, log)
        open(base + ".log.ref", "w").write(out1)
        # A1: 同 seed 双跑逐字节一致（确定性）
        out2 = run_driver(REFDRIVER, SEED, log)
        if out1 != out2:
            print(f"FAIL[{i}:{mode}] 同 seed 双跑不一致——固定 seed 策略破产")
            fails += 1
            continue
        # A2: 异 seed 下稳定面（成员/len/取值）不变
        out3 = run_driver(REFDRIVER, ALTSEED, log)
        if stable_lines(out1) != stable_lines(out3):
            print(f"FAIL[{i}:{mode}] 异 seed 稳定面漂移（成员/len/V 行）")
            fails += 1
            continue
        # B: 跨侧对拍（本侧 Collector/UTable，方言平移后）
        dlog = to_dialect(log)
        our = from_dialect(run_driver(OURDRIVER, SEED, dlog))
        open(base + ".log.our", "w").write(our)
        if not compare(mode, out1, our):
            print(f"FAIL[{i}:{mode}] 跨侧对拍不一致")
            rl, ol = out1.splitlines(), our.splitlines()
            for ln in range(max(len(rl), len(ol))):
                a = rl[ln] if ln < len(rl) else "<eof>"
                b = ol[ln] if ln < len(ol) else "<eof>"
                if a != b or mode == "mixed":
                    if a != b:
                        print(f"  L{ln}: ref|{a}\n       our|{b}")
                        if ln > 40:
                            break
            fails += 1
            continue
        ndrift = sum(1 for a, b in zip(out1.splitlines(), out3.splitlines())
                     if a != b)
        print(f"ok[{i:03d}:{mode}] lines={len(out1.splitlines())} "
              f"seed漂移行={ndrift} 跨侧对拍=一致")
    print(f"== difftest A+B: {'全部通过' if fails == 0 else str(fails) + ' 失败'} ==")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
