#!/usr/bin/env python3
"""把"每条字节码执行多少机器指令"**拆到逐个操作码**。

为什么需要它：run_bench 只说"本侧整体慢 N 倍"，`perf stat` 只说"每条字节码
148 条机器指令 vs 参考 36"。要知道该改哪条指令，得把每格的成本归到操作码上。

两个数分别怎么来（**这是本工具唯一不显然的地方**）：
  * **字节码条数**：`debug.sethook(f,"c",1)` 数。实测 Lua 在跑钩子函数自己时
    不计数（否则步长 1 会自递归），所以这个数就是程序的字节码条数，不含钩子。
  * **机器指令数**：`perf stat -e instructions` 跑**不带钩子**的同一份程序。
    带钩子去量会把钩子自己的机器指令算进来。
  * 两边都减掉"进程启动 + 建 VM + 开库"的常数（用同侧的空程序现量）。

**这个工具量的是指令条数，不是时间** ⇒ 不受别的进程抢 CPU 影响，可以在
`./test.sh negctl` 跑着的时候用。（时间类的判据一律不许在这种时候量。）

用法: python3 tools/perf/opcode_cost.py [--only=a,b]
"""
import os
import pathlib
import subprocess
import sys

ROOT = str(pathlib.Path(__file__).resolve().parents[2])
REF_LUA = os.path.join(open(os.path.join(ROOT, "tools", ".refdir")).read().strip(),
                       "src", "lua")
OUR_LUA = os.path.join(ROOT, os.environ.get("LUACPP_BUILD_NAME", "build"), "luacpp")
N = int(os.environ.get("OPCODE_N", "2000000"))
NHOOK = int(os.environ.get("OPCODE_NHOOK", "20000"))  # 步长 1 的钩子只能在小 N 上跑
TMP = "/tmp/opencode/perf/opcode"

# 每格：名字 → 循环体（{B} = 索引基，本侧 0 / 参考 1）
SHAPES = {
    "空循环":       "end",
    "MOVE":         "s = s end",
    "ADDI+MMBIN":   "s = s + 1 end",
    "ADDK":         "s = s + K end",
    "ADD(两局部)":  "s = s + q end",
    "MUL+IDIV":     "s = s * 3 + s // 5 end",
    "MOD":          "s = s % 7 end",
    "GETFIELD":     "s = o.alpha end",
    "SETFIELD":     "o.alpha = s end",
    "GETI(数组)":   "s = t[i + {B}] end",
    "SETI(数组)":   "t[i + {B}] = s end",
    "GETTABLE":     "s = t[k] end",
    "SETTABLE":     "t[k] = s end",
    "LEN":          "s = #t end",
    "NEWTABLE":     "local u = {s} end",
    "CALL(Lua)":    "f(s) end",
    "CALL(C库)":    "tonumber(s) end",
    "SELFCALL":     "o:m() end",
    "CONCAT":       "s = #('a' .. 'b') end",
    "TBL构造":      "local u = {1, 2, 3} end",
    "IF分支":       "if s > 0 then s = 1 else s = 2 end end",
    "VARARG转发":   "g(1, 2, 3, 4) end",
}

PRELUDE = """local K = 7
local t = {}
for j = 0, 63 do t[j + {B}] = j end
local o = {alpha = 1, m = function(self) return 1 end}
local q = 2
local s = 0
local function f(x) return x end
local function g(...) return select('#', ...) end
"""


def body(src, base, n):
    out = PRELUDE + f"for i = 1, {n} do " + src
    return out.replace("{B}", str(base))


def run(cmd):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=900)
    return p.stdout


def perf_instr(binary, path):
    out = subprocess.run(["perf", "stat", "-e", "instructions", binary, path],
                         capture_output=True, text=True, timeout=900).stderr
    for ln in out.splitlines():
        f = ln.split()
        # 事件名带修饰后缀（perf 在这台机器上打的是 `instructions:u`）
        if len(f) >= 2 and f[0].isdigit() and f[1].split(":")[0] == "instructions":
            return int(f[0])
    raise RuntimeError(f"读不到 instructions:\n{out[:300]}")


def hook_count(binary, path):
    src = open(path).read()
    tmp = path + ".cnt"
    open(tmp, "w").write('local n = 0\ndebug.sethook(function() n = n + 1 end, "c", 1)\n'
                         + src + '\ndebug.sethook()\nio.write(n)\n')
    out = run([binary, tmp])
    os.unlink(tmp)
    return int(out.strip() or -1)


def main():
    os.makedirs(TMP, exist_ok=True)
    only = {x for a in sys.argv if a.startswith("--only=")
            for x in a.split("=", 1)[1].split(",") if x}
    sides = (("ref", REF_LUA, 1), ("ours", OUR_LUA, 0))

    # 启动常数：同侧跑一个几乎什么都不做的程序
    base = {}
    for side, bin_, b in sides:
        p = f"{TMP}/_nil_{side}.lua"
        open(p, "w").write("local x = 1\n")
        base[side] = perf_instr(bin_, p)

    print(f"{'形状':<14} {'字节码/轮':>10} {'参考 机器/条':>12} {'本侧 机器/条':>12} {'倍数':>8}")
    print("-" * 60)
    rows = []
    for name, src in SHAPES.items():
        if only and name not in only:
            continue
        r = {}
        for side, bin_, b in sides:
            # ① 字节码条数用小 N（步长 1 的钩子每条指令跑一次钩子函数，太慢）
            p_small = f"{TMP}/_s_{name}_{side}.lua"
            open(p_small, "w").write(body(src, b, NHOOK) + "\n")
            p_pre = f"{TMP}/_pre_{side}.lua"
            if not os.path.exists(p_pre):
                open(p_pre, "w").write(PRELUDE.replace("{B}", str(b)) + "\n")
            c_loop = hook_count(bin_, p_small)
            c_pre = hook_count(bin_, p_pre)
            per_iter = (c_loop - c_pre) / NHOOK
            # ② 机器指令用大 N（前奏成本与 N 无关，直接沿用小数目的前奏条数）
            p_big = f"{TMP}/_b_{name}_{side}.lua"
            open(p_big, "w").write(body(src, b, N) + "\n")
            m = perf_instr(bin_, p_big) - base[side]
            total_bc = c_pre + N * per_iter
            r[side] = (per_iter, m / max(1.0, total_bc))
        ratio = r["ours"][1] / max(0.01, r["ref"][1])
        rows.append((ratio, name, r["ref"][0], r))
    for ratio, name, per_iter, r in sorted(rows, reverse=True):
        print(f"{name:<14} {per_iter:10.1f} {r['ref'][1]:12.1f} {r['ours'][1]:12.1f} {ratio:8.2f}x")
    print(f"\n（启动常数 参考 {base['ref']:,} / 本侧 {base['ours']:,} 条机器指令；"
          f"字节码用小 N={NHOOK:,} 数、机器指令用大 N={N:,} 量）")
    print("倍数 > 1 = 本侧每条字节码比参考多执行机器指令。"
          "'空循环' 那行是分发骨架的底线，它高就说明钱花在取指-分发本身。")


main()
