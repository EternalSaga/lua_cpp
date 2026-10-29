#!/usr/bin/env python3
"""parsediff — 语法差分（第六张网）：lua::parse vs 参考 luaL_loadbufferx。

语料：parsegen.py（语义边界清单 + 语法汤 + 合法片段）+ 官方测试套件全部
.lua。映射（参考 1-based → 方言 0-based）：ERR 行号 -1；body 内
"at line N"/"on line N" -1（解码→映射→重编码）。ERRRAW 原样比。
已知合法分歧（白名单，逐条注明）：codegen 限制类错误（本侧 M3b 不实现）
——出现即报告为 SKIP 并计数，不判失败。
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TESTSDIR = open(os.path.join(HERE, "..", ".testsdir")).read().strip()
REF = os.path.join(HERE, "parsedriver")
OUR = os.path.join(
    os.environ.get("OURDIR", os.path.join(HERE, "..", "..", "build")),
    "ourparse")

# codegen 限制类（M4 实现；本侧不报 → 白名单）
CODEGEN_LIMITS = (
    b"too many constants",
    b"items in a constructor",
    b"control structure too long",
    b"function or expression needs too many registers",
    b"constant table overflow",
    b"code too large",
    b"function or variable expression needs too many registers",
    b"main function has more than ",
    b"too many upvalues",
    b"too many labels",
    b"chunk has too many lines",
)


def map_ref_line(ln: str) -> str:
    m = re.match(r"^ERR (-?\d+) ([0-9a-f]*)$", ln)
    if m:
        body = bytes.fromhex(m.group(2)).decode("latin-1")
        body = re.sub(r"(?:at|on) line (\d+)",
                      lambda x: f"{x.group(0).split(' line ')[0]} line {int(x.group(1)) - 1}",
                      body)
        return f"ERR {int(m.group(1)) - 1} {body.encode('latin-1').hex()}"
    return ln


def run(drv: str, inp: str) -> list[str]:
    cmd = [drv]
    if os.environ.get("PARSE_STRICT") == "1" and "ourparse" in drv or \
            os.environ.get("PARSE_STRICT") == "1" and "parsedriver" in drv:
        cmd.append("--strict")
    r = subprocess.run(cmd, input=inp.encode("latin-1"),
                       capture_output=True, timeout=600)
    if r.returncode != 0:
        raise RuntimeError(f"{drv} rc={r.returncode}: {r.stderr[:300]}")
    return r.stdout.decode("latin-1").splitlines()


def corpus() -> str:
    out = []
    for seed in os.environ.get("PARSE_SEEDS", "31,32,33").split(","):
        out.append(subprocess.run(
            [sys.executable, os.path.join(HERE, "parsegen.py"),
             "--seed", seed, "--n", os.environ.get("PARSE_N", "1200")],
            capture_output=True, text=True, check=True).stdout)
    nfiles = 0
    for root, _, files in os.walk(TESTSDIR):
        for f in sorted(files):
            if f.endswith(".lua"):
                data = open(os.path.join(root, f), "rb").read()
                chunk = ("@" + f).encode().hex()
                out.append(f"C {chunk} {data.hex()}\n")
                nfiles += 1
    print(f"语料：3 组生成 + {nfiles} 个官方文件")
    return "".join(out)


def main() -> int:
    cases = corpus()
    ref = run(REF, cases)
    our = run(OUR, cases)
    if len(ref) != len(our):
        print(f"FAIL 行数 {len(ref)} vs {len(our)}")
        return 1
    bad = skipped = 0
    cl = cases.splitlines()
    for ln, (a, b) in enumerate(zip(ref, our)):
        a2 = map_ref_line(a)
        if a2 == b:
            continue
        # 白名单：参考报 codegen 限制而本侧 OK
        if b == "OK" and a2.startswith("ERR "):
            body = bytes.fromhex(a2.split(" ", 2)[2]).decode("latin-1")
            if any(p.decode() in body for p in CODEGEN_LIMITS):
                skipped += 1
                continue
        bad += 1
        if bad <= 12:
            ctx = ""
            for k in range(ln, -1, -1):
                if ref[k].startswith("= "):
                    # 找该用例的输入行
                    idx = sum(1 for x in ref[:k + 1] if x.startswith("= ")) - 1
                    ctx = cl[idx][:100] if idx < len(cl) else ""
                    break
            print(f"FAIL L{ln} case[{ctx}]\n  ref|{a2[:130]}\n  our|{b[:130]}")
    ncase = sum(1 for x in ref if x.startswith("= "))
    print(f"用例 {ncase}，差异 {bad}，白名单跳过 {skipped}")
    print("== parsediff:", "全部通过 ==" if not bad else "失败 ==")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
