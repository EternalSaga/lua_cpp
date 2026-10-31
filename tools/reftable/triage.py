#!/usr/bin/env python3
"""官方测试套件分诊（把 M8 的"到时候才知道"变成现在的已知清单）。

不要求通过。回答三个问题：
1. 每个官方测试文件**缺什么**才跑得动 → M6 施工顺序（按"多少文件需要"排名）；
2. 本 VM 现在能**跑到第几行**、第一个卡住的缺口是什么（vmdriver --triage 探针）；
3. M5c-2 / M5b 要覆盖哪些**形状**（yield 跨 pcall、coroutine.close、
   yield 在 __close 里、recoverable error 后 resume、__gc 重入……）。

用法：triage.py [--only a,b] [--no-ref] [--json]
子进程一律套 RLIMIT_AS/RLIMIT_CPU（TRIAGE_MEM_MB 调，默认 2048MB）——官方
套件里有故意吃内存的文件，光靠超时拦不住，见下方 MEM_MB 注释。
"""
import argparse
import collections
import json
import os
import re
import resource
import subprocess
import sys

from testconfig import load_config, net_value, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
CFG = None
TESTDIR = REFDIR = REFLUA = BUILD = VMDRIVER = None
MEM_MB = 2048
TIMEOUT = 60
REF_TIMEOUT = 90
PROBE_TIMEOUT = 30


def init_config(argv):
    """triage 的旋钮：内存帽与三档超时（本侧 / 参考侧 / 元数据探针）。

    `MEM_MB` 是**本工具自己的护栏**，不是判据：撞上限的文件标成 MEM 而不是 FAIL
    （`capped()`），所以调大它只会把"撞上限"变成"真的跑完"，不会把红改绿。
    """
    global CFG, TESTDIR, REFDIR, REFLUA, BUILD, VMDRIVER, MEM_MB
    global TIMEOUT, REF_TIMEOUT, PROBE_TIMEOUT
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    TESTDIR = str(CFG.testsdir())
    REFDIR = str(CFG.refdir())
    REFLUA = os.path.join(REFDIR, "src", "lua")
    BUILD = str(CFG.path("paths.build"))
    VMDRIVER = os.path.join(BUILD, "vmdriver")
    MEM_MB = int(net_value(CFG, "triage", "mem_mb", argv=rest,
                           env=("TRIAGE_MEM_MB",), default=2048))
    TIMEOUT = int(net_value(CFG, "triage", "timeout_s", argv=rest, default=60))
    REF_TIMEOUT = int(net_value(CFG, "triage", "ref_timeout_s", argv=rest,
                                default=90))
    PROBE_TIMEOUT = int(net_value(CFG, "triage", "probe_timeout_s", argv=rest,
                                  default=30))
    return rest


# 子进程地址空间上限（MB），值来自 [triage].mem_mb（见 init_config）。
# **超时拦不住"超时窗口内吃几十 GB"**：heavy.lua 实测能把整机跑到 OOM，
# 90 秒超时对它毫无意义，必须限 RLIMIT_AS。
# 旧变量 TRIAGE_MEM_MB 仍生效，但优先级在配置之上（net_value 的 env 档）。

# 官方套件里明知是内存/压力测试的文件：受限后必然报分配失败，单独标注，
# 免得被误读成"参考实现跑不过"或本侧缺陷。
PRESSURE = {"memerr", "heavy", "verybig", "big"}

# all.lua **本身就是**注入 _soft/T/Message 这些 harness 全局的那个文件，给它
# 加前缀反而撞上 "all.lua:78: global 'Message' already defined"（实测）。它也不
# 该被当普通单文件跑——它是总控。
HARNESS = {"all"}

# 这几个是 C 测试模块，官方 release 测试 tarball **不含其源码**（ltests/ 里只有
# ltests.c + ltests.h，而 ltests.c 是测试版解释器、没有 luaopen）。缺了它们，
# 这几个文件在**参考实现上**也跑不了——不是缺陷，是资产缺口（在 lua git 的
# ltests/ 里，M8 要跑得从那边取）。
C_MODS = {"tracegc", "bwcoercion", "cstack", "exception"}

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
                         text=True, timeout=PROBE_TIMEOUT).stdout
    names = {ln.strip() for ln in out.splitlines() if ln.strip()}
    top = {n for n in names if "." not in n}
    fields = {n for n in names if "." in n}
    return top, fields


def _limits(cpu_s):
    """preexec_fn：给子进程套地址空间 + CPU 上限（本工具单线程，preexec_fn 安全）。"""
    def apply():
        cap = MEM_MB * 1024 * 1024
        resource.setrlimit(resource.RLIMIT_AS, (cap, cap))
        resource.setrlimit(resource.RLIMIT_CPU, (cpu_s, cpu_s + 2))
        resource.setrlimit(resource.RLIMIT_FSIZE, (64 << 20, 64 << 20))
    return apply


def run(cmd, timeout):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout,
                           preexec_fn=_limits(timeout + 5))
        return p.returncode, (p.stdout + p.stderr)
    except subprocess.TimeoutExpired:
        return -1, "TIMEOUT"
    except FileNotFoundError as e:
        return -2, str(e)


