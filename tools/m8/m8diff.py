#!/usr/bin/env python3
"""m8diff — 转换器的**预言机**（长程计划 §5 红线 1）。

对每个官方测试文件：
    参考侧：refrun 跑**原始**文件（1-based）
    本侧：  vmdriver --m8 跑**转换后**的文件（0-based 方言）
两侧输出逐字节比。转换器写错一条规则，就会在某一行炸出来——**转换器不需要
"正确"，需要"错的时候一定响"**，所以这张网的产物不是"通过率"，是"每条规则的
反例在哪个文件的哪一行"。

两侧必须**只差方言**，所以先把环境对齐：
  * 同一个 harness 前缀（`-e`，两侧各跑一遍）：官方文件靠它拿 `_soft`/`_port`
    这些 all.lua 才会注入的全局。为什么不能拼进文件：`global` 声明是逐 chunk 的
    （实测），拼进去会把非严格的 chunk 变成严格的。
  * 同一个 `LUA_PATH`：`require"tracegc"` 是**同目录的 Lua 模块**（不是 C 模块，
    这是本轮订正的一条错登记），不设 path 两侧都会 module not found。
  * 地址掩成 ADDR、chunk 名掩成 CHUNK（两侧路径必然不同）。
  * 行号：本侧 0-based ⇒ `CHUNK:<n>: ` 里的 n 加一回参考系（dbgdiff 同一条映射）。
  * 参考侧的 stack traceback 不比对（里面有地址与 C 帧，方言映射未定），只取
    首行错误消息。

用法：m8diff.py [--only a,b] [--per=N] [--keep] [--report]
"""
import argparse
import os
import re
import resource
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
REFDIR = open(os.path.join(ROOT, "tools", ".refdir")).read().strip()
TESTS = open(os.path.join(ROOT, "tools", ".testsdir")).read().strip()
REFRUN = os.path.join(REFDIR, "refrun")
VMDRIVER = os.path.join(BUILD, "vmdriver")
TRANS = os.path.join(HERE, "dialect_trans.py")

MEM_MB = int(os.environ.get("M8_MEM_MB", "2048"))
TIMEOUT = int(os.environ.get("M8_TIMEOUT", "90"))

# harness 前缀：官方文件里那些"由 all.lua 注入"的全局。值取 true = 跳过长测试
# （与 triage 同一档），T 取 nil = 两侧一起跳过 ltests 门后的段落（gaps.json 的
# ltests-T 登记）。**不许**在这里写 `global`：声明是逐 chunk 的，对本侧那个
# 严格 chunk 无效，反而会把非严格的 chunk 变严格。
PRELUDE = "_soft, _port, _nomsg, T = true, true, true, nil\n" \
          "function Message(m) end\n"

ADDR = re.compile(r"0x[0-9a-fA-F]+")


def limits(cpu_s):
    def apply():
        cap = MEM_MB * 1024 * 1024
        resource.setrlimit(resource.RLIMIT_AS, (cap, cap))
        resource.setrlimit(resource.RLIMIT_CPU, (cpu_s, cpu_s + 2))
        resource.setrlimit(resource.RLIMIT_FSIZE, (64 << 20, 64 << 20))
    return apply


def run(cmd, timeout=TIMEOUT):
    env = dict(os.environ, LUA_PATH=os.path.join(TESTS, "?.lua") + ";;",
               LUA_CPATH=";;")
    try:
        p = subprocess.run(cmd, capture_output=True, timeout=timeout, env=env,
                           preexec_fn=limits(timeout), stdin=subprocess.DEVNULL)
        return p.returncode, p.stdout.decode("latin-1"), p.stderr.decode("latin-1")
    except subprocess.TimeoutExpired:
        return -1, "", "TIMEOUT"


def norm(text, path, bump):
    """两侧共同的归一化：掩地址、掩 chunk 名、行号映射回参考系。"""
    # chunk 名：参考侧是测试文件的绝对路径，本侧驱动写死 @vm ⇒ 渲染成 vm
    text = re.sub(re.escape(path) + r"|(?<![\w./-])vm(?=:\d)", "CHUNK", text)
    if bump:
        # 本侧 0-based 的行号/列号 +1 回参考系（DIALECT §3）
        text = re.sub(r"CHUNK:(-?\d+)",
                      lambda m: f"CHUNK:{int(m.group(1)) + 1}", text)
    return ADDR.sub("ADDR", text)


