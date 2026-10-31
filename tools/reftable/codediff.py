#!/usr/bin/env python3
"""第七张网 codediff：指令级差分对拍（ADR-0007 的"第七张网"）。

参考 `luac -l -l -p f.lua` vs 本侧 `luacpp --lua55-compat -l -ll f.lua`，
机械映射（参考值 → 方言值）：
  * pc 列 -1、[行] 列 -1（参考行 ≥1，方言 ≥0）；
  * 跳转注释 `to N` / `exit to N` -1；
  * locals 的 startpc/endpc -1；
  * 头部 `linedefined,lastlinedefined` -1（主 chunk 参考 0,0 → 方言 -1,-1）；
  * 指针 `0x[0-9a-f]+` 双侧剥除（`at %p` / CLOSURE `; %p` / 段头 %p）。
另两条自洽：
  * dump 往返：`luacpp -o out` → `ourdump -l out -ll` 与 `luacpp -l -ll` 逐字节一致；
  * 严格模式变体：本侧前置同行 `global *; `（不产码、零行号漂移）后，
    默认严格编译的指令流与 compat 完全一致。

语料：官方 34 文件 + codegencorpus.py（模板边缘案例 + 随机合法程序）。
参考编译失败的语料文件 = 生成器 bug（GENFAIL，必须为 0）。
"""
import os
import re
import subprocess
import sys
import tempfile

from testconfig import load_config, net_value, parse_seeds, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
CFG = None
REFDIR = None
TESTSDIR = None
BUILD = None
LUAC = None
LUACPP = None
OURDUMP = None
TIMEOUT = 120


def init_config(argv):
    global CFG, REFDIR, TESTSDIR, BUILD, LUAC, LUACPP, OURDUMP, TIMEOUT
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    REFDIR = str(CFG.refdir())
    TESTSDIR = str(CFG.testsdir())
    BUILD = str(CFG.path("paths.build"))  # asan 对拍：LUACPP_BUILD=build-asan
    LUAC = os.path.join(REFDIR, "src", "luac")
    LUACPP = os.path.join(BUILD, "luacpp")
    OURDUMP = os.path.join(BUILD, "ourdump")
    TIMEOUT = int(net_value(CFG, "codediff", "timeout_s", argv=rest, default=120))
    return rest

PTR = re.compile(r"0x[0-9a-f]+")
HDR = re.compile(r"^(\w+) <(.*):(-?\d+),(-?\d+)> \((\d+) instructions? at ")
CODE = re.compile(r"^\t(\d+)\t(\[[-\d]+\])\t(.*)$")
LOCAL = re.compile(r"^\t(\d+)\t([^\t]*)\t(\d+)\t(\d+)$")


def strip_ptr(s: str) -> str:
    return PTR.sub("PTR", s)


def map_ref(text: str) -> str:
    """参考 luac -l -l 输出 → 方言等价输出。"""
    out = []
    section = None
    for line in text.split("\n"):
        if line.startswith(("constants (", "locals (", "upvalues (")):
            section = line.split(" ")[0]
            out.append(strip_ptr(line))
            continue
        m = HDR.match(line)
        if m:
            section = None
            hm = re.search(r":(-?\d+),(-?\d+)> \(", line)
            line = (line[:hm.start()] +
                    f":{int(hm.group(1)) - 1},{int(hm.group(2)) - 1}> (" +
                    line[hm.end():])
            out.append(strip_ptr(line))
            continue
        m = CODE.match(line)
        if m:
            pc, ln, rest = int(m.group(1)), m.group(2), m.group(3)
            lnv = ln[1:-1]
            if lnv != "-":
                ln = f"[{int(lnv) - 1}]"
            parts = rest.split("\t")
            for i, p in enumerate(parts):
                jm = re.fullmatch(r"; (exit )?to (\d+)", p)
                if jm:
                    pre = "; exit to " if jm.group(1) else "; to "
                    parts[i] = pre + str(int(jm.group(2)) - 1)
            out.append(f"\t{pc - 1}\t{ln}\t" + strip_ptr("\t".join(parts)))
            continue
        if section == "locals":
            m = LOCAL.match(line)
            if m:
                out.append(f"\t{m.group(1)}\t{m.group(2)}\t"
                           f"{int(m.group(3)) - 1}\t{int(m.group(4)) - 1}")
                continue
        out.append(strip_ptr(line))
    return "\n".join(out)


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, timeout=TIMEOUT, **kw)


def collect_corpus(tmpdir: str, seeds, n):
    files = []
    for root, _, fs in os.walk(TESTSDIR):
        for f in sorted(fs):
            if f.endswith(".lua"):
                files.append(os.path.join(root, f))
    for seed in seeds:
        d = os.path.join(tmpdir, f"gen{seed}")
        r = run([sys.executable, os.path.join(HERE, "codegencorpus.py"),
                 "--seed", str(seed), "--n", str(n), "--out", d])
        if r.returncode != 0:
            raise RuntimeError(r.stderr.decode()[:300])
        files += sorted(
            os.path.join(d, f) for f in os.listdir(d) if f.endswith(".lua"))
    return files


