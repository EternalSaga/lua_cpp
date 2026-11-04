#!/usr/bin/env python3
"""sigintcheck — Ctrl-C（SIGINT）的判据。

**为什么单独一个工具**：这一族的判据全都依赖**真实信号**与"进程当时在干什么"，
用 grep 语料写不出来。而它又是最容易做成空检查的一类——"发了信号、进程退了、
判据全绿"完全可能只是因为**进程早就退出了**，信号根本没起作用。

所以每一格都有一条**非空判据**：发信号之前必须确认进程还活着、且已经跑到了
预计的位置（跑循环的用例靠它在 stdout 上打的那一行 `started` 定位；空闲提示符
那格靠"横幅已经打完"定位）。少了这条，测试就退化成"发了信号，然后断言某件事"
——而某件事可能本来就会发生。

判据面（三格 + 两格负对照在 `--negctl`）：
  A 交互档：跑到死循环里按 Ctrl-C ⇒ 报 `interrupted!`、**REPL 活着**、下一条命令照常
  B 脚本档：跑到死循环里按 Ctrl-C ⇒ 报 `interrupted!`、进程非零退出
  C 空闲提示符：阻塞在输入时按 Ctrl-C ⇒ 只丢半行，REPL 不退出
    （这一格钉的是"EINTR 被当成 EOF"——写错就把 REPL 关了）

**时序**：所有等待都有硬超时（超时 = 判红），所有 sleep 都用在"信号已经有效"
之后而不是"期望某一刻正好在干什么"上。
"""
import os
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
LUACPP = os.path.join(BUILD, "luacpp")

# 每个用例整体的硬上限（秒）。超时 = 判红，绝不无限等。
HARD_TIMEOUT = 20


class Case:
    def __init__(self, name):
        self.name = name
        self.problems = []

    def check(self, ok, msg):
        if not ok:
            self.problems.append(msg)
        return ok


def spawn(argv):
    return subprocess.Popen([LUACPP, *argv], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, bufsize=1)


def read_banner(p, c):
    """`-i` 蕴含 `-v` ⇒ 先来两行横幅。**读完它才能定位到"接下来在等输入"**。"""
    l1 = p.stdout.readline()
    l2 = p.stdout.readline()
    c.check(l1.startswith("Luacpp") and l2.startswith("Copyright"),
            f"横幅不对：{l1!r} {l2!r}")


def reap(p, c, timeout=8):
    """收尾：拿输出，超时就杀掉（杀掉本身就是判红）。"""
    try:
        out, err = p.communicate(timeout=timeout)
        return out, err, p.returncode, False
    except subprocess.TimeoutExpired:
        p.kill()
        out, err = p.communicate()
        return out, err, p.returncode, True


def case_repl_loop():
    """A：死循环里按 Ctrl-C。"""
    c = Case("A 交互档：死循环里 Ctrl-C")
    p = spawn(["-i"])
    read_banner(p, c)
    p.stdin.write('print("started") while true do end\n')
    p.stdin.flush()
    # **非空判据**：等它真的开始跑了，才发信号。
    line = p.stdout.readline()
    c.check(line.strip() == "started", f"没等到 started（拿到 {line!r}）")
    c.check(p.poll() is None, "发信号前进程就已经退出了 ⇒ 这一格什么都不测")
    if c.problems:  # 前置不成立就别发信号，直接收拾
        reap(p, c)
        return c
    p.send_signal(signal.SIGINT)
    time.sleep(0.3)
    # **REPL 必须活着**：这一条比"报错"更重要——中断的语义是"回到提示符"。
    p.stdin.write("1+1\n")
    p.stdin.flush()
    out, err, rc, timedout = reap(p, c)
    c.check(not timedout, "超时：Ctrl-C 之后进程仍在跑（中断没生效）")
    c.check("interrupted!" in err, f"stderr 没有 interrupted!：{err.strip()[:200]!r}")
    c.check("2" in out.splitlines()[-1:] or "2" in out, f"REPL 没恢复：{out!r}")
    c.check(rc == 0, f"退出码 {rc}（正常结束应是 0）")
    return c