def capped(out):
    """输出里是分配失败 → 撞的是本工具的地址空间上限，不是实现的缺陷。"""
    return ("not enough memory" in out
            or "memory allocation failure" in out
            or "memory out" in out)


def triage_mine(path, have):
    """本 VM：第一个卡住的缺口（vmdriver --triage 探针）+ 静态"已具备/需要"距离。
    注：没 base 库时"跑多远"没有意义（都死在第一个 print），故距离用静态符号
    覆盖率度量；--triage 探针留作 base 库落地后的真实深度探针。"""
    rc, out = run([VMDRIVER, "--triage", path], timeout=TIMEOUT)
    if rc == -1:
        return "TIMEOUT", None, []
    if rc != 0 and capped(out):
        return "MEM", None, []  # 撞上限，非本侧缺陷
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
    argv = init_config(sys.argv[1:])
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", help="逗号分隔的文件名（不带 .lua）")
    ap.add_argument("--no-ref", action="store_true", help="跳过参考侧基线")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)

    top, fields = std_names()
    files = sorted(f for f in os.listdir(TESTDIR) if f.endswith(".lua"))
    if a.only:
        want = set(a.only.split(","))
        files = [f for f in files if f[:-4] in want]

    # 本侧已注册的全局（从二进制导出，不手维护清单防漂移）
    cand = "\n".join(sorted(top))
    p = subprocess.run([VMDRIVER, "--check-globals", "/dev/null"], input=cand,
                       capture_output=True, text=True, timeout=PROBE_TIMEOUT)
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
        # 注意匹配 **raw**：strip_noise 会把字符串字面量替换成 ""，
        # require "tracegc" 到那时已经不存在了（实测踩过）
        cmods = sorted(m for m in C_MODS
                       if re.search(r'require\s*\(?\s*["\']' + m + r'["\']', raw))
        base = fn[:-4]
        ref, ref_msg = None, ""
        if not a.no_ref:
            if base in HARNESS:
                ref, ref_msg = "HARNESS", "它就是注入 harness 全局的总控"
            else:
                rc, out = run([REFLUA, "-e", PRELUDE, path], timeout=REF_TIMEOUT)
                if rc == 0:
                    ref = "PASS"
                elif rc == -1:
                    ref = "T/O"
                elif capped(out):
                    ref = "MEM"  # 撞本工具的地址空间上限，非参考实现的缺陷
                elif rc < 0:
                    ref = f"SIG{-rc}"  # 被信号杀（RLIMIT_CPU 到点即 SIGKILL）
                elif cmods:
                    ref = "NEEDC"  # 缺 C 测试模块（官方 tarball 不含），非缺陷
                else:
                    ref = "FAIL"
                if ref != "PASS":
                    tail = [ln for ln in out.splitlines() if ln.strip()]
                    ref_msg = tail[-1] if tail else ""
                    ref_msg = re.sub(r"^.*?" + re.escape(fn) + r":", ":", ref_msg)[:64]
                    if ref == "NEEDC":
                        ref_msg = "缺 C 测试模块: " + ",".join(cmods)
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

    print(f"本侧已注册全局 {len(have)} 个：{' '.join(sorted(have))}")
    print(f"子进程上限：地址空间 {MEM_MB}MB（TRIAGE_MEM_MB 可调）、"
          f"CPU 超时+5s、文件 64MB\n")

    # ---- 逐文件表（按"离能跑多近"排：符号覆盖率降序、缺失数升序） ----
    print("== 逐文件（按离能跑多近排序）==")
    print(f"{'file':<13}{'行':>6} {'ref':<5} {'本侧':<8}{'需':>4}{'缺':>4}"
          f"{'覆盖':>6}  首个卡点")
    for r in sorted(rows, key=lambda r: (-r["cov"], r["miss"], r["file"])):
        print(f"{r['file']:<13}{r['lines']:>6} {str(r['ref']):<5} {r['status']:<8}"
              f"{r['need']:>4}{r['miss']:>4}{r['cov']*100:>5.0f}%  {r['first']}"
              + (f"   «ref: {r['ref_msg']}»" if r.get("ref_msg") else ""))
    if not a.no_ref:
        okk = ("PASS", "HARNESS", "NEEDC", "MEM")
        npass = sum(1 for r in rows if r["ref"] == "PASS")
        print(f"\n参考侧单文件独立可跑：{npass}/{len(rows)}")
        for label, st in (("缺 C 测试模块（官方 tarball 不含，**非缺陷**）", "NEEDC"),
                          ("总控 harness，不作单文件跑", "HARNESS"),
                          ("撞资源上限（TRIAGE_MEM_MB 可调）", "MEM")):
            hit = [r["file"] for r in rows if r["ref"] == st]
            if hit:
                print(f"  {label}：{' '.join(hit)}")
        sig = [r["file"] for r in rows if str(r["ref"]).startswith("SIG")]
        if sig:
            print(f"  被信号杀：{' '.join(sig)}")
        bad = [r["file"] for r in rows if r["ref"] not in okk + (None,)
               and not str(r["ref"]).startswith("SIG")]
        print(f"  **真失败（要查）**：{' '.join(bad) if bad else '无'}")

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
