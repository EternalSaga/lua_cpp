#!/usr/bin/env python3
"""libdiff — 差分网的公共骨架（M6 第八批之后抽出来，用户 2026-10-30 指定）。

**为什么现在抽**：matchdiff / mathdiff / namediff / tablediff 四张网里有约 40 行
逐字相同的壳——`.refdir` 定位、refrun 与锁种子、`LUACPP_BUILD`/`VMFLAGS`、
binary+latin-1 读取、`chunk:line:` 归一化、逐行比对与 FAIL 打印、`--keep`、
种子区间解析。剩下 utf8 → io → os → debug → package 五张网，每张都该只写
"一个生成器 + 一份判据"，而不是再抄一遍壳。

**一张网 = 生成器（gen 脚本）+ 判据（本模块的钩子）**：

    sys.exit(libdiff.run_net(
        name="tablediff", gen="tablegen.py",
        sides=2,                      # 2 = 生成两份程序；1 = 两侧同一份
        seeds_default="1-6", per_default=200,
        norm_our=map_our, norm_ref=strip_ref,   # 省略就是默认剥位置+掩地址
        gen_extra=lambda seed, n, side: [],     # 生成器的额外参数
        budget_s=90,                  # 墙钟预算，见下
    ))

**刻意没有抽象的东西**（把它们塞进同一个骨架只会让骨架说谎）：

  * `vmdiff` / `orderdiff`：语料不是"一份程序打很多用例"，而是随机程序生成器与
    专用驱动（`refdriver`/`ourdriver`），比对的是多层中间产物。
  * 索引映射本身：字符串库是 `p>0 → p-1`（条件式），表库是**全体整数键 −1**
    （ADR-0012 §1），math 库没有位置参数。映射属于判据，留在各网的 gen/norm 里。
  * "随机数不比值"那类**性质档**判据（mathdiff 的区间/重播/逐位）：那是判据，
    不是壳。

**墙钟预算是判据，不是日志**（用户 2026-10-30 的启发式："测试时间过长很可能代表
潜在错误"）。本批的现场证据有两条：`table.create(2^31-1)` 在参考上跑 9 秒，顺着
它挖出了内存口径差异（git:AGENTS.md §7）；`closure.lua` 在本侧**超时**，顺着它挖出了
"弱表从来没生效"这个 M1 遗留洞（git:docs/长程计划-M6收尾与M8.md §7b）。所以超线默认算失败，
`--slow-ok` 只能降级成警告，且降级要写在提交信息里。

用法：`prog.py [--seeds=1-6] [--per=200] [--keep] [--slow-ok]`
     （**参数必须用 `=`**，空格形式会被忽略——git:AGENTS.md §2 的老坑，这里统一处理）
环境：`LUACPP_BUILD` 指定 build 目录（默认 `build`）；`VMFLAGS` 透传给 vmdriver
     （`VMFLAGS="--gc-stress --inv-check=8"` 就把任何一张网变成 GC 压力档）。
"""
import os
import re
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

from testconfig import load_config, parse_seeds, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))

SEP = "\x01"
# 报错消息里的位置前缀：两侧 chunkname 不同源（参考是 /tmp/xxx/ref.lua，本侧是
# vm），不剥掉就每一行都是假差异。
LOC = re.compile(r"^[^\x01:]*?:\d+: ")
ADDR = re.compile(r"0x[0-9a-fA-F]+")


def _paths(cfg):
    """定位两侧可执行文件；参考侧**必须**走 refrun（锁 hash 种子，git:AGENTS.md §3）。"""
    refdir = str(cfg.refdir())
    refrun = os.path.join(refdir, "refrun")
    reflua = refrun if os.path.exists(refrun) else os.path.join(refdir, "src", "lua")
    build = str(cfg.path("paths.build"))
    return reflua, os.path.join(build, "vmdriver")


def default_norm(line: str) -> str:
    """默认判据：剥位置前缀 + 把地址掩成 ADDR（两侧地址必然不同）。"""
    return ADDR.sub("ADDR", LOC.sub("", line, count=1))


