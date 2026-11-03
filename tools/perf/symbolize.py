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
import collections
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
    out = subprocess.run(["addr2line", "-f", "-C", "-i", "-a", "-p", "-e", binary] + addrs,
                         capture_output=True, text=True, check=True).stdout
    recs = parse(out, addrs)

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
