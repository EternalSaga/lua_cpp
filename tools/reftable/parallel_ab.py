#!/usr/bin/env python3
"""并行 refactor 的 A/B 门（parallel_ab.py）：串行与并行必须产出**逐字节相同**的报告。

为什么不能只比"通过数"：4000 例全过时，串行和并行当然一样。真正要验的是
**失败路径**——差异清单的条数、**顺序**、内容。`ex.map` 保序，但"保序"是
我要证明的命题，不是我相信的性质。

形状：造一个**假的本侧驱动**，它先如实转发参考侧的答案（于是绝大多数用例
判"一致"），只在一个按文件名哈希决定的**稀疏且确定**的子集上撒谎。
这样差异清单短到能全部打印（vmdiff 只印前 12 条），顺序才是被真的验了。

踩过的两个坑（都记下来，别再犯）：
  * 假驱动最初拿**含随机临时目录的全路径**算哈希 ⇒ "哪些例被撒谎"每次跑都
    不一样，把测试器自己的抖动报成了"并行有问题"。判据必须锚在稳定量上。
  * 最初假驱动**每个用例都错**（无脑 `OK 1`）⇒ 1200 例全差异、只印前 12 条，
    植入的标记落不落在那 12 条里全看运气 ⇒ 一条"必须看到植入差异"的守卫
    当场把它判成空跑。**稀疏**不是风格问题，是为了让判据真的覆盖到断言。
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
REFTABLE = ROOT / "tools" / "reftable"

# DIFF 行里带的是**用例的绝对路径**，不归一化每次跑都不一样，判据就成了比随机数。
# **不要靠猜临时目录的名字形状去剥前缀**：上一版用 `/tmp/[A-Za-z0-9_]*?_[A-Za-z0-9]{6,12}/`，
# 碰上 `vmdiff_eq39k_74` 这种带下划线的后缀就漏剥，于是"一次剥掉一次没剥"被
# 报成了"并行不一致"。语料目录恒为 `<tmp>/s<seed>/<文件>` ⇒ **锚在 /s<数字>/ 上**，
# 与随机名完全无关。
CORPUS_PATH_RE = re.compile(r"^(--- DIFF )?.*?(/s\d+/)", re.M)

# 撒谎比例：1/127 ⇒ 1200 例里约 16 例。
PLANT_MOD = 127

# 假 vmdriver = **真 vmdriver 的包装**：诚实路径原样 exec 真驱动，只在文件名
# 哈希命中的稀疏子集上撒谎。
#
# 为什么不是"转发参考的输出"（上一版的做法）：两侧本来就差方言映射
# （`vm:28` vs `vm:29`、`p>0 → p-1`、三个不同的 `-1`），直接转发参考会造出
# 几百条**合法**差异，把植入的那几条彻底淹掉——实测 787/1200 差异，报告只印
# 前 12 条，植入标记一条都进不去。要是自己在 shell 里重实现映射器，就变成
# **拿映射器验映射器**，映射器错了也照样全绿。
FAKE = """#!/bin/sh
# 只在文件名哈希 == 0 (mod @PLANT@) 时撒谎，其余原样交给真驱动。
f=""
rest=""
for a in "$@"; do
  case "$a" in
    *.lua) [ -n "$f" ] || f="$a" ;;
    *) rest="$rest $a" ;;
  esac
done
[ -n "$f" ] || { echo "fake-vmdriver: 没有 .lua 参数" >&2; exit 3; }
n=$(basename "$f" | cksum | awk '{print $1}')
if [ $((n % @PLANT@)) -eq 0 ]; then
  printf 'ERR\\tPLANTED-DIFF\\n'
  exit 0
