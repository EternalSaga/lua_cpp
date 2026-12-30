#!/usr/bin/env python3
"""`negctl.run()` 的超时回收：正判据 + 负对照。

**为什么要有这个文件**（2026-11-02 的现场）：每跑一次 `./test.sh negctl` 就泄漏
几条 `vmdriver`——变异让 VM 死循环，negctl 的 30s 超时先杀掉**中间那层 python**
（tablediff.py），而它自己那个 180s 的子进程超时随它一起消失，孙子 `vmdriver`
变成孤儿一直转圈吃内存。实测攒下 11 条、跑了 13 小时、共 12GB，把 21G swap 填满，
内核 OOM killer 开始杀微信和 clangd。

修法是"超时杀整个进程组"。而**一条不会变红的修复等于没修**（git:AGENTS.md §1.3），
所以这里两条都要跑：

1. **正判据**：`negctl.run()` 超时之后，孙子必须已经死了。
2. **负对照**：用修复前的写法（`subprocess.run(timeout=)`，只杀直接子进程）跑
   同一个场景，孙子必须**活着**。少了这一条，第 1 条可能是空判据——检测本身
   坏掉（比如 pid 文件没写、进程名拼错）也会"看到孙子不见了"而报绿。

负对照泄漏的那个 sleep 由本脚本自己收尾，别把它变成新的泄漏源。
"""

import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import negctl  # noqa: E402


def spawn_cmd(pidfile):
    """直接子进程挂住（触发超时），同时留一个同组的孙子也挂住。

    非交互 `sh` 不开 job control ⇒ `&` 起的孙子**和父进程同进程组**，这正是
    泄漏的形状：杀父不杀组，孙子就归 systemd 了。
    """
    return ["sh", "-c",
            f"sleep 300 & echo $! > {pidfile}; sleep 300"]


def grandchild_alive(pidfile):
    try:
        pid = int(open(pidfile).read().strip())
    except (OSError, ValueError):
        return None  # 孙子压根没起来 ⇒ 场景无效，两种写法都不算数
    return os.path.exists(f"/proc/{pid}"), pid


def run_fixed(cmd, timeout):
    """修复后的写法。negctl.run 返回 (rc, 输出)，这里只取 rc。"""
    return negctl.run(cmd, timeout=timeout)[0]


def run_old_way(cmd, timeout):
    """修复前的写法，原样抄一份做负对照。"""
    try:
        subprocess.run(cmd, capture_output=True, timeout=timeout,
                       stdin=subprocess.DEVNULL)
    except subprocess.TimeoutExpired:
        return 124
    return 0


def scenario(label, runner):
    """跑一个"超时必发生"的场景，返回 (退出码, 孙子是否还活着)。"""
    pidfile = f"/tmp/opencode/.procreap_{label}_{os.getpid()}.pid"
    try:
        rc = runner(spawn_cmd(pidfile), 1)
        # 给一点时间：孤儿要等内核回收 + 重新挂父，但 /proc 条目是立刻消失的
        time.sleep(0.3)
        alive = grandchild_alive(pidfile)
    finally:
        # 负对照会真的留下一个 sleep 300，必须收掉
        try:
            if os.path.exists(pidfile):
                os.kill(int(open(pidfile).read().strip()), 9)
        except (OSError, ValueError):
            pass
        try:
            os.unlink(pidfile)
        except OSError:
            pass
    return rc, alive


