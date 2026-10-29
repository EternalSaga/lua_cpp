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

HERE = os.path.dirname(os.path.abspath(__file__))
REFDIR = open(os.path.join(HERE, "..", ".refdir")).read().strip()
REFDRIVER = os.path.join(HERE, "refdriver")
DATA = os.path.join(HERE, "..", "..", "tests", "diff", "data")
SEED = "5EED1234"          # 对拍主 seed（双方共用）
ALTSEED = "ABCD0001"        # 异 seed（漂移容许性检验）
OPGEN = os.path.join(HERE, "opgen.py")


def run_driver(driver: str, seed: str, log: str) -> str:
    p = subprocess.run([driver, seed], input=log, capture_output=True,
                       text=True, timeout=60)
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


def main() -> int:
    os.makedirs(DATA, exist_ok=True)
    fails = 0
    nlogs = int(os.environ.get("DIFF_NLOGS", "24"))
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
        ndrift = sum(1 for a, b in zip(out1.splitlines(), out3.splitlines())
                     if a != b)
        print(f"ok[{i:03d}:{mode}] lines={len(out1.splitlines())} "
              f"seed漂移行={ndrift}（pairs 序随 seed，预期>0）")
    print(f"== difftest 阶段A: {'全部通过' if fails == 0 else str(fails) + ' 失败'} ==")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
