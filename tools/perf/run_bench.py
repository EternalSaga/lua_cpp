#!/usr/bin/env python3
"""lua_cpp vs 参考 Lua 5.5.1 的性能对拍（**测量装置**，不进 ./test.sh）。

方法学（都是这个仓库付过学费的，见 git:AGENTS.md §4 / git:PLAN.md 切片 15）：
  * 两侧跑同一份源码，只差基常量 B（gen_bench.py），**输出必须逐字节相同**，
    否则那一格是"比的不是同一件事"，单独列出、不进汇总。
  * A/B 交替跑，每格取 **min**：均值会被别的进程污染。
  * 比值 = ours/ref。目标线（PLAN §0.1）：不慢于参考 20% ⇒ 比值 ≤ 1.2。

用法:  python3 run_bench.py [--rounds=5] [--only=a,b] [--bin=PATH] [--tag=名字]
"""
import argparse
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
# 语料是**生成物**，不落进仓库（与 gen_bench.py 同一个路径口径，改一处要改两处就一定会腐）
GEN = os.environ.get("PERF_GEN", os.path.join("/tmp", "opencode", "perf", "gen"))
import pathlib
ROOT = str(pathlib.Path(__file__).resolve().parents[2])
REF_LUA = os.path.join(open(os.path.join(ROOT, "tools", ".refdir")).read().strip(),
                       "src", "lua")
TIMEOUT = 180


def run(cmd):
    t0 = time.perf_counter()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=TIMEOUT)
        return time.perf_counter() - t0, (p.stdout + p.stderr).strip(), p.returncode
    except subprocess.TimeoutExpired:
        return TIMEOUT, "<timeout>", -1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="")
    ap.add_argument("--rounds", type=int, default=5)
    # 可以重复：--bin=A --tag=base --bin=B --tag=fast。多个二进制时**同一个
    # 语料上交替跑**，这样机器噪声对每一侧一样（切片 15 的教训：单跑的数字
    # 能把 0% 的改动读成慢 12%）。
    ap.add_argument("--bin", action="append", default=[])
    ap.add_argument("--tag", action="append", default=[])
    ap.add_argument("--json", default="")
    a = ap.parse_args()

    bins = a.bin or [os.path.join(ROOT, "build", "luacpp")]
    tags = a.tag or ["ours"]
    if len(tags) == 1 and len(bins) > 1:
        tags = tags * len(bins)
    if len(tags) != len(bins):
        sys.exit("--bin 与 --tag 数量要配对（或只给一个 --tag）")

    names = sorted(f[:-4] for f in os.listdir(os.path.join(GEN, "ours"))
                   if f.endswith(".lua"))
    if a.only:
        want = set(a.only.split(","))
        names = [n for n in names if n in want]

    best = {n: {"ref": 1e9, **{t: 1e9 for t in tags}} for n in names}
    bad = {}
    for _ in range(a.rounds):
        for n in names:
            d1, o1, rc1 = run([REF_LUA, os.path.join(GEN, "ref", n + ".lua")])
            got = []
            for b, t in zip(bins, tags):
                d2, o2, rc2 = run([b, os.path.join(GEN, "ours", n + ".lua")])
                got.append((t, d2, o2, rc2))
            if rc1 != 0 or any(rc != 0 for _, _, _, rc in got):
                bad[n] = f"退出码 ref={rc1} " + " ".join(
                    f"{t}={rc}" for t, _, _, rc in got)
                continue
            if any(o != o1 for _, _, o, _ in got):
                bad[n] = f"输出不同 ref={o1[:60]!r} " + " ".join(
                    f"{t}={o[:60]!r}" for t, _, o, _ in got)
                continue
            bad.pop(n, None)
            best[n]["ref"] = min(best[n]["ref"], d1)
            for t, d2, _, _ in got:
                best[n][t] = min(best[n][t], d2)

    rows = [(n, best[n]) for n in names if n not in bad]
    hdr = f"{'bench':<12} {'ref(s)':>9}" + "".join(f" {t:>11}" for t in tags)
    print("\n" + hdr + "".join(f" {'vs ref/' + t:>14}" for t in tags))
    print("-" * (len(hdr) + 14 * len(tags)))

    def key(row):
        return max(row[1][t] / row[1]["ref"] for t in tags)

    for n, b in sorted(rows, key=key, reverse=True):
        cells = "".join(f" {b[t]:11.3f}" for t in tags)
        ratios = "".join(f" {b[t] / b['ref']:13.2f}x" for t in tags)
        print(f"{n:<12} {b['ref']:9.3f}{cells}{ratios}")
    if bad:
        print("\n无效格子（不参与汇总）：")
        for n, why in sorted(bad.items()):
            print(f"  {n:<12} {why}")
    if rows:
        tr = sum(b["ref"] for _, b in rows)
        for t in tags:
            to = sum(b[t] for _, b in rows)
            geo = 1.0
            for _, b in rows:
                geo *= b[t] / b["ref"]
            geo **= 1.0 / len(rows)
            print(f"[{t}] 合计 ref={tr:.2f}s ours={to:.2f}s  总比值={to/tr:.2f}x  "
                  f"几何均值={geo:.2f}x  格子={len(rows)}")
        if a.json:
            json.dump(dict(rows), open(a.json, "w"), indent=1)


main()
