#!/usr/bin/env python3
"""**单操作**微扫描：找"比值特别差的那一个操作"，而不是"整段程序慢多少"。

为什么要有它：run_bench 量的是混合负载，一个 20x 的操作会摊成 1.2x 看不见——
`coroutine.create`（本侧曾比参考慢 20 倍）就是这张表找出来的。这里每格只做
一个操作 N 次，报 **ns/op**。

语料两侧同一份源码，只差基常量 B（本侧 0 / 参考 1）。

用法: python3 tools/perf/micro_ops.py [本侧二进制]     环境变量 MICRO_N 改迭代数
"""
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
REF_LUA = os.path.join(open(os.path.join(ROOT, "tools", ".refdir")).read().strip(),
                       "src", "lua")
OUR_LUA = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "luacpp")
N = int(os.environ.get("MICRO_N", "200000"))

# 每格：源码（{N} 迭代数、{B} 索引基）+ 实际"操作次数"（有的太便宜，摊薄了才量得准）
OPS = {
    "co_create": ("""
local f = function() return 1 end
local s = 0
for i = 1, {N} do local co = coroutine.create(f) if co then s = s + 1 end end
print(s)""", 1),
    "co_resume": ("""
local co = coroutine.create(function() while true do coroutine.yield(1) end end)
local s = 0
for i = 1, {N} do local ok, v = coroutine.resume(co) s = s + v end
print(s)""", 1),
    "pcall_ok": ("""
local function f(x) return x end
local s = 0
for i = 1, {N} do local ok, v = pcall(f, i) s = s + v end
print(s)""", 1),
    "error_throw": ("""
local function boom() error("boom") end
local s = 0
for i = 1, {N} do
  local ok, e = pcall(boom)
  if not ok then s = s + 1 end
end
print(s)""", 20),
    "setmetatable": ("""
local mt = {}
local s = 0
for i = 1, {N} do local t = setmetatable({}, mt) if t then s = s + 1 end end
print(s)""", 1),
    "newtable_empty": ("""
local s = 0
for i = 1, {N} do local t = {} if t then s = s + 1 end end
print(s)""", 1),
    "table_insert": ("""
local s = 0
for r = 1, {N} do
  local t = {}
  for i = 1, 50 do table.insert(t, i) end
  s = s + #t
end
print(s)""", 50),
    "tostring_num": ("""
local s = 0
for i = 1, {N} do local t = tostring(i) s = s + #t end
print(s)""", 1),
    "tonumber_str": ("""
local k = {}
for i = 0, 999 do k[i] = tostring(i) end
local s = 0
for i = 1, {N} do s = s + tonumber(k[i % 1000]) end
print(s)""", 1),
    "str_byte_sub": ("""
local t = "hello world, this is a probe string"
local s = 0
for i = 1, {N} do s = s + string.byte(t, i % 29 + {B}) + #string.sub(t, 3, 6) end
print(s)""", 1),
    "closure_new": ("""
local s = 0
for i = 1, {N} do
  local function g() return i end
  s = s + g()
end
print(s)""", 1),
    "select_count": ("""
local function v(...) return select('#', ...) end
local s = 0
for i = 1, {N} do s = s + v(1, 2, 3, 4) end
print(s)""", 1),
    "recursion": ("""
local function down(n) if n <= 0 then return 0 end return 1 + down(n - 1) end
local s = 0
for i = 1, {N} do s = s + down(50) end
print(s)""", 50),
    "next_iter": ("""
local t = {}
for i = 0, 63 do t[i + {B}] = i end
local s = 0
for r = 1, {N} do
  for k, v in next, t do s = s + v end
end
print(s)""", 64),
    "rawget_set": ("""
local t = {}
for i = 0, 31 do t[i + {B}] = i end
local s = 0
for i = 1, {N} do
  rawset(t, i % 32 + {B}, i)
  s = s + rawget(t, i % 32 + {B})
end
print(s)""", 1),
    "gc_count": ("""
local s = 0
for i = 1, {N} do s = s + (collectgarbage("count") > 0 and 1 or 0) end
print(s)""", 10),
}


def render(src, base, loop):
    # {N} = 迭代数（贵的操作摊薄到 N//div），{B} = 索引基
    return src.replace("{B}", str(base)).replace("{N}", str(loop))


def run(binary, path):
    best, out, rc = 1e9, "", 0
    for _ in range(3):
        t0 = time.perf_counter()
        p = subprocess.run([binary, path], capture_output=True, text=True, timeout=600)
        best = min(best, time.perf_counter() - t0)
        out, rc = p.stdout.strip(), p.returncode
    return best, out, rc


def main():
    tmp = tempfile.mkdtemp(prefix="micro")
    rows, bad = [], []
    for name, (src, div) in OPS.items():
        loop = N // div
        rp, op = os.path.join(tmp, name + "_ref.lua"), os.path.join(tmp, name + "_our.lua")
        open(rp, "w").write(render(src, 1, loop))
        open(op, "w").write(render(src, 0, loop))
        run(OUR_LUA, op)                       # 预热：让两侧都吃到页缓存
        tr, outr, rc = run(REF_LUA, rp)
        to, ourr, rc2 = run(OUR_LUA, op)
        if rc or rc2 or outr != ourr:
            bad.append(f"{name}: rc={rc}/{rc2} ref={outr[:24]!r} our={ourr[:24]!r}")
            continue
        rows.append((to / tr, name, tr, to, loop))
    print(f"{'操作':<16} {'参考 ns/op':>12} {'本侧 ns/op':>12} {'比值':>9}")
    print("-" * 52)
    for ratio, name, tr, to, iters in sorted(rows, reverse=True):
        print(f"{name:<16} {1e9 * tr / iters:12.1f} {1e9 * to / iters:12.1f} {ratio:9.2f}x")
    if bad:
        print("\n无效格子：")
        for b in bad:
            print("  " + b)


main()