def parse_args(argv, seeds_default, per_default, extra_defaults=None):
    """统一 CLI：**只有 `--k=v` 形式有效**（空格形式历史上被静默忽略过）。

    `extra_defaults={"official": 200}` 让各网声明自己的整数选项，不必重抄解析。
    未知选项**直接报错**而不是忽略——"写了没生效"比"写不了"难查十倍。
    `--config= / --no-config / --print-config` 由 testconfig 先剥掉。
    """
    argv, cfg_opts = split_config_args(argv)
    extra = dict(extra_defaults or {})
    seedspec, per, keep, slow_ok = None, None, False, False
    workers = None
    for a in argv:
        if a.startswith("--seeds="):
            seedspec = a.split("=", 1)[1]
        elif a.startswith("--per="):
            per = int(a.split("=", 1)[1])
        elif a == "--keep":
            keep = True
        elif a == "--slow-ok":
            slow_ok = True
        elif a.startswith("--workers="):
            workers = int(a.split("=", 1)[1])
        elif a.startswith("--") and a[2:].split("=", 1)[0] in extra \
                and "=" in a:
            key, val = a[2:].split("=", 1)
            extra[key] = int(val)
        else:
            raise SystemExit(f"{a}：未知参数（提醒：值要用 = 连接，如 --per=200）")
    return seedspec, per, keep, slow_ok, extra, cfg_opts, workers


def run_side(cmd: list[str], timeout: int = 180) -> list[str]:
    """跑一侧，返回行列表。

    **binary + latin-1**：语料打印的字段里可能有任意字节（`string.char(0)`、
    非 UTF-8 串），utf-8 解码会炸——这是第三张网就踩过的坑。
    超时不是"跳过"，是一行 `TIMEOUT`：它必须让比对失败。
    """
    t0 = time.monotonic()
    # **stdin = DEVNULL**：波 3 之后语料能写 `loadfile()`（不传文件名 ⇒ 读 stdin）。
    # 不重定向的话它继承父进程的 stdin——在终端下就是**阻塞等输入**，整张网挂到
    # 超时；在 CI 里则是"上游还剩什么就读什么"，两侧可能读到不同东西。
    # 给一个立即 EOF 的空输入，两侧同形（参考得到一个空 chunk）。
    try:
        r = subprocess.run(cmd, capture_output=True, timeout=timeout,
                           stdin=subprocess.DEVNULL)
    except subprocess.TimeoutExpired:
        return ["TIMEOUT"], time.monotonic() - t0
    out = r.stdout.decode("latin-1").splitlines()
    if r.returncode != 0 and not out:
        raise RuntimeError(f"{cmd} rc={r.returncode}: {r.stderr[:300]}")
    return (out + [f"STDERR{SEP}{ln}"
                   for ln in r.stderr.decode("latin-1").splitlines()
                   if ln]), time.monotonic() - t0


