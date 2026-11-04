#!/usr/bin/env python3
"""逐格核对"两侧做的是同一份工作"：用计数钩子量**VM 指令条数**。

为什么需要它：run_bench.py 只验"输出逐字节相同"。输出相同**不等于**指令数相同
——`t[i + 0]` 在本侧会被常量折叠掉一次加法，参考侧 `t[i + 1]` 折不掉，于是
参考多做功、比值偏乐观。这一格子的偏差没人看得见，直到有人拿它当结论。

做法：给语料套一层 `debug.sethook(f, "c", 1000)` 的计数前缀，两侧各跑一次，
读回同一个数。钩子函数自己那几条指令两侧同形（同一份源码），所以**偏差对称**，
而我们要的是"两侧是否相等"，不是绝对精确。

用法: python3 tools/perf/instr_audit.py [--only=a,b]
"""
import os
import pathlib
import subprocess
import sys

ROOT = str(pathlib.Path(__file__).resolve().parents[2])
REF_LUA = os.path.join(open(os.path.join(ROOT, "tools", ".refdir")).read().strip(),
                       "src", "lua")
OUR_LUA = os.path.join(ROOT, os.environ.get("LUACPP_BUILD_NAME", "build"), "luacpp")
GEN = os.environ.get("PERF_GEN", os.path.join("/tmp", "opencode", "perf", "gen"))

# **步长必须是 1。** 实测（2026-11-04）步长 1000 时计数钩子会**每次调用 Lua
# 函数只触发一次**：`for i=1,1000 do s = f(s) end` 真值是 7010 条指令，按步长
# 1000 数出来是 1,001,000（虚高 143 倍），而纯 FORLOOP 只虚高 2 倍。也就是说
# 虚高倍数**随形状变**，两侧同形时比值仍然对（EXTRAARG 那条偏差就是这么抓到
# 的），但绝对值没有意义，且"每格差几条"这种判据会被彻底淹没。
# 步长 1 数得准（7010 / 1009 都对），代价是每条指令一次钩子 ⇒ 语料要缩小
# （gen_bench.py 的 PERF_AUDIT=1）。
PRE = ('local n = 0\n'
       'debug.sethook(function() n = n + 1 end, "c", 1)\n')
POST = '\ndebug.sethook()\nprint("N", n)\n'


def count(binary, path):
    src = open(path).read()
    body = "\n".join(ln for ln in src.splitlines() if not ln.startswith("print("))
    tmp = path + ".cnt"
    open(tmp, "w").write(PRE + body + POST)
    try:
        p = subprocess.run([binary, tmp], capture_output=True, text=True, timeout=300)
    finally:
        os.unlink(tmp)
    out = p.stdout.strip().split("\t")
    return int(out[1]) if len(out) == 2 and out[0] == "N" else None


def main():
    only = {x for a in sys.argv if a.startswith("--only=")
            for x in a.split("=", 1)[1].split(",") if x}
    ours = next((a.split("=", 1)[1] for a in sys.argv if a.startswith("--bin=")),
                os.path.join(ROOT, os.environ.get("LUACPP_BUILD_NAME", "build"), "luacpp"))
    names = sorted(f[:-4] for f in os.listdir(os.path.join(GEN, "ours"))
                   if f.endswith(".lua"))
    if only:
        names = [n for n in names if n in only]
    print(f"{'bench':<12} {'ref 指令':>14} {'本侧指令':>14} {'差':>8}")
    print("-" * 52)
    bad = 0
    for n in names:
        r = count(REF_LUA, os.path.join(GEN, "ref", n + ".lua"))
        o = count(ours, os.path.join(GEN, "ours", n + ".lua"))
        if r is None or o is None:
            print(f"{n:<12} 数不出来 ref={r} ours={o}")
            bad += 1
            continue
        d = (o - r) / max(1, r)
        flag = "" if d == 0 else "   <<< 比值不可信（两侧指令数不同）"
        bad += d != 0
        print(f"{n:<12} {r:14d} {o:14d} {100*d:+7.2f}%{flag}")
    print(f"\n{'两测的指令数逐格相等（步长 1，要求精确相等）' if bad == 0 else f'{bad} 格不等'}")
    return 1 if bad else 0


sys.exit(main())
