#!/usr/bin/env python3
"""谁在吃内存：官方套件逐文件的**峰值 RSS**（回答"这套测试怎么这么容易 OOM"）。

为什么要有这个文件：本仓库已经两次被同一件事咬到（triage.py 的 MEM_MB 注释写的
就是 heavy.lua 把整机跑到 OOM）。今晚我在 triage 之外**手工**跑了一遍官方套件，
没套 RLIMIT_AS，一个文件吃到 24GB、机器开始 thrash。判据早就机制化了，但机制
只长在**一个工具里**，手工绕过去就没了——所以这里把它单独量出来，写进文档。

用法：mempeak.py [文件...]（缺省 = 官方套件全部）；CAP_MB 环境变量调上限（默认 2048）
"""
import os
import resource
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TESTS = open(os.path.join(ROOT, "tools", ".testsdir")).read().strip()
REF = open(os.path.join(ROOT, "tools", ".refdir")).read().strip()
CAP_MB = int(os.environ.get("CAP_MB", "2048"))
PRELUDE = "_soft, _port, _nomsg, T = true, true, true, nil\nfunction Message(m) end\n"


def limits():
    def apply():
        cap = CAP_MB * 1024 * 1024
        resource.setrlimit(resource.RLIMIT_AS, (cap, cap))
        resource.setrlimit(resource.RLIMIT_CPU, (120, 122))
    return apply


def one(path):
    before = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
    p = subprocess.run([os.path.join(REF, "refrun"), "-e", PRELUDE, path],
                       capture_output=True, preexec_fn=limits(), timeout=180,
                       env=dict(os.environ,
                                LUA_PATH=os.path.join(TESTS, "?.lua") + ";;"))
    after = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
    # ru_maxrss 是**历史峰值**（不会因单个孩子下降），所以取增量与差值的上界
    return p.returncode, max(after, before), (p.stdout + p.stderr).decode(
        "latin-1")


def main():
    args = sys.argv[1:]
    if not args:
        args = [os.path.join(TESTS, f) for f in sorted(os.listdir(TESTS))
                if f.endswith(".lua") and f != "all.lua"]
    rows = []
    peak = 0
    for path in args:
        try:
            rc, rss, out = one(path)
        except subprocess.TimeoutExpired:
            rows.append((os.path.basename(path)[:-4], -1, "TIMEOUT"))
            continue
        oom = "not enough memory" in out or "memory allocation failure" in out
        rows.append((os.path.basename(path)[:-4], rss,
                     "撞帽" if oom else (f"rc={rc}" if rc else "ok")))
        peak = max(peak, rss)
    print(f"{'file':<14}{'峰值 RSS':>12}  结果")
    for name, rss, st in sorted(rows, key=lambda r: -r[1]):
        mb = f"{rss / 1024:.0f} MB" if rss > 0 else "-"
        print(f"{name:<14}{mb:>12}  {st}")
    print(f"\n上限 RLIMIT_AS = {CAP_MB} MB（CAP_MB 可调）；"
          f"本轮观测到的子进程峰值 RSS 上界 = {peak / 1024:.0f} MB")
    print("注意：ru_maxrss 是**单调的历史峰值**，所以后面文件的读数不会低于前面"
          "最贵的那个；要精确到单个文件，用 CAP_MB 二分。")


if __name__ == "__main__":
    main()
