#!/usr/bin/env python3
"""官方测试套件分诊（把 M8 的"到时候才知道"变成现在的已知清单）。

不要求通过。回答三个问题：
1. 每个官方测试文件**缺什么**才跑得动 → M6 施工顺序（按"多少文件需要"排名）；
2. 本 VM 现在能**跑到第几行**、第一个卡住的缺口是什么（vmdriver --triage 探针）；
3. M5c-2 / M5b 要覆盖哪些**形状**（yield 跨 pcall、coroutine.close、
   yield 在 __close 里、recoverable error 后 resume、__gc 重入……）。

用法：triage.py [--only a,b] [--no-ref] [--json]
"""
import argparse
import collections
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TESTDIR = open(os.path.join(ROOT, "tools", ".testsdir")).read().strip()
REFDIR = open(os.path.join(ROOT, "tools", ".refdir")).read().strip()
REFLUA = os.path.join(REFDIR, "src", "lua")
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
VMDRIVER = os.path.join(BUILD, "vmdriver")

# 参考侧跑单文件时的最小前缀：官方文件靠 all.lua 注入的几个 harness 全局。
# 注意不能写 ARG = arg——前缀块自己带 global 声明就是严格块，arg 未声明。
PRELUDE = """
global _soft, _port, _nomsg, T, Message
_soft, _port, _nomsg, T = true, true, true, nil
function Message(m) end
"""

LIBS = ["string", "table", "math", "io", "os", "debug", "utf8",
        "coroutine", "bit32", "package"]

KEYWORDS = set("""and break do else elseif end false for function goto if in
local nil repeat return then true while continue global const""".split())

# M5 形状探针：这些是 M5c-2 / M5b 的验收点，先摸清官方在哪压
SHAPES = {
    "coroutine.close": r"coroutine\s*\.\s*close",
    "yield 跨 pcall": r"pcall\s*\([^)]*yield",
    "yield 在 __close 内": r"__close\s*=.*yield|__close[\s\S]{0,200}?yield",
    "yield 跨 C 边界": r"attempt to yield across",
    "recoverable err 后 resume": r"precover|coroutine\.(wrap|resume)[\s\S]{0,80}?pcall",
    "__gc 终结器": r"__gc",
    "__close / <close>": r"<close>|__close",
    "C stack overflow": r"C stack overflow",
    "协程内 error": r"coroutine\.[\s\S]{0,120}?error\s*\(",
}


def strip_noise(src):
    """去注释与字符串字面量，避免把文本里的单词当成标识符。"""
    src = re.sub(r"--\[(=*)\[[\s\S]*?\]\1\]", " ", src)
    src = re.sub(r"--[^\n]*", " ", src)
    src = re.sub(r"\[(=*)\[[\s\S]*?\]\1\]", " ", src)
    src = re.sub(r'"(?:\\.|[^"\\])*"', ' "" ', src)
    src = re.sub(r"'(?:\\.|[^'\\])*'", " '' ", src)
    return src


def std_names():
    """从参考导出权威标准全局名（顶层 + 各库字段），不手维护。"""
    script = (
        "for k in pairs(_G) do io.write('' .. k .. '\\n') end "
        + " ".join(
            f"if {lib} then for k in pairs({lib}) do "
            f"io.write('{lib}.' .. tostring(k) .. '\\n') end end"
            for lib in LIBS))
    out = subprocess.run([REFLUA, "-e", script], capture_output=True,
                         text=True, timeout=30).stdout
    names = {ln.strip() for ln in out.splitlines() if ln.strip()}
    top = {n for n in names if "." not in n}
    fields = {n for n in names if "." in n}
    return top, fields


def run(cmd, timeout):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, (p.stdout + p.stderr)
    except subprocess.TimeoutExpired:
        return -1, "TIMEOUT"
    except FileNotFoundError as e:
        return -2, str(e)


