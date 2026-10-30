#!/usr/bin/env python3
"""namediff — 第十二张网：报错消息里的**函数名**（M6 第七批）。

对像不是某个库，而是 `luaL_argerror` 那条"名字从调用点推"的链（形状与理由见
namegen.py 的文档串）。**同一份程序喂两侧**（这里没有位置参数要平移），逐行比
`print` 出来的 `序号 \x01 结果` ；结果要么是 `OK:<值>`，要么是错误消息。

比对前剥两样东西：
  * 消息开头的 `chunk:line: ` 前缀——两侧 chunkname 不同（行号归 vmdiff 管）；
  * 对象地址 `0x...`——两侧必然不同。

用法：namediff.py [--seeds 1-6] [--per 200] [--keep]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传给 vmdriver
     （`VMFLAGS=--gc-stress --inv-check=8` 让名字解析走一遍 GC 压力档）。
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
GEN = os.path.join(HERE, "namegen.py")

LOC = re.compile(r"^[^\x01:]*?:\d+: ")
ADDR = re.compile(r"0x[0-9a-fA-F]+")


def gen(seed: int, n: int, out: str) -> None:
    subprocess.run([sys.executable, GEN, "--seed", str(seed), "--n", str(n),
                    "--out", out], check=True)


def run(cmd: list[str]) -> list[str]:
    try:
        r = subprocess.run(cmd, capture_output=True, timeout=180)
    except subprocess.TimeoutExpired:
        return ["TIMEOUT"]
    out = r.stdout.decode("latin-1").splitlines()
    err = r.stderr.decode("latin-1").splitlines()
    if r.returncode != 0 and not out:
        raise RuntimeError(f"{cmd} rc={r.returncode}: {(out + err)[:600]}")
    return out + [f"STDERR {ln}" for ln in err]


def norm(line: str) -> str:
    parts = line.split("\x01")
    if len(parts) > 1:
        parts[-1] = ADDR.sub("ADDR", LOC.sub("", parts[-1], count=1))
    return "\x01".join(parts)


def main() -> int:
    seedspec, per = "1-6", 200
    keep = "--keep" in sys.argv
    for a in sys.argv[1:]:
        if a.startswith("--seeds="):
            seedspec = a.split("=", 1)[1]
        elif a.startswith("--per="):
            per = int(a.split("=", 1)[1])
    lo, _, hi = seedspec.partition("-")
    hi = hi or lo
    for path, hint in ((VMDRIVER, "./build.sh"),
                       (REFLUA, "bash tools/build_ref.sh"),
                       (GEN, None)):
        if not os.path.exists(path):
            print(f"缺 {path}" + (f"\n先跑：{hint}" if hint else ""))
            return 2

    tmp = tempfile.mkdtemp(prefix="namediff_")
    prog = os.path.join(tmp, "cases.lua")
    total = fails = 0
    for seed in range(int(lo), int(hi) + 1):
        gen(seed, per, prog)
        ref = [norm(x) for x in run([REFLUA, prog])]
        our = [norm(x) for x in run([VMDRIVER, *VMFLAGS, prog])]
        bad = 0
        if len(ref) != len(our):
            print(f"FAIL[seed={seed}] 行数 {len(ref)} vs {len(our)}")
            bad += 1
        for ln, (a, b) in enumerate(zip(ref, our)):
            if a != b:
                bad += 1
                if bad <= 10:
                    print(f"FAIL[seed={seed}] L{ln}\n  ref|{a[:220]!r}\n"
                          f"  our|{b[:220]!r}")
        n = max(len(ref), len(our))
        total += n
        fails += bad
        print(f"seed={seed}: {n - bad}/{n} 行一致")
    print("== namediff:", "全部通过 ==" if not fails else f"{fails} 处差异 ==")
    if keep:
        print("语料：", tmp)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