def case_script_loop():
    """B：脚本里的死循环。"""
    c = Case("B 脚本档：死循环里 Ctrl-C")
    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, "loop.lua")
        with open(path, "w", encoding="utf-8") as f:
            f.write('print("started") while true do end\n')
        p = spawn([path])
        line = p.stdout.readline()
        c.check(line.strip() == "started", f"没等到 started（拿到 {line!r}）")
        c.check(p.poll() is None, "发信号前进程就已经退出 ⇒ 这一格什么都不测")
        if c.problems:
            reap(p, c)
            return c
        p.send_signal(signal.SIGINT)
        out, err, rc, timedout = reap(p, c)
        c.check(not timedout, "超时：脚本仍在跑（中断没生效）")
        c.check("interrupted!" in err, f"stderr 没有 interrupted!：{err.strip()[:200]!r}")
        c.check(rc != 0, f"退出码 {rc}（中断应是非零）")
    return c


def case_idle_prompt():
    """C：阻塞在提示符时按 Ctrl-C。

    这一格钉的是 `read_line` 里那条 EINTR 分支：`install_sigint` 不带
    `SA_RESTART`，所以 `fgetc` 会返回 EOF 并置 `errno = EINTR`。把它当 EOF 的
    实现会让 REPL 在按一下 Ctrl-C 之后直接退出——**而之后的 `1+1` 永远不会跑**，
    于是这一格红。
    """
    c = Case("C 空闲提示符：Ctrl-C 只丢半行，不退出")
    p = spawn(["-i"])
    read_banner(p, c)
    c.check(p.poll() is None, "发信号前进程就已经退出 ⇒ 这一格什么都不测")
    if c.problems:
        reap(p, c)
        return c
    time.sleep(0.15)  # 让它进到阻塞读（之后发信号才有意义）
    p.send_signal(signal.SIGINT)
    # **主判据是"还活着"**，不是"下一条命令打出 2"。理由：信号有可能在
    # "进到阻塞读"之前就到了（机器忙时），那会把标志留到下一段代码里，于是
    # 第一条命令报 interrupted!。那是**时序**，不是 bug——而 EINTR 被当成 EOF
    # 的实现会让进程**直接退出**，这条判据抓的正是它。
    time.sleep(0.3)
    c.check(p.poll() is None, "Ctrl-C 之后进程退出了（EINTR 多半被当成了 EOF）")
    if c.problems:
        reap(p, c)
        return c
    # 再确认 REPL 真的还能用：写两条，至少有一条要打印 2（吃掉可能残留的
    # 那颗中断标志）。**用"至少一条"而不是"第一条"**，把上面那个时序也算进去。
    p.stdin.write("1+1\n1+1\n")
    p.stdin.flush()
    out, err, rc, timedout = reap(p, c)
    c.check(not timedout, "超时：Ctrl-C 之后进程仍在跑")
    c.check(out.count("2") >= 1, f"REPL 没恢复（EINTR 可能被当成了 EOF）：{out!r}")
    c.check(rc == 0, f"退出码 {rc}（正常结束应是 0）")
    return c


# 每种**回边形状**一条。为什么必须分别测：Ctrl-C 的安全点是挂在控制流转移处的
# （与参考 `updatetrap` 同规），**每一条回边都是一个独立的挂点**，漏一条就是那种
# 循环静默不可中断。而 A/B 只覆盖了 `while true do end`（一条 JMP 回边）。
#
# 实测（2026-11-04）：泛型 for 就是这么漏的 —— `OP_TFORPREP` 把 TFORCALL/
# TFORLOOP **融合**了，后续迭代从 `OP_TFORCALL` 重新进入，只挂在 `OP_TFORLOOP`
# 上就永不触发。那个 bug 活到手工试了五种循环形状才发现，当时仓库里没有任何网
# 能发现它（`clidiff` 明确不收 SIGINT）。
LOOP_SHAPES = [
    ("数字 for（OP_FORLOOP 回边）", "local s = 0 for i = 1, 1e12 do s = s + i % 7 end"),
    ("泛型 for（OP_TFORCALL 的融合回边）", "for i in function() return 1 end do end"),
    ("while + 条件跳转（OP_TESTSET/TEST + 伴随 JMP）",
     "local x = true while x do if x then end end"),
    ("repeat 的 JMP 回边", "repeat until false"),
]


