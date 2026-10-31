#!/usr/bin/env python3
"""dumpdiff — 字节码格式互斥差分（ADR-0007，第七张网 codediff 的前哨）：

方向一：参考 luac -o 产物 → 本侧 loader（ourdump -c）→ 必报 version mismatch
        （官方测试套件全部 .lua 逐一验证）；
方向二：本侧 fixture dump（ourdump -d）→ 参考 lua 加载 → 必报 version mismatch；
自洽：本侧 fixture → 本侧 loader → OK（loader/dumper 闭环）。

M4b 起本文件扩展指令级对拍（我们的 Proto 反汇编 vs luac -l -l，行号/pc
按 -1 映射、指针剥除）；当前先钉互斥与自洽。
"""
import glob
import os
import subprocess
import sys
import tempfile

from testconfig import load_config, net_value, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
CFG = None
REF = TESTSDIR = LUAC = LUA = OUR = BUILD = None


def init_config(argv):
    """本文件是**脚本**（模块级直接跑），所以配置在 import 时就初始化。"""
    global CFG, REF, TESTSDIR, LUAC, LUA, OUR, BUILD
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    BUILD = str(CFG.path("paths.build"))
    REF = str(CFG.refdir())
    TESTSDIR = str(CFG.testsdir())
    LUAC = os.path.join(REF, "src", "luac")
    LUA = os.path.join(REF, "src", "lua")
    OUR = os.path.join(BUILD, "ourdump")
    return rest


argv = init_config(sys.argv[1:])

fails = 0
count = 0


def fail(msg):
    global fails
    fails += 1
    print(f"FAIL: {msg}")


def run(cmd):
    p = subprocess.run(cmd, capture_output=True)
    return p.returncode, p.stdout + p.stderr


# 方向一：参考 chunk → 本侧必拒
with tempfile.TemporaryDirectory() as td:
    bc = os.path.join(td, "ref.out")
    files = sorted(glob.glob(os.path.join(TESTSDIR, "**", "*.lua"),
                             recursive=True))
    assert files, f"官方测试语料为空：{TESTSDIR}"
    for f in files:
        count += 1
        rc, out = run([LUAC, "-o", bc, f])
        if rc != 0:
            fail(f"参考 luac 编译失败 {f}: {out[:200]!r}")
            continue
        rc, out = run([OUR, "-c", bc])
        if b"version mismatch" not in out or rc == 0:
            fail(f"参考 chunk 未被拒（混跑事故）{f}: rc={rc} {out[:200]!r}")

    # 方向二 + 自洽：本侧 fixture
    fx = os.path.join(td, "our.bc")
    rc, out = run([OUR, "-d", fx])
    if rc != 0:
        fail(f"fixture dump 失败: {out[:200]!r}")
    else:
        count += 1
        rc, out = run([OUR, "-c", fx])
        if rc != 0 or b"OK" not in out:
            fail(f"本侧 fixture 自洽失败: rc={rc} {out[:200]!r}")
        count += 1
        rc, out = run([LUA, fx])
        if b"version mismatch" not in out or rc == 0:
            fail(f"参考 lua 未拒本侧 chunk: rc={rc} {out[:200]!r}")

    # 方向二 b：解析器生成的方言 chunk（luacpp -o）→ 参考 lua 必拒
    # （端到端互斥：证明真实编译产物带 0xD5 头，而不只是 fixture）
    luacpp = os.path.join(BUILD, "luacpp")
    # 第二方向只抽样：调大是覆盖率，不是判据。样本数来自 [nets.dumpdiff]。
    limit = int(CFG.net("dumpdiff").get("sample_limit", 10))
    for f in files[:limit]:
        bc2 = os.path.join(td, "our2.bc")
        rc, out = run([luacpp, "--lua55-compat", "-o", bc2, f])
        if rc != 0:
            fail(f"luacpp 编译失败 {f}: {out[:200]!r}")
            continue
        count += 1
        rc, out = run([LUA, bc2])
        if b"version mismatch" not in out or rc == 0:
            fail(f"参考未拒解析器产物 {f}: rc={rc} {out[:200]!r}")

print(f"=== dumpdiff: {count - fails}/{count} 通过 ===")
sys.exit(1 if fails else 0)
