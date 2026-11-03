#!/usr/bin/env python3
"""把 prof 采到的原始 RIP 聚成 源行 / 函数 两级热点表。

用法: symbolize.py <samples.txt> <binary> [--lines=N] [--filter=子串]

addr2line -i 会展开内联链，`-p` 把每层压成一行、**记录以地址行开始**：
    0x407f31: lua::vm::execute(...) at lua.vm.cppm:2056
    0x4a1d9b: std::vector<...>::operator[](...) at stl_vector.h:1254
     (inlined by) lua::state::VM::s(int) at lua.state.cppm:600
第一层是真正执行的那条机器码（最内联），后面是包住它的函数。所以
"按源行"看最内层，"按函数"看**最外层**（否则热点全被记到 STL 头上）。
"""
import bisect
import collections
import os
import re
import subprocess
import sys


def parse(out, addrs):
    """addr2line -a -i -p 的输出 → {地址: [(函数, 位置) 由内到外]}"""
    recs, key = collections.defaultdict(list), None
    for ln in out.splitlines():
        m = re.match(r"^0x([0-9a-f]+):(.*)$", ln)
        if m:
            key = "%x" % int(m.group(1), 16)
            body = m.group(2).strip()
        elif ln.strip().startswith("(inlined by)"):
            body = ln.split("(inlined by)", 1)[1].strip()
        else:
            continue
        if key is None:
            continue
        fn, sep, loc = body.rpartition(" at ")
        recs[key].append((fn.strip(), loc.strip()) if sep else (body, "?"))
    return recs


def load_maps(samples_path):
    """`<samples>.maps` → [(起, 止, 路径, 该文件最低映射起址)]（只要可执行段）。

    没有这份表，libc/libstdc++ 里的样本在 addr2line 眼里全是 `??:0`——
    "pcall 格 46% 的时间"就会整个看不见。
    """
    p = samples_path + ".maps"
    if not os.path.exists(p):
        return []
    rows = []
    for ln in open(p):
        parts = ln.split(maxsplit=5)
        if len(parts) < 6 or "x" not in parts[1]:
            continue
        lo, hi = (int(v, 16) for v in parts[0].split("-"))
        rows.append((lo, hi, parts[5].strip(), int(ln.split("-")[0], 16)))
    low = {}
    for lo, _hi, path, _b in rows:
        low[path] = min(low.get(path, lo), lo)
    return [(lo, hi, path, low[path]) for lo, hi, path, _ in rows]


def resolve_module(addrs, maps):
    """共享库地址 → 函数名（按"不超过它的最大导出符号"，够定位到函数就收）。"""
    out = {}
    bymod = {}
    for a in addrs:
        hit = next(((lo, hi, p, base) for lo, hi, p, base in maps if lo <= a < hi), None)
        if hit is None:
            out[a] = "[未映射]"
            continue
        bymod.setdefault(hit[2], []).append((a, hit[0], hit[3]))
    for mod, items in bymod.items():
        try:
            r = subprocess.run(["nm", "-D", "--defined-only", mod],
                               capture_output=True, text=True)
        except OSError:
            continue
        syms = []
        for ln in r.stdout.splitlines():
            f = ln.split(maxsplit=2)
            if len(f) == 3 and f[1] in "TtWwiI":
                try:
                    syms.append((int(f[0], 16), f[2]))
                except ValueError:
                    pass
        syms.sort()
        starts = [s for s, _ in syms]
        for a, _lo, base in items:
            want = a - base          # 减掉加载基址 → 文件里的 vaddr
            i = bisect.bisect_right(starts, want) - 1
            name = syms[i][1] if i >= 0 else "[未知]"
            out[a] = f"{name}  <{os.path.basename(mod)}>"
    return out


def main():
    samples_path, binary = sys.argv[1], sys.argv[2]
    arg = lambda name, dflt: (sys.argv[sys.argv.index(name) + 1]
                              if name in sys.argv else dflt)
    want, filt = int(arg("--lines", 30)), arg("--filter", "")

    cnt = collections.Counter()
    with open(samples_path) as f:
        for ln in f:
            ln = ln.strip()
            if ln and ln != "overflow":
                cnt[ln] += 1
    if not cnt:
        print("没有采样")
        return 1
    addrs = sorted(cnt)
    maps = load_maps(samples_path)
    out = subprocess.run(["addr2line", "-f", "-C", "-i", "-a", "-p", "-e", binary] + addrs,
                         capture_output=True, text=True, check=True).stdout
    recs = parse(out, addrs)
    # addr2line 认不出的（共享库），拿 maps 分桶后按导出符号认。
    # 注意：addr2line 对陌生地址会给出 `?? at ??:0` 这种**非空但无意义**的记录，
    # 所以判据是"最内层函数名是 ??"，不是"没有记录"。
    mystery = [a for a in addrs
               if not recs.get(a) or recs[a][0][0].startswith("??")]
    if maps and mystery:
        named = resolve_module([int(a, 16) for a in mystery], maps)
        for a in mystery:
            n = named.get(int(a, 16))
            if n:
                recs[a] = [(n, "?")]

    total = sum(cnt.values())
    lines, funcs = collections.Counter(), collections.Counter()
    for a, n in cnt.items():
        chain = recs.get(a.replace("0x", "")) or recs.get(a) or [(f"?{a}", "?")]
        fn, loc = chain[0]
        if filt and filt not in f"{fn} {loc} {chain[-1][0]}":
            continue
        lines[f"{loc.split('/')[-1]:<34} {fn[:66]}"] += n
        funcs[chain[-1][0][:108]] += n

    print(f"样本 {total}（过滤后 {sum(lines.values())}）\n=== 按源行（最内层）===")
    for k, n in lines.most_common(want):
        print(f"{100.0*n/total:6.2f}%  {n:6d}  {k}")
    print("\n=== 按函数（最外层，含其内联）===")
    for k, n in funcs.most_common(18):
        print(f"{100.0*n/total:6.2f}%  {n:6d}  {k}")
    return 0


sys.exit(main())
