#!/usr/bin/env python3
"""negctl.py —— 负对照编排器（M5b-2b 缺口 ⑥）。

**要回答的问题只有一个：这些网真的会响吗？** 一个不可能失败的检查比没有检查
更糟——它造出假的信心。本轮已经实证过两次这种假信心：
  * `check_invariant` 的 `fail_inv` 是 assert，而两个构建都带 -DNDEBUG，
    于是"有三色不变式自检"这句话从 M1 起就是空的；
  * T31d 自己踩的 UAF 在**常规构建里 PASS**（释放的内存还留着旧字节）。
所以本脚本必须跑 **asan 构建**，且必须跑**语料**——只跑 `build/` 的单测会给出
假的"机制已覆盖"（M5b-2a 那个开态上值 UAF：4000 例里 121 例命中，单测零抓）。

做法：逐个把"某个机制"摘掉（源码级变异），重建 asan，跑一组探针，
**每个探针都必须失败**。哪个变异没人抓到，就是盲区，直接报出来。

用法：
  tools/reftable/negctl.py                 # 跑全部变异（慢：每个一次增量重建）
  tools/reftable/negctl.py --only=upval    # 只跑名字含 upval 的
  tools/reftable/negctl.py --list
探针脚本（bar3 那种"白对象只活在没被扫的槽里"的形状）由本文件生成，不依赖
/tmp 里的历史产物。

**本工具已经推翻过一条结论**，值得留在这里：上一轮我写"自检必须挂在 step()
之前，否则 GC 会把违规擦掉"，依据是"换顺序后负对照不响"。但那个探针用的是
`bar.lua`（白元表挂在**当前帧的槽**里），而 `--gc-stress` 会把 top 抬到
`ci->top`，当前帧槽位全是根——**那个形状在两种顺序下都不响**。对照实测：
摘掉元表屏障后 `bar.lua` 前/后都是 0，`bar3.lua` 前/后都是 SIGABRT。
**顺序不承重，承重的是白对象的可达形状。** 所以这里没有"顺序"这条变异：
它不是任何网的保护对象。教训写死：**观察到一次失败，先问换个形状还成立吗**。
"""
import argparse
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
ASAN = os.environ.get("NEGCTL_BUILD", os.path.join(ROOT, "build-asan"))

# ---------------------------------------------------------------- 探针
# 探针 = (名字, 命令, 期望)。期望 "fail" 表示这个机制被摘掉后它必须失败。
def probes(tmp):
    drv = os.path.join(ASAN, "vmdriver")
    return [
        ("gc_tests", [os.path.join(ASAN, "gc_tests")], "fail"),
        ("vm_tests", [os.path.join(ASAN, "vm_tests")], "fail"),
        # 元表漏屏障的形状：新元表只活在**被调函数的帧槽**里。
        # 不能写成 `setmt(t, {})` 直挂——--gc-stress 的块会把 top 抬到
        # ci->top（ldo.c:455），当前帧的临时槽于是全成了根，下一次 step 就把
        # 那个白元表标了，漏屏障被掩盖。放进被调帧、返回后只剩 t->metatable
        # 这一条引用，违规才活得过一次标记。
        ("bar3-inv", [drv, "--gc-stress", "--inv-check",
                      os.path.join(tmp, "bar3.lua")], "fail"),
        ("bar4-inv", [drv, "--gc-stress", "--inv-check",
                      os.path.join(tmp, "bar4.lua")], "fail"),
        ("bar5-inv", [drv, "--gc-stress", "--inv-check",
                      os.path.join(tmp, "bar5.lua")], "fail"),
        # **不设"只开 --inv-check、不开 --gc-stress"那种探针**：实测它是空转的
        # （本工具第一轮跑出来的）。不推 GC 时状态几乎恒为 Pause，而 Pause 期
        # 所有对象都是白的——自检压根没黑对象可查。所以 --inv-check 必须和
        # --gc-stress 成对出现，单独挂它等于挂了一张不会响的网。
        # 语料：预言机是参考，不是我们的断言。这是唯一能抓"值比对天生失明"
        # 那类 bug 的探针（开态上值 UAF 就靠它）。
        ("corpus-stress", None, "fail"),
        ("corpus-plain", None, "fail"),
    ]


BAR4 = """local t = {}
t[1] = "x"
local function put(o, v) o.k = v end
for i = 0, 60 do
  put(t, {})
end
print("done")
"""

