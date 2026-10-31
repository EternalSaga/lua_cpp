#!/usr/bin/env python3
"""failscan — 把"这个文件 0/1 对拍通过"变成**一条条具体的断言行**。

为什么要有它（M8 波 8 现场）：`m8diff --only=strings` 只报"DIFF，第一处差异在
L2"，因为官方套件用 `assert`，**第一个失败就中断整个 chunk** ⇒ 一次只能看到
一条。而经`dialect_trans` 转换后的文件里往往同时有"库缺陷"和"转换器缺陷"，
一条一条改等于 O(n²) 次往返。

做法：`-e` 前置一个**不抛错的 assert**（记下 `debug.getinfo(2,"l").currentline`
后照常返回），于是整份文件跑到底，一次列出全部失败行。每行同时打印**转换后**与
**原始**的源码，好当场判断这是库的问题还是转换器的问题。

**它不是判据**：能跑完、列出多少行，都不代表通过。判据仍然是 `m8diff` 的逐字节
对拍。这里只回答"下一处该看哪"。

用法：
    python3 tools/m8/failscan.py strings            # 按官方测试名（不带 .lua）
    python3 tools/m8/failscan.py strings tpack pm   # 多个
环境：LUACPP_BUILD 指定构建目录（默认 build）。
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
BUILD = os.environ.get("LUACPP_BUILD", os.path.join(ROOT, "build"))
VMDRIVER = os.path.join(BUILD, "vmdriver")
TRANS = os.path.join(HERE, "dialect_trans.py")
REFDIR = open(os.path.join(ROOT, "tools", ".refdir")).read().strip()
TESTS = open(os.path.join(ROOT, "tools", ".testsdir")).read().strip()

# 与 m8diff 同一个 harness 前缀（两侧的环境必须一样，否则看到的是环境差）
PRELUDE = ("_soft, _port, _nomsg, T = true, true, true, nil\n"
           "function Message(m) end\n")
# 不抛错的 assert：**必须返回实参**（`assert(f())` 这类用法还要往下走）
NOFAIL_ASSERT = r'''
function assert(v, msg, ...)
  if not v then
    local i = debug.getinfo(2, "l")
    -- 方言行号 0-based ⇒ +1 回参考系（DIALECT §3）
    print("ASSERTFAIL\t" .. tostring(i and i.currentline + 1) .. "\t" ..
          tostring(msg))
  end
  return v, msg, ...
end
'''


def convert(path: str, out: str) -> bool:
    r = subprocess.run([sys.executable, TRANS, path, "-o", out],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(f"  转换失败：{r.stderr.strip()[:200]}")
        return False
    return True


def one(name: str) -> int:
    path = os.path.join(TESTS, name + ".lua")
    if not os.path.exists(path):
        print(f"{name}: 没有 {path}")
        return 1
    with tempfile.TemporaryDirectory() as td:
        conv = os.path.join(td, name + ".conv.lua")
        print(f"=== {name} ===")
        if not convert(path, conv):
            return 1
        pre = os.path.join(td, "pre.lua")
        with open(pre, "w") as f:
            f.write(PRELUDE + NOFAIL_ASSERT)
        env = dict(os.environ, LUA_PATH=os.path.join(TESTS, "?.lua") + ";;",
                   LUA_CPATH=";;")
        try:
            p = subprocess.run([VMDRIVER, "--m8", "-e", PRELUDE + NOFAIL_ASSERT,
                                conv], capture_output=True, timeout=120, env=env)
        except subprocess.TimeoutExpired:
            print("  超时（120s）")
            return 1
        out = p.stdout.decode("latin-1")
        err = p.stderr.decode("latin-1")
        fails = re.findall(r"ASSERTFAIL\t(\d+)\t(.*)", out)
        conv_lines = open(conv, encoding="latin-1").read().splitlines()
        src_lines = open(path, encoding="latin-1").read().splitlines()
        for ln, msg in fails:
            n = int(ln)
            c = conv_lines[n - 1] if 0 < n <= len(conv_lines) else "<?>"
            s = src_lines[n - 1] if 0 < n <= len(src_lines) else "<?>"
            print(f"  L{n:<4d} 转换后: {c.strip()[:100]}")
            if s.strip() != c.strip():
                print(f"        原始:   {s.strip()[:100]}")
            if msg.strip():
                print(f"        消息:   {msg.strip()[:80]}")
        tail = [x for x in err.splitlines() if x.strip()][-1:]
        print(f"  共 {len(fails)} 条断言失败"
              + (f"；进程尾部：{tail[0][:100]}" if tail else ""))
        return 0


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    for n in sys.argv[1:]:
        one(n)
    return 0


if __name__ == "__main__":
    sys.exit(main())
