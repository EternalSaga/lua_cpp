#!/usr/bin/env python3
"""parsediff — 语法差分（第六张网）：lua::parse vs 参考 luaL_loadbufferx。

语料：parsegen.py（语义边界清单 + 语法汤 + 合法片段）+ 官方测试套件全部
.lua。映射（参考 1-based → 方言 0-based）：ERR 行号 -1；body 内
"at line N"/"on line N" -1（解码→映射→重编码）。ERRRAW 原样比。
已知合法分歧（白名单，逐条注明）：codegen 限制类错误（本侧 M3b 不实现）
——出现即报告为 SKIP 并计数，不判失败。

参数：`--seeds=31,32,33 --per=1200 --strict`；也读 `[nets.parsediff]`，
旧变量 `PARSE_SEEDS/PARSE_N/PARSE_STRICT` 仍生效。
"""
import os
import re
import subprocess
import sys

from testconfig import load_config, net_value, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
CFG = None
TESTSDIR = None
REF = os.path.join(HERE, "parsedriver")
OUR = None
TIMEOUT = 600
STRICT = False


def init_config(argv):
    global CFG, TESTSDIR, OUR, TIMEOUT, STRICT
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    TESTSDIR = str(CFG.testsdir())
    OUR = os.path.join(str(CFG.path("paths.build")), "ourparse")
    TIMEOUT = int(net_value(CFG, "parsediff", "timeout_s", argv=rest,
                            default=600))
    strict = net_value(CFG, "parsediff", "strict", argv=rest,
                       env=("PARSE_STRICT",), default=False)
    STRICT = ("--strict" in rest or
              str(strict).strip().lower() in {"1", "true", "yes", "on"})
    return [a for a in rest if a != "--strict"]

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
    if STRICT and ("ourparse" in drv or "parsedriver" in drv):
        cmd.append("--strict")
    r = subprocess.run(cmd, input=inp.encode("latin-1"),
                       capture_output=True, timeout=TIMEOUT)
    if r.returncode != 0:
        raise RuntimeError(f"{drv} rc={r.returncode}: {r.stderr[:300]}")
    return r.stdout.decode("latin-1").splitlines()


def corpus(argv) -> str:
    out = []
    seeds = str(net_value(CFG, "parsediff", "seeds", argv=argv,
                          env=("PARSE_SEEDS",), default="31,32,33"))
    n = str(net_value(CFG, "parsediff", "per", argv=argv,
                      env=("PARSE_N",), default="1200"))
    for seed in seeds.split(","):
        out.append(subprocess.run(
            [sys.executable, os.path.join(HERE, "parsegen.py"),
             "--seed", seed, "--n", n],
            capture_output=True, text=True, check=True).stdout)
    nfiles = 0
    for root, _, files in os.walk(TESTSDIR):
        for f in sorted(files):
            if f.endswith(".lua"):
                data = open(os.path.join(root, f), "rb").read()
                chunk = ("@" + f).encode().hex()
                out.append(f"C {chunk} {data.hex()}\n")
                nfiles += 1
    print(f"语料：{len(seeds.split(','))} 组生成 + {nfiles} 个官方文件")
    return "".join(out)


def main(argv=None) -> int:
    argv = init_config(sys.argv[1:] if argv is None else argv)
    cases = corpus(argv)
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