def norm_path(text: str) -> str:
    """头部源路径归一化（strict 变体文件名不同，路径不算差异）。"""
    return re.sub(r"^(\w+) <.*?:(-?\d+),(-?\d+)> \(", r"\1 <SRC:\2,\3> (",
                  text, flags=re.M)


def strict_variant(src: str, dst: str):
    """前置同行 `global *; `（shebang 文件放第二行）——零行号漂移。"""
    data = open(src, "rb").read()
    if data.startswith(b"#"):  # luacpp 会跳 shebang 行（loadfile 语义）
        nl = data.find(b"\n")
        if nl >= 0:
            data = data[:nl + 1] + b"global *; " + data[nl + 1:]
    else:
        data = b"global *; " + data
    open(dst, "wb").write(data)


def main(argv=None) -> int:
    argv = init_config(sys.argv[1:] if argv is None else argv)
    seeds = parse_seeds(str(net_value(CFG, "codediff", "seeds", argv=argv,
                                      env=("CODE_SEEDS",), default="7,8")))
    n = int(net_value(CFG, "codediff", "per", argv=argv, env=("CODE_N",),
                      default="150"))
    bad = genfail = ok = 0
    tmpdir = tempfile.mkdtemp(prefix="codediff.")
    files = collect_corpus(tmpdir, seeds, n)
    print(f"语料：{len(files)} 个文件（官方 + 模板 + 随机 seed={seeds}×{n}）")
    for path in files:
        r = run([LUAC, "-l", "-l", "-p", path])
        if r.returncode != 0:
            genfail += 1
            if genfail <= 8:
                print(f"GENFAIL {path}: {r.stderr.decode()[:160]}")
            continue
        ref = map_ref(r.stdout.decode("latin-1"))
        o = run([LUACPP, "--lua55-compat", "-l", "-ll", path])
        if o.returncode != 0:
            bad += 1
            print(f"FAIL(our rc) {path}: {o.stderr.decode()[:160]}")
            continue
        our = strip_ptr(o.stdout.decode("latin-1"))
        if our != ref:
            bad += 1
            if bad <= 6:
                rl, ol = ref.split("\n"), our.split("\n")
                for i in range(max(len(rl), len(ol))):
                    a = rl[i] if i < len(rl) else "<EOF>"
                    b = ol[i] if i < len(ol) else "<EOF>"
                    if a != b:
                        print(f"FAIL {path} @{i}\n  ref {a!r}\n  our {b!r}")
                        break
            continue
        # dump 往返自洽
        outbin = os.path.join(tmpdir, "rt.out")
        w = run([LUACPP, "--lua55-compat", "-o", outbin, path])
        if w.returncode != 0:
            bad += 1
            print(f"FAIL(dump rc) {path}: {w.stderr.decode()[:160]}")
            continue
        rd = run([OURDUMP, "-l", outbin, "-ll"])
        if rd.returncode != 0 or strip_ptr(rd.stdout.decode("latin-1")) != our:
            bad += 1
            if bad <= 6:
                print(f"FAIL(roundtrip) {path}")
                d = rd.stdout.decode("latin-1").split("\n")
                for i in range(max(len(d), len(ol := our.split("\n")))):
                    a = ol[i] if i < len(ol) else "<EOF>"
                    b = d[i] if i < len(d) else "<EOF>"
                    if a != b:
                        print(f"  lst {a!r}\n  rdt {b!r}")
                        break
            continue
        # 严格模式变体（本侧默认严格 + 同行 global *; 前置）：指令流应与
        # compat 完全一致（collective 不产码；ERRNNIL 与严格性无关）
        sv = os.path.join(tmpdir, "strict.lua")
        strict_variant(path, sv)
        st = run([LUACPP, "-l", "-ll", sv])
        if st.returncode != 0 or norm_path(strip_ptr(st.stdout.decode("latin-1"))) != norm_path(our):
            bad += 1
            if bad <= 6:
                print(f"FAIL(strict) {path}: rc={st.returncode} "
                      f"{st.stderr.decode()[:120]}")
                if st.returncode == 0:
                    d = norm_path(st.stdout.decode("latin-1")).split("\n")
                    e = norm_path(our).split("\n")
                    for i in range(max(len(d), len(e))):
                        a = e[i] if i < len(e) else "<EOF>"
                        b = d[i] if i < len(d) else "<EOF>"
                        if a != b:
                            print(f"  cmp {a!r}\n  str {b!r}")
                            break
            continue
        ok += 1
    print(f"通过 {ok}，差异 {bad}，生成失败 {genfail}")
    print("== codediff: 全部通过 ==" if bad == 0 and genfail == 0
          else "== codediff: 有差异 ==")
    return 0 if bad == 0 and genfail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