def spawn_orphan(exe, args):
    """起一个进程并让它**变孤儿**（中间层立刻退出 ⇒ 孙子被 systemd 收养）。

    这就是泄漏的真实形状：negctl 杀掉的是中间那层 python，不是孙子。
    """
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:                       # 中间层：生完就走，不等
        try:
            q, qe = os.pipe()
            if os.fork() == 0:
                os.setsid()
                os.close(q)
                os.execv(exe, [exe, *args])
                os._exit(127)
            os.close(q)
            os.write(qe, str(os.getpid()).encode())  # 占位，父层不读
            os.close(qe)
        finally:
            os._exit(0)
    os.close(r)
    os.waitpid(pid, 0)                 # 中间层一死，孙子就成了孤儿
    time.sleep(0.4)                    # 等它被重新挂父
    # 孙子的 pid 只能从进程表里找（execv 之后没法回传）：按 exe 路径捞最新的那个
    cands = []
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        try:
            if os.path.realpath(f"/proc/{d}/exe") == exe:
                cands.append(int(d))
        except OSError:
            continue
    return max(cands) if cands else None


def scenario_sweep(fails):
    """清扫器的正判据 + 负对照：孤儿要杀，**活着的后代绝不能杀**。"""
    fake = os.path.join(negctl.ROOT, "build", "zz_fake_probe")
    if not os.path.exists(fake):
        import shutil
        os.makedirs(os.path.dirname(fake), exist_ok=True)
        shutil.copy("/bin/sleep", fake)
    saved = negctl.STRAY_MIN_AGE_S
    negctl.STRAY_MIN_AGE_S = 0         # 真孤儿要跑 5 分钟才算，测试里不等
    try:
        # 正判据：孤儿必须被杀
        orph = spawn_orphan(fake, ["300"])
        if orph is None:
            fails.append("清扫场景无效：孤儿没起来")
            return
        n, _ = negctl.sweep_strays("清扫正判据")
        time.sleep(0.3)
        if n < 1 or os.path.exists(f"/proc/{orph}"):
            fails.append(f"孤儿 pid={orph} 没被清扫（报 {n} 条）⇒ 兜底是空的")
        else:
            print(f"  ✓ 清扫正判据：孤儿 pid={orph} 被回收")

        # 负对照：我们自己的后代（同 exe）必须活着。少了这一条，"清扫器杀光了
        # 所有匹配进程"也算通过——那它会在下一次真跑的时候把在跑的探针全端掉。
        live = subprocess.Popen([fake, "300"], start_new_session=False)
        try:
            n2, _ = negctl.sweep_strays("清扫负对照")
            time.sleep(0.2)
            if live.poll() is not None:
                fails.append(f"负对照失败：清扫器杀掉了**本次运行的后代** "
                             f"pid={live.pid}（真跑时会端掉在跑的探针）")
            else:
                print(f"  ✓ 清扫负对照：本次运行的后代 pid={live.pid} 未被误杀")
        finally:
            live.kill()
            live.wait()
    finally:
        negctl.STRAY_MIN_AGE_S = saved


def main():
    fails = []

    rc, alive = scenario("fixed", run_fixed)
    if alive is None:
        fails.append("场景无效：孙子没起来（正判据没有意义）")
    else:
        if rc != 124:
            fails.append(f"[修复版] 期望超时 rc=124，实得 {rc}")
        if alive[0]:
            fails.append(f"[修复版] 超时之后孙子 pid={alive[1]} 还活着 ⇒ "
                         "进程组没被杀干净（这就是那 12GB 泄漏的来源）")
        else:
            print(f"  ✓ 修复版：超时后孙子 pid={alive[1]} 已随整组回收")

    rc, alive = scenario("oldway", run_old_way)
    if alive is None:
        fails.append("场景无效（负对照）：孙子没起来 ⇒ 正判据可能是空判据")
    elif not alive[0]:
        fails.append(f"[负对照] 旧写法下孙子 pid={alive[1]} 竟然也死了 ⇒ "
                     "检测本身是假的，正判据不算数")
    else:
        print(f"  ✓ 负对照：旧写法（只杀直接子进程）确实留下孤儿 "
              f"pid={alive[1]} ⇒ 检测有效")

    scenario_sweep(fails)

    if fails:
        for f in fails:
            print(f"  ✗ {f}")
        return 1
    print("== procreap_selftest: 全过 ==")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
