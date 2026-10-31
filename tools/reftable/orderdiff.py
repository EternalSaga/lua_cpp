#!/usr/bin/env python3
"""orderdiff.py —— hash 可观测面的差分对拍网（ADR-0009 判据修正的回归网）。

为什么单独一张网，而不是塞进 vmdiff 语料：这个面的上游是 G->seed
（lstate.c:359），**两侧必须锁同一颗种子**才有意义。参考侧因此不能走官方
CLI（luaL_newstate → luai_makeseed，每进程随机），必须走 tools/reftable/refrun.c。
语料生成器至今禁着 pairs，所以这个面以前从未被任何网覆盖过。

覆盖四个种子/布局消费点：
  1. 短串 pairs 顺序      —— luaS_hash（lstring.c:218）→ 桶位 → luaH_next 物理序
  2. 长串 pairs 顺序      —— luaS_hashlongstr 惰性哈希（起点 hash=seed）
  3. 整数键 pairs 顺序    —— 只在"同键集 + 数组部分两侧皆空"下可比（见下）
  4. 带洞表 #t            —— hash_search（ltable.c:1241）用 seed 当随机源

**整数键顺序为什么不能跨方言对拍**（这是本轮的判据修正，别再写回去）：
  * hashpow2 = k & (size-1)，键集整体平移会**改变碰撞模式**，线性探测落位
    不是平移关系，"参考键 k ↔ 本侧键 k-1"保不住顺序；
  * 0-based 让数组部分的边界本身移动（参考装 [1,asize]，本侧装 [0,asize)），
    同一组小整数键两侧的 array/hash 归属就不同。
  所以整数键只比 #t（映射下成立，实测 126/126），顺序只在"同侧同键集"下比。

负对照（--negctl）：把参考侧换成另一颗种子重跑，**必须**出现差异。若不变，
说明这批用例压根没走到随机探测，网是空的——那才是真事故。

用法：tools/reftable/orderdiff.py [--negctl] [--keep]
"""
import os
import random
import subprocess
import sys
import tempfile

from testconfig import load_config, net_value, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
CFG = None
SEED = "0x55aa1234"          # 与本侧 Collector 默认值一致
ALT_SEED = "0xdeadbeef"      # 负对照用
TIMEOUT = 600


def init_config(argv):
    """把路径与种子搬进配置层。

    **SEED 不是一颗普通旋钮**：本侧 vmdriver 走 Collector 的默认种子，参考侧
    靠 `LUA_SEED` 环境变量指定。改配置里的 seed 必须同时改 `src/gc/lua.gc.cppm`
    与 `tools/reftable/refrun.c`，否则这张网比的是两个不同种子——差异是假的。
    """
    global CFG, SEED, ALT_SEED, TIMEOUT
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    net = CFG.net("orderdiff")
    SEED = str(net_value(CFG, "orderdiff", "seed", argv=rest, default=SEED))
    ALT_SEED = str(net_value(CFG, "orderdiff", "alt_seed", argv=rest,
                             default=ALT_SEED))
    TIMEOUT = int(net.get("timeout_s", 600))
    return rest


def paths():
    refdir = str(CFG.refdir())
    refrun = os.path.join(refdir, "refrun")
    if not os.path.exists(refrun):
        sys.exit("缺 refrun：先跑 tools/build_ref.sh")
    build = str(CFG.path("paths.build"))
    driver = os.path.join(build, "vmdriver")
    if not os.path.exists(driver):
        sys.exit(f"缺 vmdriver：{driver}（先 ./build.sh）")
    return refrun, driver


def run(cmd, seed=None):
    env = dict(os.environ)
    if seed:
        env["LUA_SEED"] = seed
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=TIMEOUT,
                       env=env)
    return r.stdout