def triage_mine(path, have):
    """本 VM：第一个卡住的缺口（vmdriver --triage 探针）+ 静态"已具备/需要"距离。
    注：没 base 库时"跑多远"没有意义（都死在第一个 print），故距离用静态符号
    覆盖率度量；--triage 探针留作 base 库落地后的真实深度探针。"""
    rc, out = run([VMDRIVER, "--triage", path], timeout=60)
    if rc == -1:
        return "TIMEOUT", None, []
    gaps, err = [], None
    for ln in out.splitlines():
        if ln.startswith("GAP\t"):
            gaps.append(ln[4:])
        elif ln.startswith("ERR\t"):
            err = ln[4:]
        elif ln.startswith("COMPILE\t"):
            return "COMPILE", None, gaps
    if err is None and not gaps:
        return "OK", None, []
    m = re.match(r"^vm:(\d+): ", err or "")
    line = int(m.group(1)) if m else None
    first = re.sub(r"^vm:\d+: ", "", err) if err else "GAP:" + sorted(gaps)[0]
    return ("GAP" if gaps else "ERR"), line, [first]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", help="逗号分隔的文件名（不带 .lua）")
    ap.add_argument("--no-ref", action="store_true", help="跳过参考侧基线")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()

    top, fields = std_names()
    files = sorted(f for f in os.listdir(TESTDIR) if f.endswith(".lua"))
    if a.only:
        want = set(a.only.split(","))
        files = [f for f in files if f[:-4] in want]

    # 本侧已注册的全局（从二进制导出，不手维护清单防漂移）
    cand = "\n".join(sorted(top))
    p = subprocess.run([VMDRIVER, "--check-globals", "/dev/null"], input=cand,
                       capture_output=True, text=True, timeout=30)
    have = {ln.strip() for ln in p.stdout.splitlines() if ln.strip()}

    rows, sym_files = [], collections.Counter()
    shape_hits = collections.Counter()
    shape_where = collections.defaultdict(collections.Counter)

    for fn in files:
        path = os.path.join(TESTDIR, fn)
        raw = open(path, encoding="utf-8", errors="replace").read()
        src = strip_noise(raw)
        idents = set(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", src))
        need_top = {n for n in (idents & top) if n != "arg"}
        need_lib = {lib for lib in LIBS
                    if re.search(r"(?<![\w.:])" + lib + r"\.", src)}
        needed = need_top | need_lib
        missing = needed - have
        for g in missing:
            sym_files[g] += 1
        shapes = []
        for name, pat in SHAPES.items():
            n = len(re.findall(pat, src, re.S))
            if n:
                shapes.append((name, n))
                shape_hits[name] += n
                shape_where[name][fn[:-4]] += n
        status, line, gaps = triage_mine(path, have)
        ref, ref_msg = None, ""
        if not a.no_ref:
            rc, out = run([REFLUA, "-e", PRELUDE, path], timeout=90)
            ref = "PASS" if rc == 0 else ("T/O" if rc == -1 else "FAIL")
            if ref != "PASS":
                tail = [ln for ln in out.splitlines() if ln.strip()]
                ref_msg = tail[-1] if tail else ""
                ref_msg = re.sub(r"^.*?" + re.escape(fn) + r":", ":", ref_msg)[:64]
        cov = 1.0 if not needed else (len(needed) - len(missing)) / len(needed)
        rows.append(dict(file=fn[:-4], lines=raw.count("\n") + 1, ref=ref,
                         ref_msg=ref_msg,
                         status=status, line=line, first=gaps[0] if gaps else "-",
                         need=len(needed), miss=len(missing), cov=cov,
                         shapes=shapes))

    if a.json:
        json.dump(rows, sys.stdout, ensure_ascii=False, indent=1)
        print()
        return

    print(f"本侧已注册全局 {len(have)} 个：{' '.join(sorted(have))}\n")

    # ---- 逐文件表（按"离能跑多近"排：符号覆盖率降序、缺失数升序） ----
    print("== 逐文件（按离能跑多近排序）==")
    print(f"{'file':<13}{'行':>6} {'ref':<5} {'本侧':<8}{'需':>4}{'缺':>4}"
          f"{'覆盖':>6}  首个卡点")
    for r in sorted(rows, key=lambda r: (-r["cov"], r["miss"], r["file"])):
        print(f"{r['file']:<13}{r['lines']:>6} {str(r['ref']):<5} {r['status']:<8}"
              f"{r['need']:>4}{r['miss']:>4}{r['cov']*100:>5.0f}%  {r['first']}"
              + (f"   «ref: {r['ref_msg']}»" if r.get("ref_msg") else ""))
    if not a.no_ref:
        npass = sum(1 for r in rows if r["ref"] == "PASS")
        print(f"\n参考侧单文件独立可跑：{npass}/{len(rows)}"
              f"（其余靠 all.lua 注入 harness 全局，非缺陷）")

    # ---- M6 施工顺序 ----
    print("\n== 缺口排名（需要它的文件数 → M6 先做什么）==")
    for sym, n in sym_files.most_common(45):
        print(f"  {n:>3} × {sym}")

    # ---- M5 形状清单 ----
    print("\n== M5c-2 / M5b 要覆盖的形状（官方压在哪；数字=出现次数）==")
    for name, n in shape_hits.most_common():
        where = ", ".join(f"{f}({c})" for f, c in shape_where[name].most_common(6))
        print(f"  {n:>4} × {name:<26} {where}")


if __name__ == "__main__":
    main()
