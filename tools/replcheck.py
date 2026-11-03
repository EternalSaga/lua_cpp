#!/usr/bin/env python3
"""replcheck — 交互档（`luacpp -i`，管道喂输入）的判据。

**为什么单独一个工具而不是几条 grep**：REPL 的行为是"一串输入 → 一串输出"，
而且要**逐行精确**比对（多打一行提示符、少打一个结果、tab 变空格都是回归）。
几个 grep 只能证明"某个子串出现过"，证明不了"别的一个字都没多"——而 REPL 最
典型的坏法就是多打了东西（提示符漏进管道、横幅打两遍）。

**为什么从管道喂**：非 tty 时一个提示符都不许打，于是"输入 → 输出"是一次纯函数
调用，可以精确断言。tty 分支（提示符、`_PROMPT`）**不在本工具射程内**，这是
明说的缺口：它需要一个 pty，而 pty 的时序会让判据变成"有时候过"。

判据的形状：每个用例给出 stdin 与**期望的完整 stdout 行列表**（横幅已剥掉），
外加 stderr 必须包含的子串。任何一项不符即红。
"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
LUACPP = os.path.join(BUILD, "luacpp")

BANNER = ("Luacpp ", "Copyright ")


def run(argv, stdin_text):
    r = subprocess.run([LUACPP, *argv], input=stdin_text, capture_output=True,
                       text=True, timeout=60)
    return r


def strip_banner(stdout):
    """剥掉开头的横幅，返回 (剩余行列表, 横幅出现次数)。

    **横幅要数次数**：它重复打两遍（比如 tty 分支与 `-i` 各打一次）是这次改动
    最容易犯的错，而剥掉就看不见了。
    """
    lines = stdout.splitlines()
    n = 0
    while lines and lines[0].startswith(BANNER):
        lines.pop(0)
        n += 1
    return lines, n


# (名字, argv, stdin, 期望 stdout 行, stderr 必须含的子串, 备注)
CASES = [
    ("表达式", ["-i"], "1+1\n", ["2"], None,
     "提示符下敲 `1+1` 想看的就是 2；少了 addreturn 那一步它是语法错误"),
    ("表达式糖", ["-i"], "=2*3\n", ["6"], None, "参考 pushline 的 `=` 前缀"),
    ("全局跨行", ["-i"], "x = 1\nprint(x)\nx = x + 1\nx\n", ["1", "2"], None,
     "REPL 里全局要跨行活着（local 不会，与参考同规）"),
    ("多行函数", ["-i"], "function f(a)\n  return a * 2\nend\nf(21)\n", ["42"], None,
     "靠'语法错误以 <eof> 结尾'判续行"),
    ("多行表", ["-i"], "t = {\n 1, 2,\n}\n#t\n", ["2"], None, "同上的另一形状"),
    ("多返回值", ["-i"], "return 1,2,3\n", ["1\t2\t3"], None,
     "tab 分隔（参考 l_print）"),
    ("__tostring", ["-i"], 'setmetatable({}, {__tostring = function() return "X" end})\n',
     ["X"], None, "走 lauxlib 的 luaL_tolstring，不是裸类型名"),
    ("全局 tostring 劫持不了", ["-i"], 'tostring = function() return "HACK" end\n1+1\n',
     ["2"], None,
     "REPL 的打印不走全局 tostring（参考用 luaL_tolstring）"),
    ("全局 print 劫持不了", ["-i"], 'print = function() end\n1+1\n', ["2"], None,
     "同上，REPL 的打印不走全局 print"),
    ("出错之后还能用", ["-i"], "nosuch()\n1+1\n", ["2"], "nosuch",
     "一条错误不该结束整个 REPL"),
    ("续行到 EOF 报语法错", ["-i"], "if x then\n", [], "<eof>",
     "EOF 时把最后那条语法错误打出来"),
    ("空行不产生输出", ["-i"], "\n\n1+1\n", ["2"], None, "空行什么都不该打"),
]

def verdict(cases):
    """语料为空 ⇒ 判红。**抽成函数是为了让负对照打的是真判据**，而不是在
    测试里抄一句 `len([]) == 0`（抄的那份永远绿）。"""
    return 1 if not cases else 0


def check_case(case, extra_argv=(), stdin_override=None):
    name, argv, stdin_text, want_out, want_err, _why = case
    r = run([*argv, *extra_argv], stdin_override if stdin_override is not None
            else stdin_text)
    bad = []
    if r.returncode != 0:
        bad.append(f"退出码 {r.returncode}（REPL 正常退出应是 0）")
    lines, nbanner = strip_banner(r.stdout)
    if nbanner != 2:
        bad.append(f"横幅出现 {nbanner} 行（应是 2 行：版本 + 版权）")
    if lines != want_out:
        bad.append(f"stdout 行不符：要 {want_out!r}，实 {lines!r}")
    if want_err is not None and want_err not in r.stderr:
        bad.append(f"stderr 缺 {want_err!r}：实 {r.stderr.strip()[:200]!r}")
    # **非 tty 不许有提示符**：管道里的提示符会把输出污染成无法比对的东西。
    if "> " in r.stdout or ">> " in r.stdout:
        bad.append("非 tty 却打了提示符")
    return bad, r


def negctl():
    """本工具自己的负对照：证明这几条判据**会响**。

    只验"工具能跑"是不够的——一个把期望值写错、或比对根本没执行的校验器，
    在真实语料上照样全绿。四格：
      N1 正确的用例必须全过（否则下面几格的"红"没有意义）；
      N2 期望值改一个字 ⇒ 必须红（证明比对真的在比）；
      N3 输入改成会产生**多一行**输出的形状 ⇒ 必须红（证明"多打"也抓得到，
         而不只是"少打"）；
      N4 空用例表 ⇒ 必须红（一条什么都没查的校验器不能报绿）。
    """
    fails = []

    def expect(tag, ok):
        print(f"  {'✓' if ok else '✗'} {tag}")
        if not ok:
            fails.append(tag)

    # N1 基线
    bad, _ = check_case(CASES[0])
    expect("N1 正确用例通过", not bad)
    # N2 期望值错一个字
    name, argv, stdin_text, want_out, want_err, why = CASES[0]
    mutated = (name, argv, stdin_text, ["3"], want_err, why)
    bad2, _ = check_case(mutated)
    expect("N2 期望值不符会红", bool(bad2))
    # N3 多打一行（把 x 也打出来）
    c3 = ("多行", [], "x = 1\nx\n", ["1"], None, "")
    bad3, _ = check_case(c3)
    expect("N3 多打一行会红", bool(bad3))
    # N4 空语料（打的是 main 用的同一个函数）
    expect("N4 空用例表判红", verdict([]) == 1)

    if fails:
        print("replcheck 负对照失败：" + ", ".join(fails))
        return 1
    print(f"replcheck 负对照：4/4 判定正确")
    return 0


def main():
    if "--negctl" in sys.argv:
        return negctl()
    if not os.path.exists(LUACPP):
        print(f"replcheck: 找不到 {LUACPP}")
        return 1
    fails = 0
    for case in CASES:
        bad, r = check_case(case)
        if bad:
            fails += 1
            print(f"  ✗ {case[0]}")
            for b in bad:
                print(f"      {b}")
        else:
            print(f"  ✓ {case[0]}")

    # `-i` + 脚本：脚本先跑，再进 REPL（参考 lua.c:763 的次序）。
    with tempfile.TemporaryDirectory() as td:
        p = os.path.join(td, "s.lua")
        open(p, "w", encoding="utf-8").write('print("script-first")\n')
        r = run(["-i", p], "1+1\n")
        lines, nb = strip_banner(r.stdout)
        # 脚本自己 print 一行，然后 REPL 打 2。横幅仍只该出现一次（2 行）。
        if r.returncode != 0 or lines != ["script-first", "2"] or nb != 2:
            fails += 1
            print(f"  ✗ -i 先跑脚本再进 REPL：rc={r.returncode} "
                  f"lines={lines!r} banner={nb}")
        else:
            print("  ✓ -i 先跑脚本再进 REPL")

    # **空语料判红**：这条与 fficontract 的"0 个调用点"同族。
    if verdict(CASES):
        print("  ✗ 用例表为空 ⇒ 什么都没查")
        fails += 1
    if fails:
        print(f"replcheck: {fails} 个用例失败")
        return 1
    print(f"replcheck: {len(CASES) + 1} 个用例全过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