def ref_side(path):
    rc, out, err = run([REFRUN, "-e", PRELUDE, path])
    lines = out.splitlines()
    if rc != 0:
        first = next((ln for ln in err.splitlines() if ln.strip()), "(no message)")
        # traceback 从第二行开始，不比对
        if first.startswith(path) or ": " in first:
            lines.append("ERR\t" + first)
        lines.append(f"RC\t{rc}")
    return "\n".join(lines)


def our_side(conv):
    rc, out, err = run([VMDRIVER, "--m8", "-e", PRELUDE, conv])
    lines = [ln for ln in out.splitlines()
             if not (ln.startswith("OOM\t") or ln.startswith("RETRY\t"))]
    if rc != 0:
        lines.append(f"RC\t{rc}")
        if err.strip():
            lines.append("STDERR\t" + err.strip().splitlines()[0])
    return "\n".join(lines)


def convert(path, tmpdir):
    conv = os.path.join(tmpdir, os.path.basename(path) + ".conv.lua")
    hits = os.path.join(tmpdir, os.path.basename(path) + ".hits.json")
    r = subprocess.run([sys.executable, TRANS, path, "-o", conv, "--hits", hits],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return None, None, r.stderr[:200]
    import json
    return conv, json.load(open(hits)), ""


def one(path, tmpdir, keep=False):
    name = os.path.basename(path)[:-4]
    conv, hits, err = convert(path, tmpdir)
    if conv is None:
        return name, "TRANSFAIL", [err]
    a = norm(ref_side(path), path, bump=False)
    b = norm(our_side(conv), path, bump=True)
    nedit = sum(len(v) for v in hits["rules"].values())
    nflag = sum(len(v) for v in hits["flags"].values())
    # **VACUOUS：两侧都几乎不输出 ⇒ 这条"通过"是假的**（AGENTS §1.3：不可能失败的
    # 检查比没有检查更糟）。实测第一轮"6 个文件通过"里 5 个是 0 字节——api/code/
    # memerr 开头就 `if not T then return end`（ltests 门后，两侧一起跳过），
    # big/bwcoercion 被 _soft 挡掉。判据必须把这种"通过"挑出来，否则整张网是空的。
    if len(a.strip()) < 32:
        return name, "VACUOUS", [f"  参考侧只输出 {len(a.strip())} 字节 ⇒ 这条对拍"
                                 f"几乎不可能失败（多半是 `if not T then return end`"
                                 f" 门后，两侧一起跳过）"]
    if a == b:
        return name, "PASS", [f"  （改写 {nedit} 处，报旗 {nflag} 处，"
                              f"参考侧输出 {len(a)} 字节）"]
    la, lb = a.splitlines(), b.splitlines()
    diffs = []
    for i in range(max(len(la), len(lb))):
        x = la[i] if i < len(la) else "<无>"
        y = lb[i] if i < len(lb) else "<无>"
        if x != y:
            diffs.append(f"  L{i + 1} 参考| {x[:110]}\n       本侧| {y[:110]}")
        if len(diffs) >= 6:
            break
    diffs.insert(0, f"  （改写 {nedit} 处，报旗 {nflag} 处）")
    return name, "DIFF", diffs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", help="逗号分隔的文件名（不带 .lua）")
    ap.add_argument("--keep", action="store_true", help="留下转换后的文件")
    ap.add_argument("--report", action="store_true")
    a = ap.parse_args()
    files = sorted(os.path.join(TESTS, f) for f in os.listdir(TESTS)
                   if f.endswith(".lua"))
    if a.only:
        want = set(a.only.split(","))
        files = [f for f in files if os.path.basename(f)[:-4] in want]
    tmpdir = tempfile.mkdtemp(prefix="m8.")
    if a.keep:
        print(f"转换后的文件在 {tmpdir}", file=sys.stderr)
    npass, rows = 0, []
    for f in files:
        name, st, diffs = one(f, tmpdir)
        rows.append((name, st, diffs))
        if st == "PASS":
            npass += 1
            print(f"✓ {name}")
        elif a.report or st == "TRANSFAIL":
            print(f"✗ {name} [{st}]")
            for d in diffs:
                print(d)
    print(f"\n== m8diff: {npass}/{len(files)} 个文件逐字节对拍通过 ==")
    if not a.report:
        by = {}
        for name, st, _ in rows:
            by.setdefault(st, []).append(name)
        for st in sorted(by, key=lambda s: -len(by[s])):
            print(f"  {st:<10} {len(by[st]):>2}  {' '.join(sorted(by[st]))}")
    return 0 if npass == len(files) else 1


if __name__ == "__main__":
    sys.exit(main())
