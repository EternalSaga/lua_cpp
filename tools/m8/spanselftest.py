#!/usr/bin/env python3
"""spanselftest — AST 的 span 是不是**精确到字节**（M8 转换器的地基判据）。

为什么单独要一张网：`dialect_trans.py` 的工作方式是"在**原文**上做定点替换"
（重新出码会让行号漂移，测试里那些 `":14:"` 期望值就全废了）。端点只要多吃一个
空白或注释、或少吃一个字符，替换就会把注释吞掉、把下一条语句的开头挪位——而且
**不报错**，只是安静地造出一个语义不同的程序。git:docs/长程计划-M6收尾与M8.md §5 红线里最坏的那类失败
就是这个。

判据在 C++ 侧（`astdump --check-spans`，本脚本只是编排），对**每个节点**两条：
  1. span 非空、首尾不贴空白；
  2. 片段能在某个上下文里重解析回**同一种节点**，且那个节点的 span **恰好覆盖**
     片段（上下文清单见 astdump.cpp 的 probe_ok：表达式要 `return` 包、break 要
     循环包、goto 要现造标号……）。
第 2 条的力量全在"恰好"两个字：端点差一个字符就找不到这样的节点。

这张网当场抓到三条真缺陷（都在解析器/词法器里，不是测试的问题）：
  * `Token` 只有首偏移，`Span.end` 早先取的是**下一个 token 的首字符** ⇒ 每个
    节点的 span 都把后面的空白/注释算进来（`t ` 而不是 `t`）；
  * `fieldsel`（`A.b` 的键）在**消费名字之后**才捕获起点 ⇒ span 是空区间，
    官方套件里 3184 处；
  * 表达式 `function() end` 的 FuncE 起点落在 `(`、`local function f() end` 的
    语句起点落在 `f` ⇒ 片段根本解析不回去。

已知的**合法例外**（不是缺陷，写清楚免得下次当成漏检）：
  * `block` 节点不做第 2 条：块体不是可独立解析的语法单元（`do <块> end` 里的
    空块 span 就是空区间）。
  * 首行是 `#...` 的文件（官方只有 all.lua 与 main.lua）：astdump **刻意不跳
    shebang**——跳了会往串首加一个 '\n'，所有 span 相对文件字节偏移一格，而
    转换器是拿 span 去改文件的。这类文件由转换器直接排除（它们也都需要 CLI/
    os.execute，本来不在样板范围内）。

用法：spanselftest.py [文件...]（缺省 = 官方套件全部 .lua）
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
ASTDUMP = os.path.join(BUILD, "astdump")
TESTS = open(os.path.join(ROOT, "tools", ".testsdir")).read().strip()


def check(path):
    """返回 (节点数, 问题数, 首个问题)。"""
    r = subprocess.run([ASTDUMP, "--check-spans", path], capture_output=True,
                       timeout=300)
    out = r.stdout.decode("utf-8", "replace")
    tail = [ln for ln in out.splitlines() if ln.startswith("NODES\t")]
    if not tail:
        return 0, 1, "解析失败：" + out[:120]
    _, n, _, p = tail[0].split("\t")
    first = next((ln for ln in out.splitlines() if ln.startswith("SPAN\t")), "")
    return int(n), int(p), first


def main():
    args = sys.argv[1:]
    if not args:
        args = sorted(os.path.join(TESTS, f) for f in os.listdir(TESTS)
                      if f.endswith(".lua"))
    total = problems = skipped = 0
    bad = []
    for path in args:
        # 首行 shebang：见 docstring 的"合法例外"
        with open(path, "rb") as f:
            if f.readline(2)[:1] == b"#":
                print(f"— {os.path.basename(path)}：首行是 # 注释，跳过（合法例外）")
                skipped += 1
                continue
        n, p, first = check(path)
        total += n
        problems += p
        if p:
            bad.append(os.path.basename(path))
            print(f"✗ {os.path.basename(path)}：{p} 处\n    {first[:150]}")
    print(f"\n== spanselftest: {total} 个节点，{problems} 处 span 不精确"
          f"（跳过 {skipped} 个 shebang 文件）==")
    if bad:
        print("不精确的文件：" + " ".join(bad))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
