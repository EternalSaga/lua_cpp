#!/usr/bin/env python3
"""lexdiff — 词法差分（第五张网）：lua::lex vs 参考 luaX_next 逐字节对拍。

语料：lexgen.py（边界清单 + 随机汤 + 合法片段）+ 官方测试套件全部 .lua
（tools/fetch_tests.sh 获取）。映射（参考 1-based → 方言 0-based）：
  T 行号字段 -1；ERR 行号字段 -1；body 内 "starting at line N" -1
  （body 是 hex，解码→映射→重编码）。其余逐字节比。

参数：`--seeds=11,12,13 --per=1500 --only=corpus`；也读 testconfig.toml 的
`[nets.lexdiff]`，旧变量 `LEX_SEEDS/LEX_N/LEX_ONLY` 仍生效（优先级见 net_value）。
"""
import os
import re
import subprocess
import sys

from testconfig import load_config, net_value, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
CFG = None
TESTSDIR = None
TOKREF = os.path.join(HERE, "tokdump_ref")
OURTOK = None
TIMEOUT = 300


def init_config(argv):
    """把散在环境变量里的参数收进配置层（ADR-0014）。"""
    global CFG, TESTSDIR, OURTOK, TIMEOUT
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    TESTSDIR = str(CFG.testsdir())
    OURTOK = os.path.join(str(CFG.path("paths.build")), "ourtok")
    TIMEOUT = int(net_value(CFG, "lexdiff", "timeout_s", argv=rest,
                            default=300))
    return rest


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
                       timeout=TIMEOUT)
    if r.returncode != 0:
        raise RuntimeError(f"{drv} rc={r.returncode}: {r.stderr[:300]}")
    return r.stdout.splitlines()


def corpus(argv) -> str:
    out = []
    seeds = str(net_value(CFG, "lexdiff", "seeds", argv=argv,
                          env=("LEX_SEEDS",), default="11,12,13"))
    n = str(net_value(CFG, "lexdiff", "per", argv=argv,
                      env=("LEX_N",), default="1500"))
    for seed in seeds.split(","):
        out.append(subprocess.run(
            [sys.executable, os.path.join(HERE, "lexgen.py"),
             "--seed", seed, "--n", n],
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
    print(f"语料：{len(seeds.split(','))} 组生成 + {nfiles} 个官方文件")
    return "".join(out)


def main(argv=None) -> int:
    argv = init_config(sys.argv[1:] if argv is None else argv)
    only_corpus = str(net_value(CFG, "lexdiff", "only", argv=argv,
                                env=("LEX_ONLY",), default="")) == "corpus"
    cases = corpus(argv)
    if only_corpus:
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