BAR5 = """local t = {}
t[1] = "x"
local function put(o, k) o[k] = 1 end
for i = 0, 60 do
  put(t, {})
end
print("done")
"""

BAR3 = """local t = {}
t[1] = "x"
local function attach(o) setmt(o, {}) end
for i = 0, 60 do
  attach(t)
end
local u = {}
local function add(o, v) o[1] = v end
for i = 0, 60 do
  add(u, {})
end
print("done")
"""


def run(cmd, env=None, timeout=1800):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, env=env,
                           timeout=timeout)
        return r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return 124, "TIMEOUT"


# ---------------------------------------------------------------- 变异表
# 每条：name / 文件 / 原文 / 替换 / claim（这个机制凭什么不可省）
MUTATIONS = [
    dict(
        name="metatable-barrier",
        file="src/gc/lua.gc.cppm",
        old="    if (mt != nullptr) barrier_gc(obj2gco(t), obj2gco(mt));",
        new="    // NEGCTL: 摘掉元表前向屏障",
        claim="set_metatable 的前向屏障：黑表挂白元表不补标 → 元表被回收",
        probes=["bar3-inv", "gc_tests"],
    ),
    dict(
        name="array-barrier",
        file="src/gc/lua.gc.cppm",
        old="    barrier(obj2gco(t), &t->array[i]);",
        new="    // NEGCTL: 摘掉数组槽屏障",
        claim="set_array 的写屏障（T5b 的靶子）",
        # **语料抓不到它，而且不是语料的错**：set_array 的两个调用点是表构造器
        # SETLIST 与 OP_SETLIST，被写进去的对象此刻全躺在**栈槽**里——栈是根，
        # 下一次 step 就把它们标了，屏障省不省观测不出差别。这和 bar.lua 那种
        # 形状被 --gc-stress 掩盖是同一个机制（见文件头）。
        # 所以这条只有单测抓得住（gc_tests T5b：full_gc 之后造非根对象再写）。
        # 推论进 ①：语料要真能扫屏障，得专门造"黑对象接收一个不在任何根上的
        # 新对象"的形状，现在的生成器产不出来。
        probes=["gc_tests"],
    ),
    dict(
        name="hash-value-barrier",
        file="src/gc/lua.gc.cppm",
        old="    barrier_back(obj2gco(t), &v);  // 值屏障（C 在 OP_SETTABLE 层做）",
        new="    // NEGCTL: 摘掉哈希值后向屏障",
        claim="t_set 新键插入的哈希值后向屏障：黑表收白值不重访 → 值被回收",
        probes=["bar4-inv"],
    ),
    dict(
        name="hash-key-barrier",
        file="src/gc/lua.gc.cppm",
        old="    barrier_back(obj2gco(t), &key);  // C: luaC_barrierback(t, key)",
        new="    // NEGCTL: 摘掉哈希键后向屏障",
        claim="newkey 的 luaC_barrierback(t, key)：黑表收白键不重访 → 键被回收，"
              "表里留下死键",
        probes=["bar5-inv"],
    ),
    dict(
        name="upval-unlink",
        file="src/state/lua.state.cppm",
        old="      if (uv->is_open() && uv->owner != nullptr) {",
        new="      if (false && uv->is_open() && uv->owner != nullptr) {",
        claim="开态上值释放时摘链（luaF_unlinkupval）：M5b-2a 的真 bug，"
              "4000 例里 121 例命中，值比对单测零抓到——**只有 asan+语料抓得到**",
        probes=["corpus-stress", "corpus-plain"],
    ),
    dict(
        name="stress-topraise",
        file="src/vm/lua.vm.cppm",
        old="      if (saved < frame_top) vm.top() = frame_top;",
        new="      // NEGCTL: 不抬 top",
        claim="推进 GC 前把 top 抬到 ci->top（ldo.c:455）：不抬则 traverse_thread "
              "把活局部清成 nil",
        probes=["corpus-stress"],
    ),
]


def patches_of(m):
    """统一成 [(file, old, new), ...]；单 patch 的简写也走同一条路。"""
    if "patches" in m:
        return m["patches"]
    return [(m["file"], m["old"], m["new"])]


