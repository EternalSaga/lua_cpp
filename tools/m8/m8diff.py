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
    **本侧额外把整个测试目录转换到 `mods/` 并优先加载**：`bwcoercion`/`tracegc`
    这类模块也要是方言版，否则 `string.sub(mtname,3)` 在方言里切出的是 `'and'`
    而不是 `'band'`；参考侧仍用原目录（它要 1-based 原件）。
  * 地址掩成 ADDR、chunk 名掩成 CHUNK（两侧路径必然不同）。
  * 行号：本侧 0-based ⇒ `CHUNK:<n>: ` 里的 n 加一回参考系（dbgdiff 同一条映射）。
  * 参考侧的 stack traceback 不比对（里面有地址与 C 帧，方言映射未定），只取
    首行错误消息。
  * 随机种子：`math.randomseed` 是已知引擎偏差（AGENTS §7），`seeds 0X…:…`
    掩成 `seeds SEED`，不把随机数当语义比。
  * `all.lua` 是总控 harness（dofile 其余文件），单列 HARNESS、不作为语料；
    `heavy.lua` 是内存上限压力文件，进度/`memory:`/`size:` 是分配器口径，
    单列 MEMLIMIT（OOM 路径由 memcap.py 把关）。

VACUOUS 判据**不是输出字节数**：零输出（`_soft` 提前 return / 模块文件）或带
"testC not active"/"skipping" 才算没跑；短输出但跑完的（verybig 只打印
"testing RK"）照常判。

