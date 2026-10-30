#!/usr/bin/env python3
"""matchdiff — 第十张网：模式匹配器差分对拍（M6 第五批）。

同一批用例，参考侧跑**真 string.find/match/gmatch/gsub**，本侧跑
`lua.str` 的匹配器 + lua.libs 的胶水，逐字节比对。位置按机械映射换算：

    输入 init：p>0 → p-1；p<=0 原样（ADR-0009 站点 #1，与 strdiff 同一对）
    find 起点：本侧 +1 == 参考（方言去掉了那个 +1）
    find 终点：数值相同（参考的 1-based 闭区间端点 == 方言的半开区间尾端点）
    位置捕获 `()`：本侧 +1 == 参考（站点 #718）
    文本捕获 / gsub 结果 / 错误消息：原样比

**为什么专门一张网**：匹配器是一台带回溯的状态机，ADR-0009 剩下的两个出口
站点（#718、#814/815）都在它身上；PLAN §4 明确"必须配一张专门的差分网才敢
下手"。strdiff 只覆盖非匹配器面。

用法：matchdiff.py [--seeds 1-6] [--per 400] [--keep]
环境：LUACPP_BUILD 指定 build 目录（默认 build）；VMFLAGS 透传给 vmdriver
     （`VMFLAGS=--gc-stress` 就把这张网变成 GC 压力网）。
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
REFDIR = open(os.path.join(HERE, "..", ".refdir")).read().strip()
# 与 vmdiff 同理：参考侧用 refrun（锁 hash 种子），不用官方 CLI
os.environ.setdefault("LUA_SEED", "0x55aa1234")
_REFRUN = os.path.join(REFDIR, "refrun")
REFLUA = _REFRUN if os.path.exists(_REFRUN) else os.path.join(REFDIR, "src", "lua")
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
VMDRIVER = os.path.join(BUILD, "vmdriver")
VMFLAGS = os.environ.get("VMFLAGS", "").split()
GEN = os.path.join(HERE, "matchgen.py")

SEP = "\x01"
# 错误消息的 chunk:line: 前缀（两侧 chunkname 不同、行号差 1，剥掉再比）
LOC = re.compile(r"^[^\x01:]*?:\d+: ")


def gen(side: str, seed: int, n: int, out: str) -> None:
    subprocess.run([sys.executable, GEN, "--seed", str(seed), "--n", str(n),
                    "--side", side, "--out", out], check=True)


def run(cmd: list[str]) -> list[str]:
    # **binary + latin-1**：驱动直接打印主语字节（含 NUL 与 0x80），utf-8 解码
    # 会炸。latin-1 是 1 字节 ↔ 1 字符的双射，比对仍是逐字节，不做任何翻译。
    try:
        r = subprocess.run(cmd, capture_output=True, timeout=120)
    except subprocess.TimeoutExpired:
        return ["TIMEOUT"]
    out = r.stdout.decode("latin-1").splitlines()
    if r.returncode != 0 and not out:
        raise RuntimeError(f"{cmd} rc={r.returncode}: {r.stderr[:300]}")
    return out + [f"STDERR {ln}" for ln in r.stderr.decode("latin-1").splitlines()]


def _map_line(parts: list[str], bump: bool) -> str:
    """常规行是 `<编号> <标签> ...`；gmatch 中途报错的那条续行没有编号
    （它挂在上一条 G/C 之后），标签就在 parts[0]。两种都要认。"""
    if parts[0] == "X":  # 续行：X SEP msg SEP
        if len(parts) > 1:
            parts[1] = LOC.sub("", parts[1], count=1)
        return SEP.join(parts)
    tag = parts[1] if len(parts) > 1 else ""
    if bump and tag == "F" and len(parts) > 3 and parts[2] != "-":
        parts[2] = str(int(parts[2]) + 1)  # 起点：方言 0-based → 参考 1-based
    if tag == "X" and len(parts) > 2:
        parts[2] = LOC.sub("", parts[2], count=1)
        return SEP.join(parts)
    for i, p in enumerate(parts):
        # 位置捕获：'p' 后面那个字段是位置数字（find 的两个位置是纯数字字段，
        # 上面已经处理，不会走到这里）
        if bump and p == "p" and i + 1 < len(parts):
            try:
                parts[i + 1] = str(int(parts[i + 1]) + 1)
            except ValueError:
                pass
    return SEP.join(parts)


def map_our(line: str) -> str:
    """本侧（方言）输出 → 参考系，逐字段机械映射。"""
    return _map_line(line.split(SEP), bump=True)


def strip_ref(line: str) -> str:
    """参考侧只做一件事：剥错误消息的 chunk:line: 前缀（无需映射）。"""
    return _map_line(line.split(SEP), bump=False)


def main() -> int:
    seedspec, per, keep = "1-6", 400, "--keep" in sys.argv
    for a in sys.argv[1:]:
        if a.startswith("--seeds="):
            seedspec = a.split("=", 1)[1]
        elif a.startswith("--per="):
            per = int(a.split("=", 1)[1])
    lo, _, hi = seedspec.partition("-")
    hi = hi or lo
    for path, hint in ((VMDRIVER, "cmake --build build --target vmdriver"),
                       (REFLUA, "bash tools/build_ref.sh")):
        if not os.path.exists(path):
            print(f"缺 {path}\n先跑：{hint}")
            return 2

    tmp = tempfile.mkdtemp(prefix="matchdiff_")
    refp = os.path.join(tmp, "ref.lua")
    ourp = os.path.join(tmp, "our.lua")
    total = fails = 0
    for seed in range(int(lo), int(hi) + 1):
        gen("ref", seed, per, refp)
        gen("our", seed, per, ourp)
        ref = [strip_ref(x) for x in run([REFLUA, refp])]
        our = [map_our(x) for x in run([VMDRIVER, *VMFLAGS, ourp])]
        bad = 0
        if len(ref) != len(our):
            print(f"FAIL[seed={seed}] 行数 {len(ref)} vs {len(our)}")
            bad += 1
        for ln, (a, b) in enumerate(zip(ref, our)):
            if a != b:
                bad += 1
                if bad <= 10:
                    print(f"FAIL[seed={seed}] L{ln}\n  ref|{a[:160]!r}\n"
                          f"  our|{b[:160]!r}")
        n = max(len(ref), len(our))
        total += n
        fails += bad
        print(f"seed={seed}: {n - bad}/{n} 行一致")
    print("== matchdiff:", "全部通过 ==" if not fails else f"{fails} 处差异 ==")
    if keep:
        print("语料：", tmp)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