def run_net(*, name: str, gen: str, sides: int = 2, seeds_default="1-6",
            per_default=200, norm_ref=None, norm_our=None, gen_extra=None,
            extra_defaults=None, budget_s: float | None = None,
            timeout: int | None = None, argv=None) -> int:
    """跑一张网。返回进程退出码（0 = 全绿且在预算内）。

    `sides=2` 时生成器要接 `--side=ref|our --seed N --n M --out PATH`；
    `sides=1` 时只生成一份（不给 `--side`），两侧跑同一个文件。
    `gen_extra(seed, n, side, extra)` 返回生成器的额外参数（如 mathdiff 的
    `["--official", "200"]`），`extra` 是 `extra_defaults` 声明的命令行选项。

    参数优先级：CLI > `testconfig.toml` 的 `[nets.<name>]` > 本函数的
    `seeds_default/per_default/budget_s/timeout`。后者只作为 config 缺键时的
    最后兜底，正常路径不读它们。
    """
    gen_path = os.path.join(HERE, gen)
    (seedspec, per_override, keep, slow_ok, extra, cfg_opts,
     cli_workers) = parse_args(
        argv if argv is not None else sys.argv[1:], seeds_default, per_default,
        extra_defaults)
    cfg = load_config(cfg_opts["path"], enabled=cfg_opts["enabled"])
    if cfg_opts["print"]:
        print_config(cfg)
        return 0
    net = cfg.net(name)
    if seedspec is None:
        seedspec = net.get("seeds", seeds_default)
    if per_override is None:
        per_override = int(net.get("per", per_default))
    if budget_s is None:
        budget_s = float(net.get("budget_s", 90.0))
    if timeout is None:
        timeout = int(net.get("timeout_s", 180))
    for key, dflt in extra.items():
        extra[key] = int(net.get(key, dflt))
    seeds = parse_seeds(seedspec)
    per = per_override
    reflua, vmdriver = _paths(cfg)
    for path, hint in ((vmdriver, "./build.sh"), (reflua, "bash tools/build_ref.sh"),
                       (gen_path, None)):
        if not os.path.exists(path):
            print(f"缺 {path}" + (f"\n先跑：{hint}" if hint else ""))
            return 2

    tmp = tempfile.mkdtemp(prefix=name + "_")
    total = fails = 0
    slow = []
    t_start = time.monotonic()
    workers = cli_workers if cli_workers is not None \
        else int(net.get("workers", 1) or 1)
    if workers < 1:
        raise SystemExit(f"workers 至少 1，实际 {workers}")

    def gen_run(side: str, seed: int, out: str) -> None:
        cmd = [sys.executable, gen_path, "--seed", str(seed), "--n", str(per),
               "--out", out]
        if sides == 2:
            cmd += ["--side", side]
        if gen_extra:
            cmd += list(gen_extra(seed, per, side, extra))
        subprocess.run(cmd, check=True)

    def run_seed(seed: int):
        """一个种子 = 两侧各跑一次。**每个种子一份独立目录**：并行时它们共享
        tmp，写死 `tmp/ref.lua` 会让两个种子互相覆盖（串行时看不出来）。"""
        sdir = os.path.join(tmp, f"s{seed}")
        os.makedirs(sdir, exist_ok=True)
        if sides == 2:
            refp = os.path.join(sdir, "ref.lua")
            ourp = os.path.join(sdir, "our.lua")
            gen_run("ref", seed, refp)
            gen_run("our", seed, ourp)
        else:
            refp = ourp = os.path.join(sdir, "cases.lua")
            gen_run("ref", seed, refp)
        ref, t_ref = run_side([reflua, refp], timeout)
        our, t_our = run_side([vmdriver, *_vmflags(), ourp], timeout)
        nr = norm_ref or default_norm
        no = norm_our or default_norm
        ref = [nr(x) for x in ref]
        our = [no(x) for x in our]
        msgs = []
        bad = 0
        if len(ref) != len(our):
            msgs.append(f"FAIL[seed={seed}] 行数 {len(ref)} vs {len(our)}")
            bad += 1
        for ln, (a, b) in enumerate(zip(ref, our)):
            if a != b:
                bad += 1
                if bad <= 10:
                    msgs.append(f"FAIL[seed={seed}] L{ln}\n  ref|{a[:220]!r}\n"
                                f"  our|{b[:220]!r}")
        n = max(len(ref), len(our))
        return seed, n, bad, msgs, t_ref, t_our

    # **并行只并行"种子之间"**：一个种子内部两侧必须串行（本侧跑的时候参考侧
    # 也在跑，两侧的 GC/内存状态就互相污染了，那是在比"谁先跑完"而不是比语义）。
    # 默认 workers=1 ⇒ 与外部化之前逐字同；开并行要连带重定 budget（见下）。
    if workers <= 1 or len(seeds) <= 1:
        results = [run_seed(s) for s in seeds]
    else:
        with ThreadPoolExecutor(max_workers=min(workers, len(seeds))) as ex:
            results = list(ex.map(run_seed, seeds))

    for seed, n, bad, msgs, t_ref, t_our in results:
        for m in msgs:
            print(m)
        total += n
        fails += bad
        print(f"seed={seed}: {n - bad}/{n} 行一致")
        # 墙钟预算：记**每个种子的两侧耗时**，慢的那一侧点名到种子。
        # **这条阈值是按串行定的**：并行下每个种子的墙钟会因为争抢而变差，
        # 直接开并行会让 SLOW 假响。所以 workers>1 时点名提醒，不静默改判据。
        if max(t_ref, t_our) > budget_s / max(len(seeds), 1):
            slow.append((seed, t_ref, t_our))

    elapsed = time.monotonic() - t_start
    print(f"== {name}: {'全部通过' if not fails else str(fails) + ' 处差异'} "
          f"== 用时 {elapsed:.1f}s（预算 {budget_s:.0f}s）")
    if slow:
        for seed, a, b in slow:
            print(f"SLOW seed={seed}：参考 {a:.1f}s / 本侧 {b:.1f}s "
                  f"——超线就是判据，去查最慢的那个用例为什么慢")
        if workers > 1:
            print(f"注意：workers={workers}，SLOW 的阈值是按**串行**定的——并行下"
                  f"每个种子的墙钟会因争抢变差。要开并行就重定 budget_s，"
                  f"别把这里的假响当成本侧变慢。")
        if not slow_ok:
            fails += len(slow)
    if keep:
        print("语料：", tmp)
    return 1 if fails else 0


def _vmflags() -> list[str]:
    return os.environ.get("VMFLAGS", "").split()
