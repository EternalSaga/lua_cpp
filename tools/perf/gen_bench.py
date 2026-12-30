#!/usr/bin/env python3
"""生成**索引基中立**的性能语料。

为什么不用 dialect_trans.py：那是 M8 的验收预言机，带人工分支表（sort.lua 当场
转换失败被丢掉），拿它当基准工具会把"VM 慢"和"转换器歪"混成一个数。

这里的规矩是 git:AGENTS.md §6 的那条：两侧跑**同一份源码**，只差一个基常量 B
（本侧 B=0、参考侧 B=1）。所有"跟着索引基走"的形状一律写成 `i - 1 + B` /
`select(B, ...)` / `sub(s, B, B+2)`，于是两侧执行的**指令条数逐条相同**
（已用计数钩子实测：5 个形状两侧计数完全一致）。

校验和相等 = 两侧做的是同一份工作；不相等就报出来，不进汇总。
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.environ.get("PERF_GEN", os.path.join("/tmp", "opencode", "perf", "gen"))
# 每个语料：名字 → (源码, 是否需要 B)。源码里用 {B} 占位。
BENCH = {}


def bench(name):
    def deco(f):
        BENCH[name] = f()
        return f
    return deco


@bench("loop")            # 纯分发骨架：FORLOOP + 整数加/模
def _():
    return """
local s = 0
for i = 1, {N} do s = s + i % 7 end
print(s)
"""


@bench("empty")           # 只有 FORLOOP + MOVE：分发骨架的下界
def _():
    return """
local s = 0
for i = 1, {N} do s = s end
print(s)
"""


@bench("call")            # Lua→Lua 调用
def _():
    return """
local function f(x) return x + 1 end
local s = 0
for i = 1, {N} do s = f(s) end
print(s)
"""


@bench("arith_int")       # 整数算术（不碰元表）
def _():
    return """