def apply_mut(m, root):
    for rel, old, new in patches_of(m):
        path = os.path.join(root, rel)
        s = open(path).read()
        if s.count(old) != 1:
            raise RuntimeError(f"{m['name']}: {rel} 锚点出现 "
                               f"{s.count(old)} 次，不唯一")
        open(path, "w").write(s.replace(old, new, 1))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default=None)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--seeds", default="1-3")
    ap.add_argument("--per", default="80")
    a = ap.parse_args()

    muts = [m for m in MUTATIONS
            if a.only is None or a.only in m["name"]]
    if a.list:
        for m in muts:
            print(f"{m['name']:22s} {m['claim']}")
        return 0
    if not os.path.exists(os.path.join(ASAN, "vmdriver")):
        sys.exit(f"缺 asan 构建 {ASAN}（先 ./build.sh asan）")

    tmp = tempfile.mkdtemp(prefix="negctl.")
    for name, src in (("bar3.lua", BAR3), ("bar4.lua", BAR4),
                      ("bar5.lua", BAR5)):
        open(os.path.join(tmp, name), "w").write(src)

    results, touched = {}, {}
    try:
        for m in muts:
            plist = patches_of(m)
            orig = {rel: open(os.path.join(ROOT, rel)).read()
                    for rel, _, _ in plist}
            print(f"\n=== 变异 {m['name']}：{m['claim']}")
            try:
                apply_mut(m, ROOT)
                r = subprocess.run(["ninja", "-C", ASAN, "-j8"],
                                   capture_output=True, text=True, timeout=3600)
                if r.returncode != 0:
                    print("  重建失败：\n" + "\n".join(
                        l for l in r.stdout.split("\n") if "error:" in l)[:800])
                    results[m["name"]] = {"build": "FAIL"}
                    continue
                touched[m["name"]] = dict(orig)
                caught = {}
                wanted = set(m.get("probes", [])) | set(m.get("blind", []))
                for name, cmd, _ in probes(tmp):
                    if name not in wanted:
                        continue
                    if cmd is None:
                        env = dict(os.environ, LUACPP_BUILD=ASAN)
                        flags = ["--gc-stress", "--inv-check=8"] \
                            if name == "corpus-stress" else []
                        if flags:
                            env["VMFLAGS"] = " ".join(flags)
                        cmd = [sys.executable,
                               os.path.join(HERE, "vmdiff.py"),
                               f"--seeds={a.seeds}", f"--per={a.per}"]
                        rc, out = run(cmd, env=env)
                    else:
                        rc, out = run(cmd)
                    want = "blind" not in m or name not in m.get("blind", [])
                    ok = (rc != 0) == want
                    caught[name] = ok
                    tag = ("抓到" if rc != 0 else "漏了") if want else \
                          ("如期变瞎" if rc == 0 else "不该还响!")
                    print(f"  {'✓' if ok else '✗ 盲区':4s} {name}：{tag}"
                          f"（退出 {rc}）")
                    if not ok:
                        print("     输出尾部: " + out.strip()[-160:].replace("\n", " / "))
                results[m["name"]] = caught
            finally:
                for rel, text in orig.items():
                    open(os.path.join(ROOT, rel), "w").write(text)
                subprocess.run(["ninja", "-C", ASAN, "-j8"],
                               capture_output=True, timeout=3600)
    except KeyboardInterrupt:
        print("\n中断——正在恢复源码…")
        for name, files in touched.items():
            for rel, text in files.items():
                open(os.path.join(ROOT, rel), "w").write(text)
        raise

    print("\n================ 负对照汇总 ================")
    blind = 0
    for m in muts:
        r = results.get(m["name"], {})
        if m.get("blind") and r:
            bad = [k for k, v in r.items() if not v]
            if bad:
                blind += len(bad)
                print(f"  {m['name']:22s} 反向断言失败：{' '.join(bad)} 没变瞎")
            else:
                print(f"  {m['name']:22s} 反向断言成立：{' '.join(m['blind'])} "
                      f"如预期变瞎 ✓（说明那张网确实依赖这个顺序）")
            continue
        if not r:
            print(f"  {m['name']:22s} 未跑成（构建失败？）")
            continue
        missed = [k for k, v in r.items() if not v]
        if not r and m.get("blind"):
            print(f"  {m['name']:22s} 反向断言：{' '.join(m['blind'])} 已变瞎 ✓")
            continue
        if missed:
            blind += len(missed)
            print(f"  {m['name']:22s} 盲区：{' '.join(missed)} 没抓到")
        else:
            print(f"  {m['name']:22s} 全部探针响应 ✓")
    print("==========================================")
    if blind:
        print(f"{blind} 处盲区：这些机制被摘掉后没有网会响")
        return 1
    print("每个被摘掉的机制都有网响应")
    return 0


if __name__ == "__main__":
    sys.exit(main())
