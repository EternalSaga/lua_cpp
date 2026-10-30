#!/usr/bin/env python3
"""mathdiff — 第十一张网：math 库差分对拍（M6 第六批）。

同一份程序（两侧只差 `SEL0`），参考跑真 math 库，本侧跑 `lua.libs` 的 mathlib，
逐字节比对输出。**没有位置映射**：math 库一个位置参数都没有，所以 matchdiff
那套"起点 +1 / 尾端点不动"在这里没有对象——这也是官方 `math.lua` 的表达式能
原样重放的原因。

**随机数不比值**（AGENTS §7 的决策）：`math.random`/`randomseed` 走"性质档"
（返回个数、类型、区间、重播、逐位均衡），错误消息照比。

用法：mathdiff.py [--seeds 1-6] [--per 400] [--official 200] [--keep]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传给 vmdriver
     （`VMFLAGS=--gc-gen` 就把这张网变成分代语料——上一批的加载期屏障正是
     这种档抓出来的，别只跑常规档）。
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
REFDIR = open(os.path.join(HERE, "..", ".refdir")).read().strip()
os.environ.setdefault("LUA_SEED", "0x55aa1234")  # 与 vmdiff/matchdiff 同种子
_REFRUN = os.path.join(REFDIR, "refrun")
REFLUA = _REFRUN if os.path.exists(_REFRUN) else os.path.join(REFDIR, "src", "lua")
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
VMDRIVER = os.path.join(BUILD, "vmdriver")
VMFLAGS = os.environ.get("VMFLAGS", "").split()
GEN = os.path.join(HERE, "mathgen.py")

# 错误消息的 chunk:line: 前缀（两侧 chunkname 不同、行号也可能差 1）
LOC = re.compile(r"^[^\x01:]*?:\d+: ")
# 兜底：万一某条消息里带了对象地址，两侧必然不同，归一化掉
ADDR = re.compile(r"0x[0-9a-fA-F]+")


def gen(side: str, seed: int, n: int, out: str, official: int) -> None:
    subprocess.run([sys.executable, GEN, "--seed", str(seed), "--n", str(n),
                    "--side", side, "--official", str(official), "--out", out],
                   check=True)


def run(cmd: list[str]) -> list[str]:
    # **binary + latin-1**：驱动会原样打印字符串实参的字节（含 NUL、0x80），
    # utf-8 解码会炸。latin-1 是 1 字节 ↔ 1 字符的双射，比对仍是逐字节。
    try:
        r = subprocess.run(cmd, capture_output=True, timeout=180)
    except subprocess.TimeoutExpired:
        return ["TIMEOUT"]
    out = r.stdout.decode("latin-1").splitlines()
    if r.returncode != 0 and not out:
        raise RuntimeError(f"{cmd} rc={r.returncode}: {r.stderr[:300]}")
    return out + [f"STDERR {ln}" for ln in r.stderr.decode("latin-1").splitlines()]


def norm(line: str) -> str:
    parts = line.split("\x01")
    tag = parts[1] if len(parts) > 1 else ""
    if tag == "X" and len(parts) > 2:
        parts[2] = ADDR.sub("ADDR", LOC.sub("", parts[2], count=1))
    return "\x01".join(parts)


def main() -> int:
    seedspec, per, official = "1-6", 400, 200
    keep = "--keep" in sys.argv
    for a in sys.argv[1:]:
        if a.startswith("--seeds="):
            seedspec = a.split("=", 1)[1]
        elif a.startswith("--per="):
            per = int(a.split("=", 1)[1])
        elif a.startswith("--official="):
            official = int(a.split("=", 1)[1])
    lo, _, hi = seedspec.partition("-")
    hi = hi or lo
    for path, hint in ((VMDRIVER, "cmake --build build --target vmdriver"),
                       (REFLUA, "bash tools/build_ref.sh")):
        if not os.path.exists(path):
            print(f"缺 {path}\n先跑：{hint}")
            return 2

    tmp = tempfile.mkdtemp(prefix="mathdiff_")
    refp = os.path.join(tmp, "ref.lua")
    ourp = os.path.join(tmp, "our.lua")
    total = fails = 0
    for seed in range(int(lo), int(hi) + 1):
        gen("ref", seed, per, refp, official)
        gen("our", seed, per, ourp, official)
        ref = [norm(x) for x in run([REFLUA, refp])]
        our = [norm(x) for x in run([VMDRIVER, *VMFLAGS, ourp])]
        bad = 0
        if len(ref) != len(our):
            print(f"FAIL[seed={seed}] 行数 {len(ref)} vs {len(our)}")
            bad += 1
        for ln, (a, b) in enumerate(zip(ref, our)):
            if a != b:
                bad += 1
                if bad <= 10:
                    print(f"FAIL[seed={seed}] L{ln}\n  ref|{a[:200]!r}\n"
                          f"  our|{b[:200]!r}")
        n = max(len(ref), len(our))
        total += n
        fails += bad
        print(f"seed={seed}: {n - bad}/{n} 行一致")
    print("== mathdiff:", "全部通过 ==" if not fails else f"{fails} 处差异 ==")
    if keep:
        print("语料：", tmp)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
