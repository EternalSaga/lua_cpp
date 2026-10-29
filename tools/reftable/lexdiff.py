#!/usr/bin/env python3
"""lexdiff — 词法差分（第五张网）：lua::lex vs 参考 luaX_next 逐字节对拍。

语料：lexgen.py（边界清单 + 随机汤 + 合法片段）+ 官方测试套件全部 .lua
（tools/fetch_tests.sh 获取）。映射（参考 1-based → 方言 0-based）：
  T 行号字段 -1；ERR 行号字段 -1；body 内 "starting at line N" -1
  （body 是 hex，解码→映射→重编码）。其余逐字节比。
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REFDIR = open(os.path.join(HERE, "..", ".refdir")).read().strip()
TESTSDIR = open(os.path.join(HERE, "..", ".testsdir")).read().strip()
TOKREF = os.path.join(HERE, "tokdump_ref")
OURTOK = os.path.join(
    os.environ.get("OURDIR", os.path.join(HERE, "..", "..", "build")), "ourtok")


def map_ref_line(ln: str) -> str:
    m = re.match(r"^T (\S+) (\d+) (.*)$", ln)
    if m:
        return f"T {m.group(1)} {int(m.group(2)) - 1} {m.group(3)}"
    m = re.match(r"^ERR (\d+) ([0-9a-f]*)$", ln)
    if m:
        body = bytes.fromhex(m.group(2)).decode("latin-1")
        body = re.sub(r"starting at line (\d+)",
                      lambda x: f"starting at line {int(x.group(1)) - 1}",
                      body)
        return f"ERR {int(m.group(1)) - 1} {body.encode('latin-1').hex()}"
    return ln


def run(drv: str, inp: str) -> list[str]:
    r = subprocess.run([drv], input=inp, capture_output=True, text=True,
                       timeout=300)
    if r.returncode != 0:
        raise RuntimeError(f"{drv} rc={r.returncode}: {r.stderr[:300]}")
    return r.stdout.splitlines()


def corpus() -> str:
    out = []
    for seed in os.environ.get("LEX_SEEDS", "11,12,13").split(","):
        out.append(subprocess.run(
            [sys.executable, os.path.join(HERE, "lexgen.py"),
             "--seed", seed, "--n", os.environ.get("LEX_N", "1500")],
            capture_output=True, text=True, check=True).stdout)
    nfiles = 0
    for root, _, files in os.walk(TESTSDIR):
        for f in sorted(files):
            if f.endswith(".lua"):
                p = os.path.join(root, f)
                data = open(p, "rb").read()
                chunk = ("@" + f).encode().hex()
                out.append(f"C {chunk} {data.hex()}\n")
                nfiles += 1
    print(f"语料：3 组生成 + {nfiles} 个官方文件")
    return "".join(out)


def main() -> int:
    cases = corpus()
    if os.environ.get("LEX_ONLY") == "corpus":
        print(cases[:2000])
        return 0
    ref = run(TOKREF, cases)
    our = run(OURTOK, cases)
    if len(ref) != len(our):
        print(f"FAIL 行数 {len(ref)} vs {len(our)}")
        return 1
    bad = 0
    for ln, (a, b) in enumerate(zip(ref, our)):
        a2 = map_ref_line(a)
        if a2 != b:
            bad += 1
            if bad <= 10:
                ctx = ""
                for k in range(ln, -1, -1):
                    if ref[k].startswith("C ") or ref[k].startswith("= "):
                        ctx = ref[k][:90]
                        break
                print(f"FAIL L{ln} case[{ctx}]\n  ref|{a2[:110]}\n  our|{b[:110]}")
    ncase = sum(1 for x in ref if x.startswith("= "))
    print(f"用例 {ncase}，差异 {bad} 行")
    print("== lexdiff:", "全部通过 ==" if not bad else "失败 ==")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