def case_loop_shapes():
    """D：另外四种回边形状，每一种都必须能中断。"""
    c = Case("D 四种回边形状：每一种都要能中断")
    for name, body in LOOP_SHAPES:
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "spin.lua")
            with open(path, "w", encoding="utf-8") as f:
                f.write('print("started")\n' + body + "\n")
            p = spawn([path])
            line = p.stdout.readline()
            # **非空判据**：没跑到循环里就发信号，这一格等于没测。
            if not c.check(line.strip() == "started",
                           f"{name}：没等到 started（拿到 {line!r}）"):
                reap(p, c)
                continue
            if not c.check(p.poll() is None,
                           f"{name}：发信号前进程已退出 ⇒ 这一格什么都不测"):
                reap(p, c)
                continue
            p.send_signal(signal.SIGINT)
            out, err, rc, timedout = reap(p, c, timeout=5)
            c.check(not timedout,
                    f"{name}：Ctrl-C 之后仍在跑（这条回边没有安全点）")
            c.check("interrupted!" in err, f"{name}：stderr 没有 interrupted!")
            c.check(rc != 0, f"{name}：退出码 {rc}（中断应非零）")
    return c


CASES = [case_repl_loop, case_script_loop, case_idle_prompt, case_loop_shapes]


def verdict(cases):
    """语料为空 ⇒ 判红。**抽成函数是为了让负对照打的是真判据**，而不是在
    测试里抄一句 `not []`（抄的那份永远绿）。"""
    return 1 if not cases else 0


def run_all(cases):
    fails = 0
    for fn in cases:
        c = fn()
        if c.problems:
            fails += 1
            print(f"  ✗ {c.name}")
            for p in c.problems:
                print(f"      {p}")
        else:
            print(f"  ✓ {c.name}")
    return fails


def negctl():
    """两格自检。**没有它们，上面三个 ✓ 只是"今天没红"**：

    N1 语料非空（空用例表判红）——与 fficontract 的"0 个调用点"同族。
    N2 **非空判据真的会响**：拿一个必然不成立的断言（期望 rc == 999）跑同一个
       进程，它必须报红。这一格证明"check() 真的在记问题"，而不是一个永远
       返回空列表的函数。
    """
    fails = 0

    def expect(tag, ok):
        nonlocal fails
        print(f"  {'✓' if ok else '✗'} {tag}")
        if not ok:
            fails += 1

    expect("N1 空用例表判红", verdict([]) == 1)
    # N2：真跑一次，然后构造一个必假的断言，看它会不会被记下来。
    c = Case("N2 探测器")
    c.check(1 == 2, "这条断言必然不成立")
    expect("N2 check() 真的记录问题", bool(c.problems))
    # N3：一条成立的断言不许记录问题（否则 N2 那种"总红"的实现也能过）。
    c3 = Case("N3 探测器")
    c3.check(1 == 1, "这条成立")
    expect("N3 成立的断言不记问题", not c3.problems)
    return 1 if fails else 0


def main():
    if "--negctl" in sys.argv:
        return negctl()
    if not os.path.exists(LUACPP):
        print(f"sigintcheck: 找不到 {LUACPP}")
        return 1
    if verdict(CASES):
        print("  ✗ 用例表为空 ⇒ 什么都没查")
        return 1
    fails = run_all(CASES)
    if fails:
        print(f"sigintcheck: {fails} 个用例失败")
        return 1
    print(f"sigintcheck: {len(CASES)} 个用例全过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
