#!/usr/bin/env python3
"""m8diff — 转换器的**预言机**（git:docs/长程计划-M6收尾与M8.md §5 红线 1）。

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
  * 随机种子：`math.randomseed` 是已知引擎偏差（git:AGENTS.md §7），`seeds 0X…:…`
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
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
BUILD = os.path.abspath(os.environ.get("LUACPP_BUILD",
                                        os.path.join(ROOT, "build")))
REFDIR = open(os.path.join(ROOT, "tools", ".refdir")).read().strip()
TESTS = open(os.path.join(ROOT, "tools", ".testsdir")).read().strip()
REFRUN = os.path.join(REFDIR, "refrun")
VMDRIVER = os.path.join(BUILD, "vmdriver")
# 独立解释器：`files.lua` / `main.lua` 是**端到端**测 CLI 的（arg 表、
# 用 progname 起子进程、-e/-l 旗标），refrun/vmdriver 这种最小宿主跑不了。
# 参考侧的解释器由 build_ref.sh 的 `make linux` 一并产出。
REF_LUA = os.path.join(REFDIR, "src", "lua")
OUR_LUA = os.path.join(BUILD, "luacpp")
TRANS = os.path.join(HERE, "dialect_trans.py")

MEM_MB = int(os.environ.get("M8_MEM_MB", "2048"))
TIMEOUT = int(os.environ.get("M8_TIMEOUT", "90"))

# harness 前缀：官方文件里那些"由 all.lua 注入"的全局。值取 true = 跳过长测试
# （与 triage 同一档），T 取 nil = 两侧一起跳过 ltests 门后的段落（gaps.json 的
# ltests-T 登记）。**不许**在这里写 `global`：声明是逐 chunk 的，对本侧那个
# 严格 chunk 无效，反而会把非严格的 chunk 变严格。
# ---------------------------------------------------------------- 门（gate）
#
# 官方 all.lua:25-29 的默认是 **_soft = _port = _nomsg = false**（全测）。
# 三个都置 true 是官方自己的**降门模式**（`_U`，"跑别人的测试时快一点"）：
#   _soft  跳过慢的（big 整个文件、verybig、coroutine:835、errors:539 的
#          "把 Lua 栈打爆"那一节……）
#   _port  跳过不便携的（files 的 popen/execute 要用**真的解释器二进制** +
#          arg 表；attrib 要 libs/ 与生成的 names.lua）
#   _nomsg 跳过"没测到"的提示
#
# **所以 "N/34" 必须带门档才有意义**，而门档就打在输出行上（`GATE_MODE`）。
#
# 实测（2026-11-03）：**降门 25/34、全门 25/34**，两档都 0 个 DIFF。
# 全门那 9 个不是 PASS 的各有去处：
#   · `attrib` / `main`  GATED —— 要 dlopen 测试用 C 模块（本工程明确不提供），
#     每次运行都现量一遍"参考 LOADED / 本侧 NO"作为免罪依据（见 GATED_DIFF）
#   · `api` / `code` / `memerr`  GATED —— ltests（T 门后）
#   · `bwcoercion` / `tracegc`  MODULE —— 被 PASS 的 bitwise / cstack 加载
#   · `all` HARNESS、`heavy` MEMLIMIT
# 两档的 PASS 集合**不是同一批**（降门多 attrib、全门多 big/verybig/errors/files），
# 数字恰好同值纯属巧合——所以 `test.sh full` 里两档都跑。
#
# 历史（2026-11-02，全门 21/34）记在这里是为了别再走一遍：
#   · `verybig`  生成串里的索引是参考写法 ⇒ 转换器人工分支（已修，见 HAND）
#   · `errors`   ① `errerr` 在栈顶还要 new_string+push ⇒ 无限递归打崩进程；
#                ② 处理栈溢出期间收栈把保护点剪掉 ⇒ ERRERR 从内层 pcall 穿出去；
#                ③ 输出里的绝对深度 999965/999966 是 git:AGENTS.md §7 的已登记偏差
#                （norm 掩计数；深度机制由 cstack.lua 的 250044 逐字节钉着）
#   · `attrib`   要 libs/*.so（现在由 fetch_tests.sh 编）；编出来之后差异才
#                真正落在 dlopen 上 —— 之前 refrun 加载不了 .so，**两侧在同一行
#                中止，整段 C 模块测试根本没被比较过**（假覆盖）
#   · `files`    ① 要 arg 表 + popen 调 progname + 不可 seek 的 stdin：
#                走真 CLI（CLI_TESTS）；② stdin 以前是 /dev/null，它可 seek，
#                参考侧自己就在 files.lua:272 断言失败
#   · `main`     同上走真 CLI；顺带抓出两个 CLI 可观测形状：LUA_INIT 的 chunk
#                名（`=LUA_INIT`，不是 `=(command line)`）与多段警告只打一次前缀
#   · `big`      转换器人工分支（format 的哪个实参是键）+ 按 all.lua 放进协程
# 曾经还有第 7 个：`coroutine` 全门下本侧 `ERR stack overflow`。根因是
# `auxresume` 少一格 `lua_checkstack(L, nres+1)`（lcorolib.c:42），已修；
# 定位过程与"为什么 291 行那个 print 是错的线索"见 PLAN 同日子条目。
# 门档**可切**（`--gate=reduced|full`，默认 reduced）。
#
# 为什么默认仍是降门：它快一半，且降门覆盖了 attrib 的其余段落。**但提交门槛
# （test.sh full）两档都跑**——只跑降门等于"全门回归可以带着过关"。
GATES = {"reduced": ("true, true, true", "降门(_soft/_port/_nomsg=true)"),
         "full": ("false, false, false", "全门(_soft/_port/_nomsg=false)")}
GATE = os.environ.get("M8_GATE", "reduced")
if GATE not in GATES:
    sys.exit(f"--gate/M8_GATE 只认 {'/'.join(GATES)}，收到 {GATE!r}")
GATE_MODE = GATES[GATE][1]

PRELUDE = f"_soft, _port, _nomsg, T = {GATES[GATE][0]}, nil\n" \
          "function Message(m) end\n"

ADDR = re.compile(r"0x[0-9a-fA-F]+")


# ------------------------------------------------------------------ 内存帽
#
# 官方语料里有会把内存吃光的文件（`coroutine` 实测峰值 RSS：常规构建 286MB、
# asan 构建 724MB —— 这两个数是量出来的，见 `--negctl` 的 F/G 格），所以必须
# 有帽。**但一条帽不够用**，原因是 asan：
#
#   asan 启动时要**预留** ~14TB 影子地址空间（实测 `/proc/self/maps` 里
#   `2008fff7000-10007fff8000` 跨 14.00 TiB，而同一个进程 `VmRSS` 只有 17 MiB
#   —— 那是预留，不是占用，Linux 默认启发式 overcommit 下不花钱）。
#   `RLIMIT_AS` 卡的正是**预留**，所以 2GB 的帽会让 asan **连启动都起不来**，
#   而 asan 自己的报错点名了原因：
#     ReserveShadowMemoryRange failed ... Perhaps you're using ulimit -v or -d
#   把帽提到能让它起的量（≥20TB，实测 `VmPeak` = 20.0 TiB）等于没有帽——
#   这台机器只有 30GB 物理内存。
#
# 所以两条帽并存，各管各的：
#   * `RLIMIT_AS`：**能用就用**（常规构建）。硬边界、无竞态。
#   * **RSS 看门狗：永远开。** 它是 asan 档唯一的帽，也是"RLIMIT_AS 哪天悄悄
#     失效"时的兜底。代价是两次采样之间有窗口（`POLL_S`），所以它是**软**边界：
#     超帽的进程最多多跑「分配速率 × POLL_S」才被打断。要精确记账得用 cgroup
#     （`systemd-run --user -p MemoryMax=` 实测可用），但那把门槛绑在 user bus
#     上，容器/CI 里就没有了 —— 取舍记在 PLAN。
#
# **用哪条不靠构建目录名猜**：对**真正要跑的那个二进制**探一次（`_as_usable`）。
# 名字里带 asan 而实际不是、或反过来，都不会让帽选错方向（"以为有帽其实没帽"
# 是这一族里最坏的那种错）。探测结论打在输出行上，变了就看得见。
RSS_CAP_MB = int(os.environ.get("M8_RSS_CAP_MB", str(MEM_MB)))
POLL_S = float(os.environ.get("M8_POLL_S", "0.02"))
_AS_OK = {}          # 可执行文件 → 能否在 RLIMIT_AS 下启动


def _rss_bytes(pid):
    try:
        with open(f"/proc/{pid}/statm") as f:
            return int(f.read().split()[1]) * resource.getpagesize()
    except (OSError, ValueError, IndexError):
        return 0          # 读不到/已退出：交给 wait 的结果说话


def _as_usable(exe):
    """这个二进制能在 `RLIMIT_AS = MEM_MB` 下启动吗？（asan 不能，见上）"""
    if exe not in _AS_OK:
        with tempfile.NamedTemporaryFile("w", suffix=".lua", delete=False) as f:
            f.write('print("m8cap-probe")\n')
            probe = f.name
        try:
            p = subprocess.run(
                [exe, probe], capture_output=True, timeout=120,
                stdin=subprocess.DEVNULL,
                preexec_fn=lambda: resource.setrlimit(
                    resource.RLIMIT_AS, (MEM_MB * 1024 * 1024,) * 2))
            _AS_OK[exe] = (p.returncode == 0
                           and "m8cap-probe" in p.stdout.decode("latin-1"))
        except (subprocess.TimeoutExpired, OSError):
            _AS_OK[exe] = False
        finally:
            os.unlink(probe)
    return _AS_OK[exe]


def _kill_tree(p):
    """杀**整个进程组**（git:AGENTS.md §5）：官方 files.lua 会 spawn 子进程，只杀父
    进程会留下吃内存的孤儿，而外层超时一消失，连它自己的定时器都没了。"""
    try:
        os.killpg(os.getpgid(p.pid), signal.SIGKILL)
    except (ProcessLookupError, PermissionError, OSError):
        try:
            p.kill()
        except OSError:
            pass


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


def run(cmd, lua_path, timeout=TIMEOUT, stdin_pipe=False):
    env = dict(os.environ, LUA_PATH=lua_path, LUA_CPATH=";;",
               LOCPATH=LOCPATH_DIR)
    cap_as = _as_usable(cmd[0])

    def apply():
        if cap_as:
            cap = MEM_MB * 1024 * 1024
            resource.setrlimit(resource.RLIMIT_AS, (cap, cap))
        resource.setrlimit(resource.RLIMIT_CPU, (timeout, timeout + 2))
        resource.setrlimit(resource.RLIMIT_FSIZE, (64 << 20, 64 << 20))

    # 输出进**文件**而不是管道：管道写满 64KB 就会阻塞子进程，而我们一边等
    # 一边要先腾出手查 RSS（不是一直在读）——那就是死锁的配方。
    with tempfile.TemporaryFile() as fo, tempfile.TemporaryFile() as fe:
        try:
            p = subprocess.Popen(
                cmd, stdout=fo, stderr=fe, env=env,
                preexec_fn=apply,
                # `files.lua` 的 "invalid seek" 那格要求 stdin **不可 seek**。
                # 现在的默认是 /dev/null——它可 seek，于是参考侧自己就先断言
                # 失败（实测 2026-11-03：参考在 files.lua:272 处红）。给一根
                # 立刻关掉的空管道：可读到 EOF、不可 seek（ESPIPE）。
                stdin=subprocess.PIPE if stdin_pipe else subprocess.DEVNULL,
                # **工作目录是测试目录**：官方套件本来就是 `cd testes && lua ...`
                # 跑的，`attrib.lua` 用相对路径 `libs/...` 建/删模块文件，从仓库
                # 根跑会在第一步就 "cannot open file 'libs/names.lua'"（参考侧
                # 也一样），于是那一整段根本没被比较过。
                cwd=TESTS,
                start_new_session=True)
            if stdin_pipe:
                p.stdin.close()
        except OSError as e:
            return -1, "", f"EXECFAIL {e}"
        why, t0, cap_rss = "", time.monotonic(), RSS_CAP_MB * 1024 * 1024
        while True:
            try:
                rc = p.wait(timeout=POLL_S)
                break
            except subprocess.TimeoutExpired:
                pass
            if time.monotonic() - t0 > timeout:
                why = "TIMEOUT"
            elif _rss_bytes(p.pid) > cap_rss:
                why = f"MEMOUT rss>{RSS_CAP_MB}MB"
            if why:
                _kill_tree(p)
                try:
                    p.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    pass
                rc = -1
                break
        fo.seek(0)
        out = fo.read().decode("latin-1")
        fe.seek(0)
        err = fe.read().decode("latin-1")
    # `why` 放在 stderr **第一行**：our_side 取的是 `err.splitlines()[0]`，
    # 这样"被帽杀掉"与"asan 报告"在账本上是两行不同的话，不会混成"本侧无输出"。
    # （asan 起不来时 m8diff 只报"本侧无输出"，第一眼看起来像转换器坏了。）
    return (rc, out, why + "\n" + err) if why else (rc, out, err)


def cli_side(exe, script, prelude, lua_path):
    """用**真解释器**跑一个端到端 CLI 测试（`files.lua` / `main.lua`）。

    * stdin 是空管道：官方 `files.lua` 的 "invalid seek" 那格要求 stdin 不可
      seek（`/dev/null` 可 seek，参考侧自己就会先断言失败）。
    * 前置全局（`_soft/_port/...`）走 `-e "dofile(<prelude>)"`：本侧 CLI 的
      `-e` chunk 是严格档，直接写 `_soft = false` 会报"未声明"；而 `dofile`
      加载的是普通 chunk——正是官方 all.lua 注入全局的形状。
    * 解释器路径本身（`progname`）会出现在输出里（`main.lua` 直接打印它，
      错误行也以它开头），掩成 PRG；被测程序用 progname 起的**子进程**也因此
      继承同一个解释器。
    * 版本横幅（`-v`）**刻意不同**（git:AGENTS.md §7 / clidiff 的排除项），两侧都掩成
      一行 BANNER；`main.lua` 只从里面 `string.match("Lua %d+%.%d+%.%d+")`，
      两侧都得到 5.5.1。
    """
    rc, out, err = run([exe, "-e", f"dofile({prelude!r})", script],
                       lua_path, stdin_pipe=True)
    lines = []
    for ln in out.splitlines():
        if ln.startswith(("OOM\t", "RETRY\t")):
            continue
        if (re.match(r"^Lua \d+\.\d+\.\d+  Copyright", ln)
                or re.match(r"^Luacpp \d+\.\d+", ln)
                or re.match(r"^Copyright \(C\) 1994-2026 Lua\.org", ln)):
            if not lines or lines[-1] != "BANNER":
                lines.append("BANNER")
            continue
        lines.append(ln.replace(exe, "PRG"))
    if rc != 0:
        first = next((ln for ln in err.splitlines() if ln.startswith(exe)), None)
        if first is not None:
            lines.append("ERR\t" + first.replace(exe, "PRG"))
        lines.append(f"RC\t{rc}")
    return "\n".join(lines)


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
        # `LUA_INIT` 是**字面 chunk 名**（`=LUA_INIT` 渲染后没有路径，不走
        # CHUNK 那条掩码），行号同样要 +1。官方 main.lua:171 断言消息以
        # `LUA_INIT:1: ` 开头。
        text = re.sub(r"(LUA_INIT(?:_5_5)?):(-?\d+)",
                      lambda m: f"{m.group(1)}:{int(m.group(2)) + 1}", text)
    # 随机数引擎是**已知偏差**（git:AGENTS.md §7）：`nextvar.lua` 把 randomseed 的两个
    # 返回值打进输出。随机数不比值只比性质，这两个种子按同一口径掩掉。
    text = re.sub(r"seeds 0X[0-9a-fA-F]+:[0-9a-fA-F]+", "seeds SEED", text)
    # `math.randomseed` 的两个返回值是**引擎状态**（git:AGENTS.md §7 的已知偏差：
    # 本侧用确定性 2×64 位引擎）。math.lua 会把它们和统计范围打印出来；
    # 统计断言本身仍然跑（不满足就 goto doagain，打不出这行）。
    text = re.sub(r"random seeds: .*", "random seeds: SEED", text)
    text = re.sub(r"float random range in \d+ calls: \[.*\]",
                  "float random range in N calls: RANGE", text)
    text = re.sub(r"integer random range in \d+ calls: \[.*\]",
                  "integer random range in N calls: RANGE", text)
    # constructs.lua 用 `math.random(0,1)` 选常量折叠分支（0/1），两个分支
    # 语义等价，只影响这一行打印；随机引擎是已知偏差（git:AGENTS.md §7）。
    text = re.sub(r"testing short-circuit optimizations \([01]\)",
                  "testing short-circuit optimizations (GLOB1)", text)
    # `table.sort` 在 n > 128 时用**随机主元**（git:AGENTS.md §7：参考自己也不复现），
    # 官方 sort.lua 把耗时和比较次数打进输出。两者都是诊断数字，不是排序结果；
    # 排序正确性由同一文件里的逐元素断言把关。
    text = re.sub(r"in \d+\.\d+ msec", "in TIME msec", text)
    text = re.sub(r"with \d+ comparisons", "with N comparisons", text)
    # `errors.lua` 的"把 Lua 栈打爆"那一段会把**触发深度**打印出来
    # （`(expected stack overflow after 999965 calls)`）。两侧的绝对槽数不同是
    # **已登记偏差**（git:AGENTS.md §7：Lua 栈上限相关的阈值差 +1 到 +20，随形状变；
    # 本形状实测 +1）。这里只掩计数，不掩"溢出确实发生了"——前后还有
    # `checkstackmessage` 的 `string.find(m, "stack overflow")` 断言在跑。
    # 深度机制本身由 `cstack.lua` 的 `final count: 250044` **逐字节**钉着
    # （那条两侧同值），所以这里不是把唯一一条深度判据放过。
    text = re.sub(r"\(expected stack overflow after \d+ calls\)",
                  "(expected stack overflow after N calls)", text)
    # `os.tmpname()` 的文件名两侧必然不同（各进程随机生成）。官方测试只是把它
    # 打印出来做诊断（`main.lua` 的 "(temporary program file used…)"），不参与
    # 任何断言；不掩掉的话每一轮都是假红。
    text = re.sub(r"/tmp/lua_[A-Za-z0-9]+", "TMPNAME", text)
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


# ------------------------------------------------------------------ 账本分类
#
# VACUOUS 的原意是对的："这条对拍不可能失败，所以不算通过"（git:AGENTS.md §1.3）。
# 但**作为覆盖率账本它是错的**：它把两种完全不同的东西塞进同一个标签——
#   · `bwcoercion`/`tracegc` 是**模块文件**，单跑当然没输出，可它们真的被跑过
#     （`bitwise` require bwcoercion；`cstack`/`locals` 调 tracegc.start/stop，
#      而这三个文件都在 PASS 列）；
#   · `api`/`code`/`memerr`/`big`/`main` 是**真的没跑**（各自卡在 ltests、
#     `_soft`+协程包装、CLI 能力后面）。
# 混在一起的后果是 **25/34 低报了实际覆盖**，而且没人会去查一个已经写着
# "没通过"的数字。所以这里把 VACUOUS 拆成三类，并且**只有派生出来的那条边
# 才算数**：
#
#   MODULE        覆盖图里存在一条"某个 PASS 文件加载了它"的边 ⇒ 已覆盖
#   GATED:<原因>  显式登记的例外（每条写清卡在哪、要什么才能跑）
#   UNCLASSIFIED  两者都不是 ⇒ **判红**。新增一个"单跑没输出又没人加载"的文件
#                 会当场响，而不是悄悄多一个 VACUOUS。
#
# 覆盖图是**从测试文件里扫出来的**，不是手抄的（git:AGENTS.md §4 推导值不落盘）。
# 于是"bitwise 不再 require bwcoercion"或"bitwise 不过了"都会让 bwcoercion
# 掉进 UNCLASSIFIED —— 这条覆盖声明自己是有负对照的（见 --negctl）。
_LOAD_PAT = re.compile(
    r"""(?:require|dofile|loadfile)\s*\(?\s*(?:\[\[|['"])([\w./-]+)(?:\]\]|['"])""")


def coverage_graph(tests_dir):
    """module 名 → 加载它的文件集合（只统计测试目录里真实存在的名字）。"""
    names = {f.stem for f in Path(tests_dir).glob("*.lua")}
    cov = {}
    for f in sorted(Path(tests_dir).glob("*.lua")):
        t = f.read_text(encoding="utf-8", errors="replace")
        for m in _LOAD_PAT.finditer(t):
            n = m.group(1).split("/")[-1]
            if n in names and n != f.stem:
                cov.setdefault(n, set()).add(f.stem)
    return cov


# 显式例外：单跑没输出、且**没有**任何 PASS 文件加载它。每条都要写清"卡在什么
# 后面"与"要什么才能跑"，否则它就是个逃避分类的洞。
GATED = {
    "api": "ltests（T 门后；482 处 T.* 的量化见 PLAN）",
    "code": "ltests（同上）",
    "memerr": "ltests（同上）",
    "big": "_soft 为真时提前 return；且 all.lua:180 用 coroutine.wrap 跑它",
    "main": "CLI 能力（-i/REPL 未做；其余旗标第十二刀已接）",
}

# 端到端 CLI 测试：**必须用真解释器跑**，refrun/vmdriver 这种最小宿主没有
# `arg` 表、也没有"用 progname 起子进程"的能力。官方套件本来就是这么跑它们的。
CLI_TESTS = {
    "files": "arg 表 + popen 调 progname + 不可 seek 的 stdin，全是 CLI 面",
    "main": "整份文件就是 CLI 旗标测试（-e/-l/-v/-i/--/stdin），必须真解释器跑",
    # `attrib` 的 C 模块段要 `package.loadlib("libs/lib1.so")`：**解释器必须
    # 把 lua_* 符号导出到动态符号表**（参考的 `make linux` 带 `-Wl,-E`），
    # refrun 没有 ⇒ 参考侧也在同一行中止，整段 C 模块测试根本没被比较过。
    "attrib": "要真的 dlopen 测试用 C 模块（-Wl,-E 的解释器）",
}

# 全门下的显式例外：文件本身**跑不完**，卡在"本工程明确不提供的宿主能力"上。
# 与 GATED（VACUOUS）不同，这里是两侧都跑出了输出。**判据不是"红了就免罪"**：
# 每次运行都**现量一次**这个能力差（参考解释器能 dlopen 测试用 C 模块、本侧
# 不能），量不出这个差就回去判红。`--negctl` 的 H/I/J 格钉着。
GATED_DIFF = {
    # 名字 → (原因, 参考侧分叉行必须含的标记, 本侧最后一行必须含的标记)。
    # 两个标记都是**判据的一部分**，缺一不可：
    #   * 参考侧标记证明它确实走到了 C 模块那一步（`attrib` 成功加载 lib1.so
    #     之后才打 "testing external strings"；`main` 的 `-l lib2-v2` 过了才会
    #     打到 "testing warnings"）；
    #   * 本侧标记证明**我们是在同一处断的**（main 是 `-l` 的 require 失败，
    #     attrib 是 loadlib 那条 assert）。只看参考侧那一行不够：我们更早死掉时
    #     输出是前缀，"参考侧下一行"照样会命中标记——实测 `warn` 的回归就这样
    #     被吞过一次。加本侧标记之后，LUA_INIT/警告这类更早的回归会落回 DIFF。
    "attrib": ("C 模块段要 package.loadlib 加载 libs/*.so；本工程明确不夹带 dlopen",
               "testing external strings",
               "CHUNK:272: assertion failed!"),
    "main": ("`-l lib2-v2` 要从 ./libs/?.so 加载 C 模块；同上",
             "testing warnings",
             "error loading module 'lib2-v2'"),
}

# dlopen 能力差：None = 还没量。`(holds, detail)`。
_DLOPEN_GAP = None


def _probe_dlopen_gap():
    """现量"参考能 dlopen、本侧不能"：两侧各做一次**真实**的 loadlib。

    这是 `GATED_DIFF` 的**前置条件**，不是装饰：哪天本侧接上了 C 模块加载，这个
    探针会返回 holds=False，于是 attrib/main 立刻掉回 DIFF 判红——旧的免罪条
    不能自动续期。测试模块必须由 `fetch_tests.sh` 编出来（`libs/lib1.so`），
    缺了也返回 False：那样"参考侧跑不了 C 模块段"，本来就没法比对。
    """
    lib = os.path.join(TESTS, "libs", "lib1.so")
    if not os.path.exists(lib):
        return False, f"缺 {lib}（先跑 fetch_tests.sh 编测试用 C 模块）"
    code = ('local f = package.loadlib("libs/lib1.so", "*") '
            'io.write(f ~= nil and "LOADED" or "NO")')
    lua_path = os.path.join(TESTS, "?.lua") + ";;"
    rc1, out1, _ = run([REF_LUA, "-e", code], lua_path, stdin_pipe=True)
    rc2, out2, _ = run([OUR_LUA, "--lua55-compat", "-e", code], lua_path,
                       stdin_pipe=True)
    ref_ok, our_ok = out1.strip() == "LOADED", out2.strip() == "LOADED"
    return (ref_ok and not our_ok,
            f"参考 {'LOADED' if ref_ok else f'NO(rc={rc1})'}"
            f" / 本侧 {'LOADED' if our_ok else f'NO(rc={rc2})'}")


def dlopen_gap():
    global _DLOPEN_GAP
    if _DLOPEN_GAP is None:
        _DLOPEN_GAP = _probe_dlopen_gap()
    return _DLOPEN_GAP


def _gate_note(name, la, lb, holds, detail):
    """`GATED_DIFF` 的**纯判定**（负对照直接打它，不跑差分）。

    三个条件缺一不可：文件在名单里、能力差现量成立、**且第一处分叉恰好落在
    C 模块那一步**（参考侧那一行含登记过的标记）。第三条是防线：少了它，
    同一文件里任何更早的回归都会被 GATED 吞掉。
    """
    if name not in GATED_DIFF or not holds:
        return None
    reason, ref_marker, our_marker = GATED_DIFF[name]
    # 第一处不同：参考侧那一行必须带登记过的标记。
    first = ""
    for i in range(max(len(la), len(lb))):
        x = la[i] if i < len(la) else "<无>"
        y = lb[i] if i < len(lb) else "<无>"
        if x != y:
            if ref_marker not in x:
                return None  # 分叉在 C 模块之前 ⇒ 不归这条例外管
            first = f"  第一处分叉：L{i + 1} 参考| {x[:90]} / 本侧| {y[:90]}"
            break
    # 本侧必须是**在 C 模块那一步**断的：尾部几行里要带登记标记
    # （vmdriver 的 ERR 是最后一行；CLI 档是 `ERR` 之后还有一行 `RC`）。
    if not any(our_marker in ln for ln in lb[-3:]):
        return None
    return [f"  原因：{reason}",
            f"  依据（本次现量）：{detail}",
            first]


def gate_by_dlopen(name, la, lb):
    if name not in GATED_DIFF:
        return None
    holds, detail = dlopen_gap()
    return _gate_note(name, la, lb, holds, detail)

# 官方 `all.lua` 里有文件**本身不完整**：不是在文件里跑完，而是由总控脚本
# 放进协程里驱动。
#   * `big.lua` 末尾 `coroutine.yield'b'`，all.lua:180-182 用
#     `coroutine.wrap(loadfile('big.lua'))` 跑它，并断言两次 resume 依次得到
#     `'b'` / `'a'`。单跑它**参考侧也**以 "attempt to yield from outside a
#     coroutine" 结束——那是 harness 形状，不是被测行为。
# 这里照 all.lua 的形状包一层，**两侧跑同一份包装**（文件路径是唯一差异，
# 由 norm 掩掉）。包装输出 `YIELDS b a`；若哪天 yield 顺序变了，这一行先红。
COROUTINE = {
    "big": lambda p: (
        f"local f = assert(loadfile({p!r}))\n"
        # 照抄 all.lua:178-183 的形状：降门档（`_soft`）**连协程都不起**，
        # big.lua 自己在开头 `return 'a'`。这里也**什么都不打印**——参考侧输出
        # 为空才会被 m8diff 判成 VACUOUS/GATED；打一行"soft"会把"没跑"伪装成
        # 一次通过。
        "if _soft then f() else\n"
        "local co = coroutine.wrap(f)\n"
        "local a = co()\n"
        "local b = co()\n"
        "print('YIELDS', a, b)\n"
        "end\n"),
}


def classify(name, status, graph, passed):
    """把 VACUOUS 拆成 MODULE / GATED / UNCLASSIFIED。其余状态原样返回。"""
    if status != "VACUOUS":
        return status, ""
    covers = sorted(c for c in graph.get(name, ()) if c in passed)
    if covers:
        return "MODULE", f"  单跑无输出（模块文件），但被 **PASS** 的 {', '.join(covers)} 加载 ⇒ 已覆盖"
    if name in GATED:
        return "GATED", f"  没跑：{GATED[name]}"
    return "UNCLASSIFIED", "  单跑无输出、也没有任何 PASS 文件加载它，且不在例外表里"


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
        # 标签槽、本侧 16 字节 Value），两侧必然不同（git:AGENTS.md §7 的同类偏差）。
        # 它不在 all.lua 的常规清单里；OOM 行为由 memcap.py 的"加帽前后同结果"
        # 把关，不在这里假装逐字节可比。
        return name, "MEMLIMIT", [
            "  内存上限压力文件：进度/memory/size 是分配器口径，不可逐字节比",
            "  OOM 路径的判据是 memcap.py（加帽前后同结果），不是本网",
        ]
    conv, hits, err = convert(path, tmpdir)
    if conv is None:
        return name, "TRANSFAIL", [err]
    if name in CLI_TESTS:
        if not (os.path.exists(REF_LUA) and os.path.exists(OUR_LUA)):
            return name, "TRANSFAIL", [
                f"  端到端 CLI 测试需要两个真解释器：参考 {REF_LUA} / 本侧 {OUR_LUA}"]
        pre = os.path.join(tmpdir, "prelude.lua")
        with open(pre, "w", encoding="utf-8") as h:
            h.write(PRELUDE)
        # 本侧要用**兼容档**跑：参考侧根本没有"严格档"这个概念（Lua 5.5 的
        # `global` 是文件自己选的），而方言默认严格。不能只在最外层加
        # `--lua55-compat`——`main.lua` 会用 progname 起**子进程**，所以
        # progname 本身必须带着这个档位。做法：一个 exec 包装脚本，用
        # `exec -a` 保住 argv[0]（本侧 CLI 的 progname 取 argv[0]，子进程
        # 据此再起同一份包装）。
        ours = os.path.join(tmpdir, "luacpp-compat.sh")
        with open(ours, "w", encoding="utf-8") as h:
            h.write("#!/bin/bash\nexec -a \"$0\" "
                    + shlex.quote(os.path.abspath(OUR_LUA))
                    + " --lua55-compat \"$@\"\n")
        os.chmod(ours, 0o755)
        a = norm(cli_side(REF_LUA, path, pre,
                          os.path.join(TESTS, "?.lua") + ";;"),
                 path, bump=False)
        b = norm(cli_side(ours, conv, pre, lua_path_for(moddir)),
                 path, bump=True, conv=conv)
    else:
        wrap = COROUTINE.get(name)
        if wrap is not None:
            # 包装本身就是"这个文件在套件里怎么跑"的一部分：两侧各写一份，
            # 内容只差 loadfile 的目标（参考原件 / 本侧转换件）。**必须把它当主
            # 文件跑**——`-e` 的前置 chunk 只在后面跟了文件时才执行。
            rp = os.path.join(tmpdir, name + ".refwrap.lua")
            op = os.path.join(tmpdir, name + ".ourwrap.lua")
            for dst, src in ((rp, path), (op, conv)):
                with open(dst, "w", encoding="utf-8") as h:
                    h.write(wrap(src))
            a = norm(ref_side(rp), rp, bump=False)
            b = norm(our_side(op, moddir), op, bump=True)
        else:
            a = norm(ref_side(path), path, bump=False)
            b = norm(our_side(conv, moddir), path, bump=True, conv=conv)
    nedit = sum(len(v) for v in hits["rules"].values())
    nflag = sum(len(v) for v in hits["flags"].values())
    # **VACUOUS：参考侧压根没跑才算"这条对拍不可能失败"**（git:AGENTS.md §1.3）。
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
    gate_note = gate_by_dlopen(name, la, lb)
    if gate_note is not None:
        return name, "GATED", gate_note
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


def _negctl() -> int:
    """预言机自己的负对照。十格，全部必须按登记的色。

    A–E 是**账本分类**的：MODULE 这个类是新造的免罪通道——"单跑没输出但别人
    加载了它"说好听是覆盖，说难听就是"我把 VACUOUS 换个名字继续不算"。唯一让它
    诚实的东西是**那条边真的会被检查**：覆盖者不过、或不再加载它，这一格就得掉回
    UNCLASSIFIED 判红。所以逐条钉它。A–E 全部走 `classify` 这个纯函数，不重跑
    差分（整套要几分钟）。

    F–G 是**内存帽**的，必须跑子进程（两格合计 ~1s）：一条不封顶的帽比没有帽
    更糟，而 asan 档只剩 RSS 看门狗这一条。

    H–J 是**全门结构性例外**（`GATED_DIFF`）的，走纯函数 `_gate_note`：
    H 名单 + 能力差成立 ⇒ GATED；I 能力差**消失** ⇒ 必须回到 DIFF（旧的免罪条
    不能自动续期）；J 不在名单 ⇒ 必须回到 DIFF（名单之外的一切照红）。
    K 是能力差探针**在真实资产上**必须成立：没有它，H–J 全过也可能只是因为
    `_probe_dlopen_gap` 永远返回 False（那 attrib/main 会红，但没人知道为什么）。
    """
    global RSS_CAP_MB
    fails = []

    def expect(label, want, graph, passed, name="mod"):
        got, _ = classify(name, "VACUOUS", graph, passed)
        if got != want:
            fails.append(f"{label}: 期望 {want}，实际 {got}")
        print(f"  {'\u2713' if got == want else '\u2717'} {label} → {got}"
              f"（期望 {want}）")

    def expect_gate(label, name, holds, want_gated, la, lb):
        got = _gate_note(name, la, lb, holds, "probe")
        ok = (got is not None) == want_gated
        if not ok:
            fails.append(f"{label}: 期望 {'GATED' if want_gated else 'DIFF'}，"
                         f"实际 {'GATED' if got is not None else 'DIFF'}")
        print(f"  {'\u2713' if ok else '\u2717'} {label} → "
              f"{'GATED' if got is not None else 'DIFF'}")

    G = {"mod": {"coverer"}}
    # A 覆盖者在 PASS 列 ⇒ MODULE（绿：这条覆盖声明成立）
    expect("A 覆盖者 PASS", "MODULE", G, {"coverer"})
    # B 覆盖者**不过了** ⇒ 必须掉回 UNCLASSIFIED。这一格证明 MODULE 不是
    #    永久免罪：bitwise 哪天红了，bwcoercion 就得跟着变成一条待办。
    expect("B 覆盖者不在 PASS 列", "UNCLASSIFIED", G, {"someoneelse"})
    # C 覆盖边**消失**（不再加载它）⇒ 同样必须判红
    expect("C 覆盖边消失", "UNCLASSIFIED", {}, {"coverer"})
    # D 在 GATED 例外表里且没有覆盖边 ⇒ GATED（不判红，但也不是通过）
    expect("D 显式例外", "GATED", {}, set(), name="api")
    # E **真实语料**上派生出的边必须含那两条。缺了这一格，A-D 全过也可能
    #    是 coverage_graph 在真实目录上一个边都没扫到（正则写错的典型症状：
    #    静默返回空图 ⇒ 所有 MODULE 掉成 GATED/UNCLASSIFIED，而 A-D 照样绿）。
    real = coverage_graph(TESTS)
    for mod, need in (("bwcoercion", "bitwise"), ("tracegc", "cstack")):
        if need not in real.get(mod, set()):
            fails.append(f"E 真实语料里 {mod} 应被 {need} 加载，实际 {sorted(real.get(mod, set()))}")
        else:
            print(f"  \u2713 E 真实语料：{mod} ← {need}")
    if not real:
        fails.append("E coverage_graph 在真实目录上扫出空图 ⇒ 正则失效")

    # ---- H–K：全门结构性例外（dlopen）----
    # 分叉点用真实形状：`attrib` 的参考侧在成功加载 lib1.so 之后打
    # "testing external strings"，本侧在 272 行断言失败。
    H_REF = ["testing require", "testing external strings", "..."]
    H_OUR = ["testing require", "ERR\tPRG: CHUNK:272: assertion failed!"]
    expect_gate("H 名单 + 能力差 + 分叉在 C 模块处", "attrib", True, True,
                H_REF, H_OUR)
    expect_gate("I 能力差消失 ⇒ 回到 DIFF", "attrib", False, False,
                H_REF, H_OUR)
    expect_gate("J 不在名单 ⇒ 照红", "files", True, False, H_REF, H_OUR)
    # K **参考侧分叉提前了** ⇒ 即使本侧确实死在 272 也必须判红：否则同一文件里
    #   任何更早的回归（LUA_INIT chunk 名、警告拼接……）都会被 dlopen 吞掉。
    EARLY = ["testing require", "testing option '-E'", "testing external strings"]
    expect_gate("K 参考侧分叉在 C 模块之前 ⇒ 不许 GATED", "attrib", True, False,
                EARLY, ["testing require", "ERR\tPRG: CHUNK:272: assertion failed!"])
    # L **本侧不是死在 C 模块那一步**（比如 main 里警告前缀写错，死在 207）⇒
    #   参考侧的分叉行仍会命中 "testing warnings"，但本侧标记对不上，必须判红。
    expect_gate("L 本侧死因不是 C 模块 ⇒ 不许 GATED", "main", True, False,
                ["testing stand-alone interpreter", "testing warnings"],
                ["testing stand-alone interpreter",
                 "ERR\tPRG: CHUNK:207: assertion failed!"])
    holds, detail = _probe_dlopen_gap()
    print(f"  {'\u2713' if holds else '\u2717'} M 真实资产上的能力差：{detail}")
    if not holds:
        fails.append("M 参考能 dlopen、本侧不能——这个差没量出来 ⇒ "
                     "attrib/main 的例外没有依据（先跑 fetch_tests.sh 编 libs）")

    # ---- F/G：**内存帽自己也要有负对照**（这两格要跑子进程，是本函数唯一的例外）
    #
    # 一条不封顶的帽比没有帽更糟：它造出"跑飞的总会被拦住"的假信心，而实际的
    # 失效方式是机器被推到 OOM、内核挑一个**不相干**的程序下手（git:AGENTS.md §5 记过
    # 现场："dmesg 里看不到凶手"）。而 asan 档现在**只有**看门狗这一条帽，
    # 看门狗是轮询，写错一次（比如读错 /proc 字段、单位算错）就永远不响。
    saved, RSS_CAP_MB = RSS_CAP_MB, 256
    try:
        def _tmp(body):
            f = tempfile.NamedTemporaryFile("w", suffix=".lua", delete=False)
            f.write(body)
            f.close()
            return f.name

        runaway = _tmp('local t = {} local i = 0\n'
                       'while true do i = i + 1 t[i] = string.rep("x", 65536) end\n')
        rc, _, err = run([VMDRIVER, runaway], "", timeout=60)
        hit = "MEMOUT" in err
        print(f"  {'\u2713' if hit else '\u2717'} F 跑飞的进程必须被帽杀掉（RSS≤256MB）"
              + ("" if hit else f"：没拦住 rc={rc} {err[:70]}"))
        if not hit:
            fails.append("F 内存帽拦不住跑飞的进程 ⇒ 这条帽是装饰")
        os.unlink(runaway)

        # G 反向：帽不许误杀。缺这一格的话"把帽设成 1MB"也能让 F 变绿，
        # 而那是把整档判据变成"全部 MEMOUT"——一个必然红的假绿对面。
        calm = _tmp('local t = {}\nfor i = 0, 200 do t[i] = string.rep("y", 65536) end\n'
                    'print("ok" .. #t)\n')
        rc, out, err = run([VMDRIVER, calm], "", timeout=60)
        fp = "MEMOUT" in err or rc != 0
        print(f"  {'\u2717' if fp else '\u2713'} G 正常程序不许被误杀"
              + (f"：被杀了 rc={rc} {err[:70]}" if fp else ""))
        if fp:
            fails.append(f"G 内存帽误杀正常程序（rc={rc} {err[:60]}）⇒ 帽太紧或看门狗有 bug")
        os.unlink(calm)
    finally:
        RSS_CAP_MB = saved

    if fails:
        print("m8diff 负对照失败：")
        for x in fails:
            print("  " + x)
        return 1
    print("m8diff 负对照：12/12 判定正确")
    return 0


def main():
    global GATE, GATE_MODE, PRELUDE
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", help="逗号分隔的文件名（不带 .lua）")
    ap.add_argument("--keep", action="store_true", help="留下转换后的文件")
    ap.add_argument("--report", action="store_true")
    ap.add_argument("--require-all", action="store_true",
                    help="额外要求 34 个文件全部 PASS（M8 收尾那天用）")
    ap.add_argument("--gate", choices=sorted(GATES),
                    help="门档：reduced（默认，跳过官方自己标 _soft/_port 的长测试）"
                         "/ full（全跑）。输出行上一定带着它，别拿不带门档的 "
                         "N/34 当覆盖率")
    ap.add_argument("--negctl", action="store_true",
                    help="账本分类（MODULE/GATED）自己的负对照")
    a = ap.parse_args()
    if a.gate:
        os.environ["M8_GATE"] = GATE = a.gate
        GATE_MODE = GATES[GATE][1]
        PRELUDE = f"_soft, _port, _nomsg, T = {GATES[GATE][0]}, nil\n" \
                  "function Message(m) end\n"
    elif GATE != "reduced":
        print(f"注意：门档来自环境变量 M8_GATE={GATE}（不是默认的 reduced）")
    if a.negctl:
        return _negctl()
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
    by_path = {}
    for f in files:
        name, st, diffs = one(f, tmpdir, moddir)
        rows.append((name, st, diffs))
        by_path[name] = f
        if st == "PASS":
            npass += 1
            print(f"✓ {name}")
        elif a.report or st == "TRANSFAIL":
            print(f"✗ {name} [{st}]")
            for d in diffs:
                print(d)
    # **红了就复跑一次，把"抖"与"回归"分开**（2026-11-03 现场：`test.sh full`
    # 的降门档报过一次红，紧接着单独跑与整档重跑都是绿）。
    # **不是**"重跑一遍就信第二次"——那会把真回归藏起来。做法与 negctl 的复跑
    # 同一条：两次不一致就点名 `不可复现`、**仍然判红**，只是把"这是负载下的抖动
    # 还是真回归"变成打在输出上的事实，而不是让下一个人自己猜（git:AGENTS.md §5：
    # 假盲区的代价比假通过更坏，反过来也一样）。
    flaky = []
    for i, (name, st, diffs) in enumerate(rows):
        if st in ("PASS", "VACUOUS", "HARNESS", "MEMLIMIT", "GATED", "MODULE"):
            continue
        _, st2, _ = one(by_path[name], tmpdir, moddir)
        if st2 != st:
            flaky.append(name)
            rows[i] = (name, st, list(diffs) + [
                f"  复跑不一致：首跑 {st}，复跑 {st2} ⇒ **判定不可复现**。"
                f"先查当时的负载/内存帽/超时（TIMEOUT 与 RSS 看门狗在满载时最会抖），"
                f"不要据此改判据"])
    if flaky:
        print("· " + str(len(flaky)) + " 格判为红 ⇒ 已复跑核可复现性："
              + ", ".join(flaky))
    # ---- 账本分类：VACUOUS 拆成 MODULE / GATED / UNCLASSIFIED ----
    graph = coverage_graph(TESTS)
    passed = {name for name, st, _ in rows if st == "PASS"}
    rows2, unclassified = [], []
    for name, st, diffs in rows:
        st2, note = classify(name, st, graph, passed)
        if note:
            diffs = list(diffs) + [note]
        if st2 == "UNCLASSIFIED":
            unclassified.append(name)
        rows2.append((name, st2, diffs))
    rows = rows2
    nmod = sum(1 for _, st, _ in rows if st == "MODULE")
    ngate = sum(1 for _, st, _ in rows if st == "GATED")
    print(f"\n== m8diff: {npass}/{len(files)} 个文件逐字节对拍通过 "
          f"[{GATE_MODE}] ==")
    # 帽的口径**必须打在输出上**：asan 档没有 RLIMIT_AS，只有看门狗；读者看到
    # "25/34" 时得知道它是被哪条帽护着跑的。帽悄悄失效 = 判据悄悄变弱。
    caps = "，".join(f"{os.path.basename(e)}="
                     f"{'RLIMIT_AS+RSS' if ok else '仅RSS看门狗'}"
                     for e, ok in sorted(_AS_OK.items()))
    print(f"   内存帽：RSS≤{RSS_CAP_MB}MB（看门狗，采样 {POLL_S * 1000:.0f}ms）"
          f"；{caps or '（未探测）'}")
    print(f"   另有 {nmod} 个模块文件由 PASS 文件加载（MODULE，已覆盖）、"
          f"{ngate} 个卡在显式例外后面（GATED）")
    # 结构性例外的**依据**也必须打在输出上：`attrib`/`main` 记 GATED 的理由是
    # "参考能 dlopen、本侧不能"。这条差要每次现量——不然读者只能看到两个 GATED，
    # 不知道它们是"量过的能力差"还是"上次那两个人还红着"。
    if any(name in GATED_DIFF for name, st, _ in rows if st == "GATED"):
        _, detail = dlopen_gap()
        print(f"   dlopen 对照（attrib/main 的例外依据）：{detail}")
    if flaky:
        # 抖与回归**都判红**，但措辞不同：前者要查负载，后者要查代码。
        # 把两者混成一句"需要处理"，下一个人只会重跑一遍然后忽略这条网。
        print("   ✗ 判定不可复现：" + ", ".join(flaky) +
              "（首跑与复跑结论不同；先查负载/帽/超时，别改判据）")
    if unclassified:
        print("   ✗ UNCLASSIFIED：" + ", ".join(sorted(unclassified)))
        print("     单跑没输出、没有 PASS 文件加载它、也不在 GATED 例外表里。"
              "要么补一条覆盖边、要么写进 GATED 并说明卡在什么后面。")
        return 1
    if not a.report:
        by = {}
        for name, st, _ in rows:
            by.setdefault(st, []).append(name)
        for st in sorted(by, key=lambda s: -len(by[s])):
            print(f"  {st:<10} {len(by[st]):>2}  {' '.join(sorted(by[st]))}")
    # **退出码的语义（这一条改过，理由值得留在代码里）**
    #
    # 原来是 `0 if npass == len(files) else 1` —— "34 个全过才算绿"。在只有
    # VACUOUS 的年代它恰好一直为 1，于是**没有任何地方敢把 m8diff 进闸**
    # （test.sh 里搜不到它）。而"永远红的判据"与"没有判据"在输出上一模一样，
    # 更糟的是它教会人忽略红。M8 的验收面恰恰是"别再回归"，所以判据应该是
    # **回归 + 账本完整性**，不是"里程碑做完了没有"：
    #   红：DIFF（两侧不一致）/ TRANSFAIL（转换器炸）/ UNCLASSIFIED（账本有洞）
    #   绿：PASS / MODULE / GATED / HARNESS / MEMLIMIT
    # GATED 从"未完成的耻辱"变成"登记过的例外"，每解决一个只是把一格挪进 PASS，
    # 闸门本身不用改。要"全做完才算绿"用 --require-all（M8 收尾那天再打开）。
    bad = [n for n, st, _ in rows
           if st in ("DIFF", "TRANSFAIL", "UNCLASSIFIED")]
    if bad:
        print("   ✗ 需要处理：" + ", ".join(sorted(bad)))
        return 1
    if a.require_all and npass != len(files):
        print(f"   ✗ --require-all：还有 {len(files) - npass} 个文件不是 PASS")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