fi
exec @REAL@ $rest "$f"
"""


def build_fake(root: Path, real_driver: str) -> Path:
    """返回**构建目录**（不是驱动文件路径）：它要喂给 `LUACPP_BUILD`，
    而 vmdiff 在里面找 `vmdriver`。上一版返回了文件路径 ⇒ 拼出
    `<...>/vmdriver/vmdriver` 找不到 ⇒ vmdiff 退出 2，A/B 空跑。"""
    fake = root / "build"
    fake.mkdir(parents=True, exist_ok=True)
    drv = fake / "vmdriver"
    text = (FAKE.replace("@PLANT@", str(PLANT_MOD))
                .replace("@REAL@", real_driver))
    drv.write_text(text, encoding="utf-8")
    drv.chmod(0o755)
    return fake


def run_vmdiff(fake: Path, workers: int):
    env = dict(os.environ, LUACPP_BUILD=str(fake))
    r = subprocess.run(
        [sys.executable, str(REFTABLE / "vmdiff.py"),
         "--seeds=1-6", "--per=200", f"--workers={workers}"],
        capture_output=True, text=True, env=env, cwd=str(ROOT))
    lines = [ln for ln in r.stdout.splitlines()
             if "workers=" not in ln and "语料保留" not in ln]
    lines = [CORPUS_PATH_RE.sub(lambda m: (m.group(1) or "") + m.group(2), ln)
             for ln in lines]
    return "\n".join(lines), r.returncode


def run_net_ab(name: str, workers: int):
    """libdiff 家族的 A/B：它们并行的是**种子之间**，与 vmdiff 是两条独立代码路径。

    "用时 X.Xs" 那一行本来就是不确定量，必须剥掉——否则 A/B 永远红，而一个
    永远红的判据和一个永远绿的判据一样没有信息量。
    """
    r = subprocess.run(
        [sys.executable, str(REFTABLE / f"{name}.py"), "--seeds=1-6",
         "--per=200", f"--workers={workers}"],
        capture_output=True, text=True, cwd=str(ROOT))
    lines = [ELAPSED_RE.sub("用时 <t>", ln) for ln in r.stdout.splitlines()]
    return "\n".join(lines), r.returncode


ELAPSED_RE = re.compile(r"用时 \d+\.\d+s")


def main() -> int:
    tmp = Path(tempfile.mkdtemp(prefix="vmpar_ab."))
    build = os.environ.get("LUACPP_BUILD", str(ROOT / "build"))
    real_driver = os.path.join(build, "vmdriver")
    if not os.path.exists(real_driver):
        print(f"缺 {real_driver}（先 ./build.sh）")
        return 2
    if not os.path.exists(os.path.join((ROOT / "tools" / ".refdir").read_text()
                                       .strip(), "refrun")):
        print("缺 refrun（先 bash tools/build_ref.sh）")
        return 2
    fake = build_fake(tmp, real_driver)

    outs = {}
    for workers in (1, 1, 8, 16):
        text, rc = run_vmdiff(fake, workers)
        outs.setdefault(workers, []).append((text, rc))
        n = text.count("PLANTED-DIFF")
        print(f"vmdiff   workers={workers}: 退出 {rc}，报告里 {n} 处植入差异")

    # **先验测试器自己是确定的**：两次串行必须逐字节相同。不同 ⇒ 判据锚在了
    # 不稳定的东西上，此时"并行不一致"这个结论一个字都不能信。
    if outs[1][0] != outs[1][1]:
        print("\nFAIL（测试器）：两次 workers=1 输出都不一致 ⇒ 判据不稳定，"
              "先修测试器再谈并行")
        return 1
    base = outs[1][0]
    if "PLANTED-DIFF" not in base[0]:
        print("\nFAIL：植入的差异一个都没进报告 ⇒ 这个 A/B 是空跑（git:AGENTS.md §1.3）")
        return 1
    bad = [w for w in (8, 16) if outs[w][0] != base]
    if bad:
        print(f"\nFAIL：vmdiff workers={bad} 与串行输出不逐字节相同")
        a, _ = base
        b, _ = outs[bad[0]][0]
        al, bl = a.split("\n"), b.split("\n")
        for i in range(max(len(al), len(bl))):
            x = al[i] if i < len(al) else "<eof>"
            y = bl[i] if i < len(bl) else "<eof>"
            if x != y:
                print(f"  L{i}:\n    串行|{x[:160]}\n    并行|{y[:160]}")
                break
        return 1
    n = base[0].count("PLANTED-DIFF")
    print(f"vmdiff 通过：测试器自洽，三种 workers 输出逐字节相同，"
          f"{n} 处植入差异顺序一致")

    # ---- libdiff 家族：并行的是"种子之间"，另一条代码路径 ----
    for net in ("tablediff", "matchdiff"):
        res = {}
        for workers in (1, 1, 6):
            text, rc = run_net_ab(net, workers)
            res.setdefault(workers, []).append((text, rc))
        if res[1][0] != res[1][1]:
            print(f"FAIL（测试器）：{net} 两次 workers=1 输出不一致 ⇒ 判据不稳定")
            return 1
        b0 = res[1][0]
        if res[6][0] != b0:
            print(f"FAIL：{net} workers=6 与串行输出不逐字节相同")
            a, _ = b0
            b, _ = res[6][0]
            for i, (x, y) in enumerate(zip(a.split("\n"), b.split("\n"))):
                if x != y:
                    print(f"  L{i}:\n    串行|{x[:160]}\n    并行|{y[:160]}")
                    break
            return 1
        seeds = b0[0].count("行一致")
        print(f"{net:9s} 通过：{seeds} 个种子的结果行串行/并行逐字相同")

    print("\n== 并行 A/B: 两条并行路径（用例间 / 种子间）都验过，输出逐字相同 ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
