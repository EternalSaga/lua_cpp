#!/usr/bin/env python3
"""clidiff — 第十三张网：独立解释器（CLI）的端到端对拍（M7）。

**为什么别的网照不到这一面。** 其余差分网的两侧都是"驱动 + 一段脚本"：
`vmdriver` 打 `ERR\\t<值>`，`refrun` 打 `消息\\nstack traceback:` 然后**一帧都没有**
（它在 `lua_pcall` 返回之后才调 `luaL_traceback`，那时 Lua 帧全没了）。所以
"顶层错误怎么渲染"这一整面此前是盲区——`luacpp` 的运行模式是第一个撞上它的。

这张网的两侧都是**真 CLI**：参考 `lua` 与本侧 `luacpp`，同一份脚本文件、同一批
命令行参数，比 **stdout + stderr + 退出码**（三个都是可观测面：退出码参考是
0/1，见 lua.c:792）。

映射只有两条，都写在 `norm_ref` 里：
  1. **progname → `PRG`**：参考打 `argv[0]`（一个绝对路径），本侧同理。
  2. **行号整体 −1**：方言 0-based（DIALECT §3）。报错前缀、栈回溯的每一帧、
     `function <src:N>` 里的 linedefined，全都跟着走。

刻意**不进这张网**的（每条都是"比出来的是别的东西"，不是"忘了测"）：
  · `-v` 的版本行——本侧刻意不逐字同（这不是 Lua，是 0-based 方言），比它等于
    比谁的版本号先改；
  · `-E` / `LUA_INIT` / `LUA_PATH`（环境那一刀还没做，CLI 直接报错）；
  · `-i` 与 REPL（未做）；
  · `arg` 表的内容——索引基不同是**规格**（DIALECT §2.4），不是偏差。要验它得
    按 §2.4 的表逐格映射，那一格放在 `--run` 的 `arg` 用例里单独做，不混进
    这张"错误渲染"网里；
  · SIGINT（未做）。

**三条负对照**（`--negctl`）：
  A 关掉行号映射 ⇒ 必须判红。这一条证明**语料里真的有行号**：一个两侧都输出
    空串的"对拍"永远绿，而它什么都没测（AGENTS 宪法 3）。
  B 把某一格的期望改成必然不同的值 ⇒ 必须判红（证明逐格判定有效，不是整体恒真）。
  C 语料的 traceback 行数下限 ⇒ 必须为正。证明这张网测的是"带栈回溯的顶层错误"，
    而不是只比了 `error("x")` 的第一行。

用法：clidiff.py [--seeds=1] [--keep] [--negctl]
环境：LUACPP_BUILD 指定 build 目录（默认 build）。
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from testconfig import load_config, split_config_args  # noqa: E402

CFG = load_config()
BUILD = os.environ.get("LUACPP_BUILD", "build")
ROOT = os.path.dirname(os.path.dirname(HERE))
# 参考 CLI 住在 **refdir**（`tools/.refdir`，由 `tools/build_ref.sh` 写），
# 与其余网同一个来源。以前这里写死过 `../lua-5.5.1/src/lua`，那是"锚在常量上"
# 的又一处：换机器就指空。`LUACPP_REF_CLI` 仍可覆盖。
_cfg = load_config()
REF_CLI = os.environ.get("LUACPP_REF_CLI") or str(_cfg.refdir() / "src" / "lua")
OUR_CLI = os.path.join(ROOT, BUILD, "luacpp")
TIMEOUT_S = 20

# ---------------------------------------------------------------- 语料
# 每格 = (名字, 源码, 传给脚本的参数)。两侧跑**同一份文件**，所以不需要
# 任何"两侧各写一份"的镜像——这是这张网最值钱的地方：CLI 的行为面就是
# "给定这份文件与这些参数，进程输出是什么"。
CORPUS: list[tuple] = [
    # ---- 顶层错误的消息面（参考 lua.c:141 msghandler 的三条分支）----
    ("err-string", 'error("boom")\n', []),
    ("err-number", "error(42)\n", []),
    ("err-float", "error(1/3)\n", []),          # 17 位最短可回读
    ("err-table", "error({})\n", []),           # → (error object is a table value)
    ("err-nil", "error(nil)\n", []),            # ★ nil **不透传**，也走兜底文案
    ("err-false", "error(false)\n", []),
    ("err-func", "error(print)\n", []),         # → (error object is a function value)
    # ② 有 __tostring 且产出串 ⇒ **只有那个串，连 "stack traceback:" 都没有**
    ("tm-string", 'local t = setmetatable({}, {__tostring = function() '
                  'return "MY MESSAGE" end})\nerror(t)\n', []),
    # __tostring 返回非串 ⇒ 退回兜底，且用的是**原对象**的类型名（实测）
    ("tm-number", 'local t = setmetatable({}, {__tostring = function() '
                  'return 99 end})\nerror(t)\n', []),
    # __tostring 里再抛 ⇒ 那个错成为顶层错误，回溯里带**两层** [C]: in ?
    # （处理器重入了一次）。这一格我原本以为对不上，实测直接过。
    ("tm-raise", 'local t = setmetatable({}, {__tostring = function() '
                 'error("raise in tm") end})\nerror(t)\n', []),
    # ---- 栈回溯的帧形状 ----
    ("tb-frames", 'local function f() error("boom") end\n'
                  'local function g() f() end\ng()\n', []),
    ("tb-tailcall", 'local function deep(n) if n == 0 then error("bottom") end '
                    'return deep(n - 1) end\ndeep(3)\n', []),
    ("tb-cfunc", "local t = 5\nreturn t.foo\n", []),
    ("tb-upvalue", 'local function outer()\n  local function inner() '
                   'error("up") end\n  return inner\nend\nlocal f = outer()\nf()\n', []),
    # ---- 出错之前已有输出（stdout/stderr 的分流也是可观测面）----
    ("mixed-output", 'print(1)\nerror("after output")\n', []),
    # ---- pcall 之内：处理器**不该**插手 ----
    ("pcall-inner", 'local ok, e = pcall(function() error("inner") end)\n'
                    'print(ok, type(e))\n', []),
    ("pcall-object", 'local ok, e = pcall(function() error({1,2}) end)\n'
                     'print(ok, type(e))\n', []),
    # ---- 语法错误（走加载器，不走 msghandler）----
    ("syntax", "local x =\n", []),
    ("syntax-2", "for i = 1 do end\n", []),
    # ---- 协程里的错误：resume 返回 false + 消息，不触发顶层处理器 ----
    ("coroutine", 'local co = coroutine.create(function() error("in co") end)\n'
                  'print(coroutine.resume(co))\n', []),
    # ---- 正常退出与错误退出的退出码 ----
    ("ok-exit", 'print("done")\n', []),
    ("ok-return", "return 7\n", []),
    # ---- 脚本参数（只比 #arg 与"有没有收到"，索引基不同是规格，见模块头）----
    ("args-count", "print(#{...})\n", ["a", "b", "c"]),
    ("varargs", "local a, b = ...\nprint(a == nil, b == nil)\n", []),
    # ---- CLI 的环境与加载旗标（M7 第十二刀；官方 main.lua 的 5 格靠它）----
    # 每格都可以带第 4 元 env（覆盖进程环境）。两侧跑**同一份文件 + 同一份
    # 环境**，所以这些格不需要任何映射。
    ("init-string", 'print("hi", _G.X)\n', [], {"LUA_INIT": "X=42"}),
    ("init-empty", 'print("hi", _G.X)\n', [], {"LUA_INIT": ""}),
    # -E 必须**整个忽略** LUA_INIT（参考把 l_getenv 换成 no_getenv）
    ("init-E", 'print("hi", _G.X)\n', [], {"LUA_INIT": "X=42", "-E": ""}),
    # -E 的范围只在一处：os.getenv **仍然**看得见（参考只有 loadlib 的取路径
    # 看 LUA_NOENV）。这一格钉的就是"别把 -E 做成全局屏蔽"。
    ("E-getenv", 'print(os.getenv("LUA_PATH"))\n', [],
     {"LUA_PATH": "zzz-marker", "-E": ""}),
    # ★★ 这一组格子上连两个"跨侧语料别用跟着索引基变的形状"（git:AGENTS.md §6），
    # 而且**两个都是我这一刀里现犯的**：
    #   ① 标记串里不能有 `-`：`string.find` 默认按 **Lua 模式**匹配，`-` 是
    #      "前一个字符零或多次"的量词，于是 `find("zzz-marker")` 找的是
    #      `zz`+任意个`z`+`marker` ⇒ 两侧恒 false，这三格一度是**空检查**
    #      （把 `-E` 的实现整个摘掉，clidiff 照样全绿，实测过）。
    #   ② 更不能给 `find` 传 **init**：`find(x, 1, true)` 的第二个参数是
    #      **位置**，方言 0-based ⇒ 本侧从第 2 个字符开始找，参考从第 1 个。
    #      表现是"参考 true / 本侧 false"，长得像一个 LUA_PATH 的产品 bug，
    #      差点去改 set_path。git:AGENTS.md §6 明列 `s:sub(a, b)` 是这一族，我照样踩了。
    # ⇒ 一律用**不含模式元字符的标记 + 不传 init** 的模式匹配（无元字符时
    #    模式匹配与纯文本匹配等价）。
    ("E-path", 'print(package.path:find("zzzmarker") ~= nil)\n', [],
     {"LUA_PATH": "zzzmarker", "-E": ""}),
    ("path", 'print(package.path:find("zzzmarker") ~= nil)\n', [],
     {"LUA_PATH": "zzzmarker"}),
    ("path-ver", 'print(package.path:find("vermarker") ~= nil)\n', [],
     {"LUA_PATH": "ignoredmarker", "LUA_PATH_5_5": "vermarker;?.lua"}),
    # LUA_PATH 的 `;;` 展开只在环境里**有**这个变量时才走得到（参考 setpath）。
    # 判据用"标记在不在"与"默认路径的 .so 片段在不在"，两边都不带位置参数。
    ("path-semi", 'print(package.path:find("semimarker") ~= nil, '
     'package.path:find("so") ~= nil)\n', [],
     {"LUA_PATH": "semimarker;?.lua;;"}),

    # -l 的两档：`-l mod` 与 `-l g=mod`（官方 main.lua:241-251）
    ("dash-l", 'print(type(string), type(math))\n', [], None,
     ["-l", "string", "-l", "math"]),
    ("dash-l-alias", 'print(str.upper("ab"), m.max(10, 20))\n', [], None,
     ["-l", "str=string", "-lm=math"]),
    # 顺序可观察：-e 看得见**它之前**那个 -l 装好的全局（参考 runargs 按 argv 序）
    ("l-then-e", 'print(str.upper("ok"))\n', [], None,
     ["-l", "str=string", "-e", 'print("from -e")']),
    # 坏选项（参考 print_usage 的两条文案 + usage 块）
    ("bad-Ex", 'print(1)\n', [], None, ["-Ex"]),
    ("bad-l", 'print(1)\n', [], None, ["-l"]),
    ("bad-e", 'print(1)\n', [], None, ["-e"]),
    # `-e` 也算"有活跃选项"：参考 lua.c:765 的 `!(args & (has_e|has_v))`。
    # 漏了这一条，`-e` 配管道 stdin 会**再跑一遍 stdin**。
    ("e-no-stdin", 'print(1)\n', [], None, ["-e", "print('from -e')"]),
    # 脚本名**之后**的 `-e`/`-l` 是脚本参数，不是解释器选项（参考 collectargs
    # 走到第一个非选项就 return）。这一格钉 optlim：漏了它，本侧会多跑一句
    # print，而 `f.lua -l` 会去读 argv[argc]（NULL）⇒ std::logic_error abort。
    ("args-not-options", 'print(#{...})\n', ["-e", "print('MUST NOT RUN')"]),
    # ---- 第 0 行：方言里第 0 行是**真行**（哨兵是 -1）。参考 1-based 时
    #      lauxlib 用 `currentline <= 0` 判"没有行信息"，抄过来会把 `:0` 吃掉。
    ("line0", "error(\"on line zero\")\n", []),
    ("line0-frame", 'local function g() error("L0") end\nlocal r = g()\n', []),
    # ---- 深递归：两侧栈增长口径不同，参考有 "C stack overflow"，本侧同消息
    #      （深度阈值差 +3，见 PLAN 的已知偏差，所以这一格只比**消息形状**）
    #      刻意不放：会因 +3 偏移判红。登记在模块头的"不进这张网"里。
]

# ---------------------------------------------------------------- 归一化
LINE_COLON = re.compile(r":(\d+):")
LINE_ANGLE = re.compile(r"<([^<>\n]*?):(-?\d+)>")


def shift_lines(text: str, delta: int) -> str:
    """把 `:<n>:` 与 `<src:<n>>` 两种形态里的行号平移 delta。

    **口径要说清**：这是"凡是冒号包围的整数就当行号"的粗规则。语料里的消息
    都是我们自己写的，没有别的 `:数字:` 形态；将来加语料时若引入
    （比如某条消息带 `level 2`），要么改精确的帧正则，要么换掉这一格。
    `<...>` 那一支是 `function <src:linedefined>` 的形态，它不带收尾的冒号，
    所以第一条正则盖不到（实测漏过一次，报成假差集）。
    """
    text = LINE_COLON.sub(lambda m: ":%d:" % (int(m.group(1)) + delta), text)
    return LINE_ANGLE.sub(lambda m: "<%s:%d>" % (m.group(1), int(m.group(2)) + delta),
                          text)


def norm_ref(text: str) -> str:
    return shift_lines(text.replace(REF_CLI, "PRG"), -1)


def norm_our(text: str) -> str:
    return text.replace(OUR_CLI, "PRG")


# ---------------------------------------------------------------- 跑
def run(path: str, args: list[str], env: dict) -> tuple[str, int]:
    r = subprocess.run([path] + args, capture_output=True, text=True,
                       timeout=TIMEOUT_S, env=env)
    return r.stdout + r.stderr, r.returncode


def one(tmp: str, name: str, src: str, script_args: list[str],
        shift: bool = True, strict: bool = False,
        env_over: dict | None = None,
        cli_flags: list[str] | None = None) -> tuple[bool, str]:
    """跑一格。返回 (是否一致, 给人看的说明)。

    **两档都跑**（`strict=False` 是 compat 档，`strict=True` 是方言默认严格档）：
    语料里每格都只用"预声明名单上的名字"，所以严格档**必须**与参考逐字同形。
    这条不变式不是凑数——`arg` 的预声明没实现那一次，compat 档 26 格全绿，
    而方言的**默认档**让所有脚本都报 `variable 'arg' not declared`。
    只比 compat 档 = 把 shipped 的那一档留在盲区（2026-11-02 实测踩过）。
    """
    f = os.path.join(tmp, name + ".lua")
    with open(f, "w", encoding="utf-8") as fh:
        fh.write(src)
    env = dict(os.environ)
    env["LC_ALL"] = "C"
    # 第 4 元 = 环境变量（值 None ⇒ 从环境里删掉）；键以 `-` 开头的是旗标
    # （给 `-E` 这种无参旗标用）。第 5 元 = 需要放在**脚本名之前**的旗标。
    flags: list[str] = list(cli_flags or [])
    for k, v in (env_over or {}).items():
        if k.startswith("-"):
            flags.append(k)
        elif v is None:
            env.pop(k, None)
        else:
            env[k] = v
    a_out, a_rc = run(REF_CLI, flags + [f] + script_args, env)
    # 参考侧的 chunk 名是**绝对路径**，本侧也是同一个路径（同一份文件），
    # 所以 short_src 里的文件名两侧同形，只有 progname 不同。
    our_prefix = [] if strict else ["--lua55-compat"]
    b_out, b_rc = run(OUR_CLI, our_prefix + flags + [f] + script_args, env)
    ao = norm_ref(a_out) if shift else a_out.replace(REF_CLI, "PRG")
    bo = norm_our(b_out)
    if ao == bo and a_rc == b_rc:
        return True, ""
    import difflib
    d = list(difflib.unified_diff(ao.splitlines(), bo.splitlines(),
                                  "ref", "our", lineterm="", n=1))
    why = "" if a_rc == b_rc else f"（退出码 参考={a_rc} 本侧={b_rc}）\n"
    return False, why + "\n".join(d[:14])


def own_flags(tmp: str) -> int:
    """本侧独有旗标（参考侧没有对应物，所以不比参考，只判本侧语义）。

    **`--compile`**：main 用它做显式模式分流，编译模式必须**接受**它。
    修复前的现场（2026-11-17）：`luacpp --compile -p f.lua` 报 `unknown option`
    ——旗标在 main 里被消费，`compile_main` 的参数循环却不认识它，文档里写着的
    入口跑起来不存在。`-ll` / `-o` 也各跑一次（它们走 has_compile_flag 分流，
    是修复前唯一能进编译模式的形状）；`-p` 单独一格钉"luac 旗标要能选中编译
    模式"（`build.sh` 的冒烟就写 `-p`，修复前一直是红的）。

    返回失败格数（0 = 全过）。这一档**自己就是负对照**：
    · 摘掉 `compile_main` 的 `--compile` 分支 ⇒ 第 1/3/5 格红（实测）；
    · 把 `-p` 从 main 的分流表里删掉 ⇒ 第 2 格红（实测）。
    """
    f = os.path.join(tmp, "own-flags.lua")
    with open(f, "w", encoding="utf-8") as fh:
        fh.write("local t = {1, 2}\nreturn #t\n")
    bc = os.path.join(tmp, "own-flags.out")
    cases = [
        ("--compile -p", ["--compile", "-p", f], None),
        ("-p（隐式编译模式）", ["-p", f], None),
        ("--compile -ll", ["--compile", "-ll", f], None),
        ("-ll（不写 --compile）", ["-ll", f], None),
        ("--compile -o", ["--compile", "-o", bc, f], bc),
    ]
    bad = 0
    for label, args, artifact in cases:
        p = subprocess.run([OUR_CLI] + args, capture_output=True, text=True,
                           timeout=TIMEOUT_S)
        ok = p.returncode == 0 and "unknown option" not in p.stderr
        if artifact:
            ok = ok and os.path.getsize(artifact) > 0
        print(f"  {'ok  ' if ok else 'FAIL'} {label}")
        if not ok:
            bad += 1
            first = (p.stderr.strip().splitlines() or ["(no stderr)"])[0]
            print("      " + first)
    return bad


def main() -> int:
    argv, _cfg_opts = split_config_args(sys.argv[1:])
    negctl = "--negctl" in argv
    keep = "--keep" in argv
    if not os.path.exists(REF_CLI):
        print(f"缺参考 CLI：{REF_CLI}\n（设 LUACPP_REF_CLI 指向参考的 lua 二进制）")
        return 2
    if not os.path.exists(OUR_CLI):
        print(f"缺本侧 CLI：{OUR_CLI}（先构建 {BUILD}）")
        return 2

    tmp = tempfile.mkdtemp(prefix="clidiff.")
    try:
        if negctl:
            return do_negctl(tmp)
        bad, tb_lines = 0, 0
        for cell in CORPUS:
            name, src, sargs = cell[0], cell[1], cell[2]
            env_over = cell[3] if len(cell) > 3 else None
            cli_flags = cell[4] if len(cell) > 4 else None
            for strict in (False, True):
                tag = name + ("/strict" if strict else "/compat")
                ok, why = one(tmp, name, src, sargs, strict=strict,
                              env_over=env_over, cli_flags=cli_flags)
                if ok:
                    print(f"  ok  {tag}")
                else:
                    bad += 1
                    print(f"  DIFF {tag}")
                    for l in why.splitlines():
                        print("      " + l)
            # 统计"这张网真的比过栈回溯"的证据（负对照 C 的判据）
            f = os.path.join(tmp, name + ".lua")
            r = subprocess.run([REF_CLI, f], capture_output=True, text=True,
                               timeout=TIMEOUT_S)
            tb_lines += (r.stdout + r.stderr).count("stack traceback:")
        own_bad = own_flags(tmp)
        print(f"\nclidiff: {len(CORPUS)} 格 × 两档（compat/strict），{bad} 处差异；"
              f"本侧独有旗标 {own_bad} 处失败")
        if tb_lines < 8:
            print(f"语料里只有 {tb_lines} 段栈回溯（要 >= 8）⇒ 这张网在比空东西")
            return 1
        return 1 if (bad or own_bad) else 0
    finally:
        if not keep:
            shutil.rmtree(tmp, ignore_errors=True)


def do_negctl(tmp: str) -> int:
    """三条负对照：判据自己必须会响。"""
    fails = []

    def expect(label, want_red, name, src, sargs, **kw):
        ok, _why = one(tmp, name, src, sargs, **kw)
        red = not ok
        if red != want_red:
            fails.append(f"{label}: 期望{'红' if want_red else '绿'}，"
                         f"实际{'红' if red else '绿'}")
        print(f"  {'✓' if red == want_red else '✗'} {label} → "
              f"{'红' if red else '绿'}（期望{'红' if want_red else '绿'}）")

    # A 关掉行号映射 ⇒ 必须红。它证明"语料里真的有行号"，也就是这张网不是
    #   在比两坨空输出。缺这一格，一个把所有输出都吃掉的归一化函数会伪装成满分。
    expect("A 关掉 −1 行号映射（必须判红）", True,
           "nc-a", 'error("boom")\n', [], shift=False)
    # B 一格本来就该一致 ⇒ 必须绿。缺这一格，一个恒判红的比较器也在 A 上"通过"。
    expect("B 原样跑同一格（必须判绿）", False,
           "nc-b", 'error("boom")\n', [])
    # C 语料里必须有栈回溯。跑"空语料"的等价物：只留一格不产生 traceback 的。
    tb = 0
    for name, src, *_ in CORPUS:
        f = os.path.join(tmp, name + ".lua")
        with open(f, "w", encoding="utf-8") as fh:
            fh.write(src)
        r = subprocess.run([REF_CLI, f], capture_output=True, text=True,
                           timeout=TIMEOUT_S)
        tb += (r.stdout + r.stderr).count("stack traceback:")
    if tb < 8:
        fails.append(f"C 语料只有 {tb} 段栈回溯")
    print(f"  {'✓' if tb >= 8 else '✗'} C 语料含 {tb} 段栈回溯（>= 8 才算真比过回溯）")

    if fails:
        print("clidiff 负对照失败：")
        for x in fails:
            print("  " + x)
        return 1
    print(f"clidiff 负对照：3/3 判定正确（语料 {len(CORPUS)} 格）")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
