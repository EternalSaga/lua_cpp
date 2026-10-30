#!/usr/bin/env python3
"""第八张网 vmdiff：VM 运行时差分对拍。

同一份**基无关 + 无 stdlib** 程序，喂参考 lua（vmref.lua runner，真实
tostring）与本 VM（vmdriver，float_tostr/int_tostr 规范打印），逐字节比对
返回值/错误。错误位置：参考 1-based → 映射 -1 对齐本侧 0-based（方言，同
codediff 机械映射）。COMPILE 两侧都拒即算一致（消息文本归 parsediff 管）。

用法：vmdiff.py [--seeds 1-20] [--per 200] [--keep]
环境：LUACPP_BUILD 指定 build 目录（默认 build）。
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
REFDIR = open(os.path.join(HERE, "..", ".refdir")).read().strip()
# 参考侧必须用 **refrun**（锁 hash 种子），不能用官方 CLI：CLI 走 luaL_newstate
# → luai_makeseed，每个进程随机化 G->seed，而 pairs 顺序（luaS_hash）和带洞表
# #t（hash_search 的随机探测）都以它为上游——用 CLI 这些面根本不可复现。
# 种子常量与本侧 Collector 默认值一致（src/gc/lua.gc.cppm）。
os.environ.setdefault("LUA_SEED", "0x55aa1234")
_REFRUN = os.path.join(REFDIR, "refrun")
REFLUA = _REFRUN if os.path.exists(_REFRUN) else os.path.join(REFDIR, "src", "lua")
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
VMDRIVER = os.path.join(BUILD, "vmdriver")
# VMFLAGS：附加给 vmdriver 的参数（空格分隔）。GC 压力对拍就靠它：
#   VMFLAGS=--gc-stress python3 tools/reftable/vmdiff.py --seeds 1-20
# 同一份语料、同一个预言机，只换本侧的 GC 节奏——语料本身就是 GC 的测试用例。
VMFLAGS = os.environ.get("VMFLAGS", "").split()
VMREF = os.path.join(HERE, "vmref.lua")
VMGEN = os.path.join(HERE, "vmgen.py")

# 参考错误/编译消息里的位置前缀 "vm:LINE: " 或 "vm:LINE,COL: "
LOC = re.compile(r"^vm:(\d+)(?:,\d+)?: ")


def map_ref_line(msg):
    """参考 1-based 行号 → 本侧 0-based（-1）。"""
    m = LOC.match(msg)
    if not m:
        return msg
    line = int(m.group(1))
    return f"vm:{line - 1}: " + msg[m.end():]


def strip_loc(msg):
    m = LOC.match(msg)
    return msg[m.end():] if m else msg


def run(cmd):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
        return p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return "TIMEOUT\n"


def norm(out, is_ref):
    lines = []
    for ln in out.splitlines():
        if ln.startswith("ERR\t") and is_ref:
            lines.append("ERR\t" + map_ref_line(ln[4:]))
        elif ln.startswith("ERR\t"):
            lines.append(ln)  # 本侧已 0-based
        elif ln.startswith("COMPILE\t"):
            # 两侧都拒即一致：只比去位置后的文本（参考带位置，本侧不带）
            lines.append("COMPILE\t" + strip_loc(ln[8:]))
        elif is_ref:
            # 参考 tostring(table/function) 带地址（非确定）→ 去地址留类型名
            lines.append(re.sub(r"^(OK\t(table|function|userdata|thread)): 0x[0-9a-f]+$", r"\1", ln))
        else:
            lines.append(ln)
    return "\n".join(lines)


def main():
    seedspec = "1-20"
    per = 200
    keep = "--keep" in sys.argv
    for a in sys.argv[1:]:
        if a.startswith("--seeds="):
            seedspec = a.split("=", 1)[1]
        elif a.startswith("--per="):
            per = int(a.split("=", 1)[1])
    lo, _, hi = seedspec.partition("-")
    lo = int(lo)
    hi = int(hi or lo)

    if not os.path.exists(VMDRIVER):
        print(f"缺 vmdriver: {VMDRIVER}（先 cmake --build {BUILD} --target vmdriver）")
        return 2
    if not os.path.exists(REFLUA):
        print(f"缺参考 runner: {REFLUA}（先 tools/build_ref.sh）")
        return 2

    tmp = tempfile.mkdtemp(prefix="vmdiff_")
    total = ok = 0
    fails = []
    for seed in range(lo, hi + 1):
        cdir = os.path.join(tmp, f"s{seed}")
        subprocess.run([sys.executable, VMGEN, "--seed", str(seed), "--n",
                        str(per), "--out", cdir], check=True)
        files = sorted(os.listdir(cdir))
        for fn in files:
            path = os.path.join(cdir, fn)
            ref = norm(run([REFLUA, VMREF, path]), is_ref=True)
            mine = norm(run([VMDRIVER, *VMFLAGS, path]), is_ref=False)
            total += 1
            # 两侧都编译失败即算一致（编译消息文本归 parsediff/codediff 管，
            # 且消息里嵌入的 "at line N" 也差 1，不值得在此逐字比）
            if ref.startswith("COMPILE") and mine.startswith("COMPILE"):
                ok += 1
                continue
            if ref == mine:
                ok += 1
            else:
                fails.append((path, ref, mine))

    print(f"语料：seed {lo}-{hi}，每 seed {per} 例")
    print(f"通过 {ok}，差异 {len(fails)}")
    for path, ref, mine in fails[:12]:
        print(f"\n--- DIFF {path} ---")
        print("REF :", repr(ref[:400]))
        print("MINE:", repr(mine[:400]))
        if not keep:
            pass
    if keep:
        print(f"\n语料保留于 {tmp}")
    print("\n== vmdiff: 全部通过 ==" if not fails else f"\n== vmdiff: {len(fails)} 处差异 ==")
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