# ---------------------------------------------------------------- 用例生成
def gen_cases():
    rnd = random.Random(20261030)
    out = []           # (标题, 参考侧源码, 本侧源码)

    # 1) 短串 pairs 顺序：不受索引基影响，两侧源码完全相同
    for n in [2, 3, 5, 8, 13, 20, 50, 100, 257]:
        for _ in range(6):
            ks = set()
            while len(ks) < n:
                ks.add("".join(rnd.choice("abcdefghij")
                               for _ in range(rnd.randint(1, 8))))
            ks = list(ks)
            rnd.shuffle(ks)
            src = "do local t = {}\n" + "".join(
                '  t["%s"] = 1\n' % k for k in ks)
            src += '  local s = "" for k in pairs(t) do s = s .. k .. "|" end\n  print(s) end\n'
            out.append(("shortstr", src, src))

    # 2) 长串（>LUAI_MAXSHORTLEN）：值当标签打，避开未实现的串库
    for n in [3, 7, 17, 33]:
        src = "do local t = {}\n"
        for i in range(n):
            key = "".join(rnd.choice("abcXYZ019")
                          for _ in range(rnd.choice([45, 200, 900])))
            src += '  t["%s"] = "v%02d"\n' % (key, i)
        src += '  local s = "" for _, v in pairs(t) do s = s .. v .. "|" end\n  print(s) end\n'
        out.append(("longstr", src, src))

    # 3) 整数键顺序：同键集 + 数组部分两侧皆空（键全大）→ 只比 hash 落位
    for n in [3, 5, 8, 13, 21, 40]:
        for _ in range(6):
            ks = sorted(set(rnd.randrange(10 ** 6, 10 ** 8) for _ in range(n)))
            if len(set(ks)) != n:
                continue
            rnd.shuffle(ks)
            src = "do local t = {}\n" + "".join("  t[%d] = 1\n" % k for k in ks)
            src += '  local s = "" for k in pairs(t) do s = s .. (k %% 1000) .. "|" end\n  print(s) end\n'
            src = src.replace("%%", "%")
            out.append(("intkey", src, src))

    # 4) 带洞表 #t：走 hash_search 的 seed 随机探测。配方是**刻意**的——
    #    先把数组部分撑到 8 且让 hash 有余量（大量稀疏大键），再往 hash 里
    #    续一段连续键 + 一个洞 + 一个"探测跳得到"的远端键。不这么摆，
    #    computesizes 会把连续键全吸进数组部分，hash_search 一次都不调
    #    （插桩实测：随机洞表 600 张 calls=0）。整数键按 k ↔ k-1 映射。
    for nbig in [300, 500, 700, 900, 1500, 2100]:
        for runlen, far in [(3, 16), (3, 14), (4, 16), (2, 17), (3, 20), (7, 16)]:
            def body(shift):
                return ("do local t = {}\n"
                        "  for i = %d, %d do t[i] = 1 end\n"
                        "  for i = 1, %d do t[i * 1000003 + %d] = 1 end\n"
                        "  for i = %d, %d do t[i] = 1 end\n"
                        "  t[%d] = 1\n"
                        "  print(#t) end\n"
                        % (1 + shift, 8 + shift, nbig, 7 + shift,
                           9 + shift, 8 + runlen + shift, far + shift))
            out.append(("hashgetn", body(0), body(-1)))

    # 5) 普通带洞表 #t（数组部分内部边界 + binsearch 路径），同样按映射
    for _ in range(120):
        hi = rnd.choice([6, 10, 14, 20, 30, 60])
        ks = sorted(set(rnd.randrange(0, hi) for _ in range(rnd.randrange(2, hi))))
        def body(shift):
            return ("do local t = {}\n"
                    + "".join("  t[%d] = 1\n" % (k + shift) for k in ks)
                    + "  print(#t) end\n")
        out.append(("holes", body(0), body(-1)))
    return out


def emit(cases, idx, attr, path):
    with open(path, "w") as f:
        for c in cases:
            f.write(c[idx])


def main(argv=None):
    argv = init_config(sys.argv[1:] if argv is None else argv)
    negctl = "--negctl" in argv
    refrun, driver = paths()
    cases = gen_cases()
    kinds = {}
    for c in cases:
        kinds[c[0]] = kinds.get(c[0], 0) + 1
    print("用例：" + "  ".join("%s=%d" % kv for kv in sorted(kinds.items())))

    tmp = tempfile.mkdtemp(prefix="orderdiff.")
    ref_src = os.path.join(tmp, "r.lua")
    our_src = os.path.join(tmp, "o.lua")
    emit(cases, 1, "ref", ref_src)
    emit(cases, 2, "ours", our_src)

    seed = ALT_SEED if negctl else SEED
    ref = run([refrun, ref_src], seed=seed)
    ours = run([driver, our_src])
    rl, ol = ref.rstrip("\n").split("\n"), ours.rstrip("\n").split("\n")
    if len(rl) != len(ol):
        print(f"行数都不对：ref {len(rl)} vs ours {len(ol)}（多半有一侧提前报错）")

    bad = [(i, a, b) for i, (a, b) in enumerate(zip(rl, ol)) if a != b]
    print(f"种子 {seed}：{len(rl)} 行，差异 {len(bad)} 行")
    for i, a, b in bad[:6]:
        print(f"  #{i} ref={a!r} ours={b!r}")

    if negctl:
        if bad:
            print(f"负对照通过：换种子后出现 {len(bad)} 处差异 → "
                  "这批用例确实走到了 seed 相关的代码路径")
            return 0
        print("负对照失败：换种子输出不变，说明用例没碰到 hash_search/luaS_hash "
              "的种子消费路径，这张网是空的")
        return 1
    if bad:
        print("== orderdiff: 有差异 ==")
        return 1
    print("== orderdiff: 全部通过 ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