local a, b, c = 3, 7, 11
local s = 0
for i = 1, {N} do
  a = a + i; b = b * 3; c = c - a
  s = s + (a % 13) + (b // 5)
end
print(s + c)
"""


@bench("arith_float")     # 浮点算术
def _():
    return """
local x = 1.5
local s = 0.0
for i = 1, {N} do
  x = x * 1.000001 + 0.5
  s = s + x / 3.0
end
print(string.format("%.4f", s))
"""


@bench("array")           # 整数键读数组部分
def _():
    return """
local t = {}
for i = 0, 999 do t[i + {B}] = i * 2 end
local s = 0
for r = 1, {R} do
  for i = 0, 999 do s = s + t[i + {B}] end
end
print(s)
"""


@bench("field")           # 常量字段读写（哈希部分 + 串键 intern 命中）
def _():
    return """
local o = {alpha = 1, beta = 2, gamma = 3}
local s = 0
for i = 1, {N} do
  o.alpha = o.beta + o.gamma
  s = s + o.alpha
end
print(s)
"""


@bench("newtable")        # 建表 + 数组追加 + GC 压力
def _():
    return """
local s = 0
for i = 1, {N} do
  local t = {i, i + 1, i + 2}
  t[2 + {B}] = i
  s = s + t[0 + {B}] + t[1 + {B}]
end
print(s)
"""


@bench("closure")         # 闭包创建 + upvalue 读写
def _():
    return """
local function counter()
  local n = 0
  return function() n = n + 1 return n end
end
local s = 0
for i = 1, {N} do
  local inc = counter()
  inc(); inc(); inc()
  s = s + inc()
end
print(s)
"""


@bench("concat")          # 字符串拼接（内建串 + 短命字符串分配）
def _():
    return """
local s = 0
for i = 1, {N} do
  local a = "val" .. i
  s = s + #a
end
print(s)
"""


@bench("format")          # 数字 → 字符串
def _():
    return """
local s = 0
for i = 1, {N} do
  s = s + #string.format("%d|%5.2f", i, i / 7)
end
print(s)
"""


@bench("pattern")         # 模式匹配器
def _():
    return """
local text = "the quick brown fox jumps over the lazy dog 42"
local n = 0
for r = 1, {R} do
  for w in text:gmatch("%a+") do n = n + 1 end
  local a, b = text:find("lazy")
  n = n + (b - a + {B})
end
print(n)
"""


@bench("pairs")           # next 遍历（只累加，不比顺序）
def _():
    return """
local t = {}
for i = 0, 199 do t["k" .. (i + {B})] = i end
local s = 0
for r = 1, {R} do
  for _, v in pairs(t) do s = s + v end
end
print(s)
"""


@bench("meta")            # 元表分派
def _():
    return """
local mt = {__index = function(t, k) return #k end}
local base = setmetatable({}, mt)
local s = 0
for i = 1, {N} do s = s + base.field end
local Vec = {}
Vec.__index = Vec
Vec.__add = function(a, b)
  return setmetatable({a[0 + {B}] + b[0 + {B}], a[1 + {B}] + b[1 + {B}]}, Vec)
end
local v = setmetatable({1, 2}, Vec)
local w = setmetatable({3, 4}, Vec)
local acc = setmetatable({0, 0}, Vec)
for i = 1, {M} do acc = acc + v + w end
print(s + acc[0 + {B}])
"""


@bench("coroutine")       # 协程切换
def _():
    return """
local total = 0
for rep = 1, {R} do
  local co = coroutine.create(function(n)
    local s = 0
    for i = 1, n do s = s + i if i % 50 == 0 then coroutine.yield(s) end end
    return s
  end)
  while true do
    local ok, v = coroutine.resume(co, 2000)
    if not ok or v == nil then break end
    total = total + v
  end
end
print(total)
"""


@bench("pcall")           # 保护调用
def _():
    return """
local function risky(n) if n % 50 == 0 then error("boom") end return n end
local s, e = 0, 0
for i = 1, {N} do
  local ok, v = pcall(risky, i)
  if ok then s = s + v else e = e + 1 end
end
print(s, e)
"""


@bench("vararg")          # select / ... 转发
def _():
    return """
local function sum(...)
  local s, n = 0, select('#', ...)
  for i = 1, n do s = s + select(i - 1 + {B}, ...) end
  return s
end
local function fwd(...) return sum(...) end
local s = 0
for i = 1, {N} do s = s + fwd(i, i + 1, i + 2, i + 3) end
print(s)
"""


@bench("fib")             # 递归 + 分支
def _():
    return """
local function fib(n) if n < 2 then return n end return fib(n-1) + fib(n-2) end
local s = 0
for i = 1, 26 do s = s + fib(i) end
print(s)
"""


@bench("startup")         # 进程启动 + 建 VM + 开库 + 编译一个空 chunk
def _():
    return """
print(1)
"""


SCALE = {"loop": 4000000, "empty": 8000000, "call": 2000000, "arith_int": 2000000,
         "arith_float": 3000000, "array": 400000, "field": 2000000,
         "newtable": 300000, "closure": 400000, "concat": 400000,
         "format": 200000, "pattern": 4000000, "pairs": 4000000,
         "meta": 2000000, "coroutine": 400000, "pcall": 2000000,
         "vararg": 2000000, "fib": 1, "startup": 1}
# startup 天生只有 1ms（进程启动 + 建 VM + 开库），它量的是另一件事，
# 不该和解释吞吐混进同一个几何均值——run_bench 里单独看它的绝对值。


if os.environ.get("PERF_AUDIT"):
    # 审计档：计数钩子只能按**步长 1** 数准（见 instr_audit.py 的说明），于是
    # 语料必须缩小，否则每条指令一次钩子会把审计拖成几分钟。
    SCALE = {k: max(200, v // 100) for k, v in SCALE.items()}


def render(src, base, n):
    r = src.replace("{B}", str(base)).replace("{N}", str(n))
    r = r.replace("{R}", str(max(1, n // 1000) if n > 1000 else 1))
    r = r.replace("{M}", str(max(1, n // 20)))
    return r


def main():
    scale = int(os.environ.get("PERF_N", "2000000"))
    small = int(os.environ.get("PERF_SMALL", "200000"))
    for side, base in (("ours", 0), ("ref", 1)):
        d = os.path.join(OUT, side)
        os.makedirs(d, exist_ok=True)
        for name, src in BENCH.items():
            open(os.path.join(d, name + ".lua"), "w").write(
                render(src, base, SCALE[name]))
    print(f"生成 {len(BENCH)} 个语料 × 两侧 → {OUT}")


if __name__ == "__main__":
    main()