用法：m8diff.py [--only a,b] [--per=N] [--keep] [--report]
"""
import argparse
import atexit
import os
import re
import resource
import shutil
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


# 浮点 I/O 钉死 C locale 是**有意的方言收紧**（DIALECT §2）：参考的
# tonumber/tostring/%g 随进程 locale 漂移，本方言恒用 '.'。官方 literals.lua
# 会主动 `os.setlocale("pt_BR")` 去测 locale 小数点——那是差异的来源，不是
# 待修 bug。做法是把非 C locale **从两侧一起拿走**（LOCPATH 指向空目录，
# glibc 因此只能提供 C/POSIX），块走它自带的 "locale not available" 分支，
# 两侧输出仍逐字节可比。别在归一化里掩这一块：那会把块内 locale 无关的
# 断言（`load("a = (3,4)")` 等）也一起藏掉。
def _empty_localedir():
    d = tempfile.mkdtemp(prefix="m8loc.")
    atexit.register(shutil.rmtree, d, True)
    return d


LOCPATH_DIR = _empty_localedir()


def run(cmd, lua_path, timeout=TIMEOUT):
    env = dict(os.environ, LUA_PATH=lua_path, LUA_CPATH=";;",
               LOCPATH=LOCPATH_DIR)
    try:
        p = subprocess.run(cmd, capture_output=True, timeout=timeout, env=env,
                           preexec_fn=limits(timeout), stdin=subprocess.DEVNULL)
        return p.returncode, p.stdout.decode("latin-1"), p.stderr.decode("latin-1")
    except subprocess.TimeoutExpired:
        return -1, "", "TIMEOUT"


def norm(text, path, bump, conv=None):
    """两侧共同的归一化：掩地址、掩 chunk 名、行号映射回参考系。"""
    # chunk 名：参考侧是测试文件的绝对路径，本侧是**转换后文件**的路径
    # （--m8 档用真实文件名，官方 db.lua 的 `source` 断言才成立）。两者都掩成 CHUNK。
    if conv:
        text = re.sub(re.escape(conv),
                      lambda m: "CHUNK", text)
    text = re.sub(re.escape(path) + r"|(?<![\w./-])vm(?=:\d)", "CHUNK", text)
    if bump:
        # 本侧 0-based 的行号/列号 +1 回参考系（DIALECT §3）
        text = re.sub(r"CHUNK:(-?\d+)",
                      lambda m: f"CHUNK:{int(m.group(1)) + 1}", text)
    # 随机数引擎是**已知偏差**（AGENTS §7）：`nextvar.lua` 把 randomseed 的两个
    # 返回值打进输出。随机数不比值只比性质，这两个种子按同一口径掩掉。
    text = re.sub(r"seeds 0X[0-9a-fA-F]+:[0-9a-fA-F]+", "seeds SEED", text)
    # `math.randomseed` 的两个返回值是**引擎状态**（AGENTS §7 的已知偏差：
    # 本侧用确定性 2×64 位引擎）。math.lua 会把它们和统计范围打印出来；
    # 统计断言本身仍然跑（不满足就 goto doagain，打不出这行）。
    text = re.sub(r"random seeds: .*", "random seeds: SEED", text)
    text = re.sub(r"float random range in \d+ calls: \[.*\]",
                  "float random range in N calls: RANGE", text)
    text = re.sub(r"integer random range in \d+ calls: \[.*\]",
                  "integer random range in N calls: RANGE", text)
    # constructs.lua 用 `math.random(0,1)` 选常量折叠分支（0/1），两个分支
    # 语义等价，只影响这一行打印；随机引擎是已知偏差（AGENTS §7）。
    text = re.sub(r"testing short-circuit optimizations \([01]\)",
                  "testing short-circuit optimizations (GLOB1)", text)
    # `table.sort` 在 n > 128 时用**随机主元**（AGENTS §7：参考自己也不复现），
    # 官方 sort.lua 把耗时和比较次数打进输出。两者都是诊断数字，不是排序结果；
    # 排序正确性由同一文件里的逐元素断言把关。
    text = re.sub(r"in \d+\.\d+ msec", "in TIME msec", text)
    text = re.sub(r"with \d+ comparisons", "with N comparisons", text)
    return ADDR.sub("ADDR", text)


def prepare_mods(tmpdir):
    """把测试目录里的**模块**也转换一份，供 `require` 用。

    官方套件不是一个文件：`bitwise` 开头 `require "bwcoercion"`、`locals`/`gengc`
    要 `require "tracegc"`。m8diff 只转换主文件时，这些 require 加载的是**未转换
    的 1-based 源码**——`bwcoercion` 的 `string.sub(mtname, 3)` 在方言里切出
    `"and"` 而不是 `"band"`，bitwise.lua:86 的 `string.find(msg, "'band'")`
    就永远失败。这不是库或转换器的语义错，是**测试环境只转换了一半**。
    转换失败的文件跳过（require 会回落到原始目录）。
    """
    moddir = os.path.join(tmpdir, "mods")
    os.makedirs(moddir, exist_ok=True)
    for fn in os.listdir(TESTS):
        if not fn.endswith(".lua"):
            continue
        out = os.path.join(moddir, fn)
        r = subprocess.run([sys.executable, TRANS, os.path.join(TESTS, fn),
                            "-o", out], capture_output=True, text=True)
        if r.returncode != 0 and os.path.exists(out):
            os.unlink(out)
    return moddir


def lua_path_for(moddir):
    return (os.path.join(moddir, "?.lua") + ";" +
            os.path.join(TESTS, "?.lua") + ";;")


def ref_side(path):
    rc, out, err = run([REFRUN, "-e", PRELUDE, path],
                       os.path.join(TESTS, "?.lua") + ";;")
    lines = out.splitlines()
    if rc != 0:
        first = next((ln for ln in err.splitlines() if ln.strip()), "(no message)")
        # traceback 从第二行开始，不比对
        if first.startswith(path) or ": " in first:
            lines.append("ERR\t" + first)
        lines.append(f"RC\t{rc}")
    return "\n".join(lines)


def our_side(conv, moddir):
    rc, out, err = run([VMDRIVER, "--m8", "-e", PRELUDE, conv],
                       lua_path_for(moddir))
    lines = [ln for ln in out.splitlines()
             if not (ln.startswith("OOM\t") or ln.startswith("RETRY\t"))]
    if rc != 0:
        lines.append(f"RC\t{rc}")
        if err.strip():
            lines.append("STDERR\t" + err.strip().splitlines()[0])
    return "\n".join(lines)


def convert(path, tmpdir):
    # 与官方文件同名：`debug.getinfo().source` 里带的是这个文件名（db.lua:363）。
    conv = os.path.join(tmpdir, os.path.basename(path))
    hits = os.path.join(tmpdir, os.path.basename(path) + ".hits.json")
    r = subprocess.run([sys.executable, TRANS, path, "-o", conv, "--hits", hits],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return None, None, r.stderr[:200]
    import json
    return conv, json.load(open(hits)), ""


def one(path, tmpdir, moddir, keep=False):
    name = os.path.basename(path)[:-4]
    # `all.lua` 是官方套件的**总控 harness**（设置全局、dofile 其余文件），
    # 不是语言测试。triage 早就把它标成 HARNESS；逐文件跑它 = 再跑一遍全套，
    # 还会把 heavy 的 `toomanyidx` 带进来。显式判掉，别让它藏在 VACUOUS 里。
    if name == "all":
        return name, "HARNESS", ["  官方套件总控脚本（dofile 其余文件），不作为单文件语料"]
    if name == "heavy":
        # heavy.lua 是**内存上限压力**文件：它靠 `for i = 1, math.huge` 把分配
        # 逼到失败，输出里的 `memory:` / `size:` 直接是分配器口径（参考 8+ 字节
        # 标签槽、本侧 16 字节 Value），两侧必然不同（AGENTS §7 的同类偏差）。
        # 它不在 all.lua 的常规清单里；OOM 行为由 memcap.py 的"加帽前后同结果"
        # 把关，不在这里假装逐字节可比。
        return name, "MEMLIMIT", [
            "  内存上限压力文件：进度/memory/size 是分配器口径，不可逐字节比",
            "  OOM 路径的判据是 memcap.py（加帽前后同结果），不是本网",
        ]
    conv, hits, err = convert(path, tmpdir)
    if conv is None:
        return name, "TRANSFAIL", [err]
    a = norm(ref_side(path), path, bump=False)
    b = norm(our_side(conv, moddir), path, bump=True, conv=conv)
    nedit = sum(len(v) for v in hits["rules"].values())
    nflag = sum(len(v) for v in hits["flags"].values())
    # **VACUOUS：参考侧压根没跑才算"这条对拍不可能失败"**（AGENTS §1.3）。
    # 判据不能按"输出字节数"一刀切：`verybig.lua` 跑完 152 行只打印
    # "testing RK"（11 字节），`utf8.lua` 也只多一行 "ok"——它们是真跑完的，
    # 按 32 字节门槛会被误判成空条。真正的空条只有三种形状：零输出（`_soft`
    # 提前 return / 模块文件），以及 ltests 的 "testC not active: skipping"。
    if not a.strip() or "testC not active" in a or "skipping" in a.lower():
        return name, "VACUOUS", [f"  参考侧输出 {len(a.strip())} 字节且带跳过标记"
                                 f" ⇒ 两侧都没真正执行（不是通过）"]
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
    moddir = prepare_mods(tmpdir)
    if a.keep:
        print(f"转换后的文件在 {tmpdir}", file=sys.stderr)
    npass, rows = 0, []
    for f in files:
        name, st, diffs = one(f, tmpdir, moddir)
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
