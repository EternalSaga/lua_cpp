#!/usr/bin/env python3
"""量插桩档的**每条变异边际成本**，并拆出 caps 探针的贡献。

为什么用"两次不同规模的调用取斜率"而不是"逐条跑取平均"：negctl 每次启动都要
跑预检（干净构建上每个窄探针都必须安静，含 caps 的二分包络 + 最多 400 档细扫），
那是一次性成本。逐条跑会把它摊到每条上，得出一个虚高的"每条成本"——正是我
上一轮把 5.4s 当成普遍值的那个错的来源。
"""
import json
import statistics
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))

INSTR = "/tmp/opencode/bneg"


def run(names, tag):
    out = Path(f"/tmp/opencode/pc_{tag}.json")
    if out.exists():
        out.unlink()
    t0 = time.monotonic()
    r = subprocess.run(
        [sys.executable, str(ROOT / "tools/reftable/negctl.py"),
         f"--instrumented={INSTR}", f"--only={','.join(names)}",
         f"--emit-verdicts={out}"],
        cwd=str(ROOT), capture_output=True, text=True, timeout=7200)
    dt = time.monotonic() - t0
    v = json.loads(out.read_text()) if out.exists() else {}
    return dt, v


def main() -> int:
    import negctl
    negctl.init_config([])
    ids = sorted(negctl.instrumented_ids())
    by = {m["name"]: m for m in negctl.MUTATIONS}
    caps = [n for n in ids
            if any(p.startswith("cap-") or "scratch" in p
                   for p in set(by[n].get("probes", []))
                   | set(by[n].get("blind", [])))]
    plain = [n for n in ids if n not in set(caps)]
    print(f"可插桩 {len(ids)} 条：caps 类 {len(caps)}，普通 {len(plain)}")

    def slope(pool, tag):
        a, _ = run(pool[:10], tag + "a")
        b, _ = run(pool[:30], tag + "b")
        per = (b - a) / 20
        print(f"  {tag:8s} 10 条 {a:6.1f}s   30 条 {b:6.1f}s"
              f"   ⇒ 边际 {per:5.2f}s/条")
        return per

    print("\n=== 插桩档边际成本（斜率法，剥掉一次性预检）===")
    p_plain = slope(plain, "普通") if len(plain) >= 30 else None
    p_caps = slope(caps, "caps") if len(caps) >= 30 else None

    print("\n=== 源码变异档同法对照 ===")
    # 不带 --instrumented：走改码 + 增量重建
    def slope_src(names_, tag):
        a, _ = run_src(names_[:10], tag + "a")
        b, _ = run_src(names_[:30], tag + "b")
        per = (b - a) / 20
        print(f"  {tag:8s} 10 条 {a:6.1f}s   30 条 {b:6.1f}s"
              f"   ⇒ 边际 {per:5.2f}s/条")
        return per

    def run_src(names_, tag):
        out = Path(f"/tmp/opencode/pc_{tag}.json")
        if out.exists():
            out.unlink()
        t0 = time.monotonic()
        subprocess.run(
            [sys.executable, str(ROOT / "tools/reftable/negctl.py"),
             f"--only={','.join(names_)}", f"--emit-verdicts={out}"],
            cwd=str(ROOT), capture_output=True, text=True, timeout=7200)
        dt = time.monotonic() - t0
        v = json.loads(out.read_text()) if out.exists() else {}
        return dt, v

    s_plain = slope_src(plain, "普通") if len(plain) >= 30 else None

    n_instr, n_src = len(ids), 183 - len(ids)
    print(f"\n=== 全量投影 ===")
    if p_plain and s_plain:
        est = n_instr * p_plain + n_src * s_plain + 12
        print(f"  插桩 {n_instr} 条 × {p_plain:.2f}s"
              f" + 源码通道 {n_src} 条 × {s_plain:.2f}s + 构建 12s"
              f" = {est/60:.1f} 分钟")
        print(f"  （对照：纯源码变异档实测 42.8 分钟）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
