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
`ci->top`，当前帧槽位全是根——**那个形状在两种顺序下都不响**。
**顺序不承重，承重的是白对象的可达形状。** 所以这里没有"顺序"这条变异：
它不是任何网的保护对象。教训写死：**观察到一次失败，先问换个形状还成立吗**。

**上面那句"bar3.lua 前/后都是 SIGABRT"已经不再成立**（本轮实测：摘掉元表屏障后
`bar3-inv` 退出 0，源码档与插桩档都不响；`gc_tests` 的 T31d/T31e 抓到）。
`setmt` 确实走 `set_metatable`（vmdriver.cpp:35），所以不是"探针没打到被测函数"，
而是**这个形状在当前的 GC 参数/自检时机下不再产生可观测违规**——为什么以前响、
现在不响，**没查**，别把它当已解释的现象引用。三条 bar* 探针的共同根因见
`hash-value-barrier` 的 miss_why：`--gc-stress` 会在白对象入表前先把它标了。
"""
import argparse
import atexit
import json
import os
import re
import signal
import subprocess
import sys
import tempfile

from testconfig import load_config, print_config, split_config_args

HERE = os.path.dirname(os.path.abspath(__file__))
# `NEGCTL_ROOT`：让同一个工具在**另一棵树**上工作（并行分片用——每个分片一份
# `git worktree` + 自己的 build-asan，见 AGENTS「要并行就给它一份独立的树」）。
# 默认仍是本仓库。注意 `HERE`（工具代码/语料/参考资产）**永远取本仓库**，
# 只有被变异、被编译的源码树跟着 ROOT 走。
ROOT = os.environ.get("NEGCTL_ROOT") or os.path.dirname(os.path.dirname(HERE))
CFG = None
ASAN = None
RUN_TIMEOUT = 1800
# **单次探针的超时**。RUN_TIMEOUT（1800s）只适合"整条命令"的兜底；一条探针
# 正常 <5s，一旦某条变异让它进入长循环（实测：摘掉 table.sort 的非法比较器
# 自检后，语料不再报错而是久久不返回），1800s 的兜底会把一个并行分片从 45s
# 拖到 400s+。这里给"一次探针运行"设上限：超时 = rc 124 ≠ 0，对变异就是
# "抓到了"，对预检就是"这条探针自己会挂"（两种都是该知道的结论）。
PROBE_TIMEOUT = 60


def init_config(argv):
    """先剥 `--config= / --no-config / --print-config`，再让 argparse 看剩下的。

    这一步必须在任何 `CFG.get(...)` 之前：`ASAN` 与探针注册表都从配置来。
    """
    global CFG, ASAN, RUN_TIMEOUT
    rest, opts = split_config_args(argv)
    CFG = load_config(opts["path"], enabled=opts["enabled"])
    if opts["print"]:
        print_config(CFG)
        raise SystemExit(0)
    # 分片树里构建目录也跟着树走（否则 N 个分片会抢同一份 build-asan）。
    ASAN = (os.path.join(ROOT, "build-asan")
            if os.environ.get("NEGCTL_ROOT")
            else str(CFG.path("paths.build_asan")))
    RUN_TIMEOUT = int(CFG.get("negctl.run_timeout_s", 1800))
    global PROBE_TIMEOUT
    PROBE_TIMEOUT = int(CFG.get("negctl.probe_timeout_s", 60))
    return rest

# ---------------------------------------------------------------- 探针
# 探针 = (名字, 命令, 期望)。期望 "fail" 表示这个机制被摘掉后它必须失败。
TABLE_SCRATCH = """-- __index 每次现造一个新串；insert 的移位把它放在临时槽里，
-- 再交给 __newindex -> rawset -> t_set（可能 rehash => 分配 => GC）。
-- Scratch 不抬 top 的话，那个串只活在**没被 top 盖住的栈槽**里 => 被收掉
-- => barrier_back 读已释放内存（AGENTS 4.3 的根纪律）。
local t = setmetatable({}, {
  __index = function(_, k) return ("v"):rep(4000) .. tostring(k) end,
  __len = function() return 8 end,
  __newindex = function(tt, k, v) rawset(tt, k, v) end})
for i = 1, 8 do
  table.insert(t, 0, "x")
end
print("n", #t)
local s = table.concat(setmetatable({}, {
  __index = function(_, k) return ("c"):rep(3000) .. tostring(k) end,
  __len = function() return 6 end}), ",")
print("len", #s)
"""


def set_asan(path: str) -> None:
    """切到插桩构建目录。单独成函数是因为 `main()` 里 `ASAN` 在预检阶段已被读过，
    在函数中段写 `global ASAN` 会撞 SyntaxError。"""
    global ASAN
    ASAN = path


def instrumented_ids() -> set[str]:
    """从生成的 id 表读"哪些变异可以运行期激活"。

    读的是 `src/core/lua.negctl_gen.h`（站点与它由 negctl_instrument.py 同步生成）。
    **表读不到就必须硬失败**：返回空集会让每条变异都走"未插桩"分支、一条都不跑，
    而汇总只看 `results` 非空与否——那是一次彻底的空跑冒充完成（§5 的头号病）。
    """
    hdr = os.path.join(HERE, "..", "..", "src", "core", "lua.negctl_gen.h")
    if not os.path.exists(hdr):
        sys.exit(f"插桩档需要 {hdr}（先跑 negctl_instrument.py --all --verify）")
    text = open(hdr, encoding="utf-8").read()
    names = re.findall(r'\{\s*"([A-Za-z0-9._\-]+)"\s*,\s*k_\w+\s*\}', text)
    if not names:
        sys.exit(f"{hdr} 里一个 id 都没有 ⇒ 插桩档会一条都不跑，拒绝继续")
    return set(names)


def probes(tmp):
    """探针注册表来自 testconfig.toml 的 `[[negctl.probes]]`。

    形状仍然承重，别为了"统一"把它们合并：
      * bar3/4/5：白对象只活在**没被扫的帧槽**里；放进当前帧会被 --gc-stress
        的 top 抬升变成根，漏屏障被掩盖。
      * xpcall-msgh：msgh 的栈槽被实参盖掉后只活在 C++ 局部里，值全对，
        只有 asan 看得见 UAF。
      * load-stress：加载期每个安全点做完整一轮收集；一步式会时响时不响。
      * sib-proto：兄弟子 proto 的加载期屏障窗口。
      * cap-* / table-scratch-inv：只有内存帽能请出紧急回收抬根。
      * corpus-* / gen-corpus / match-*：语料是参考侧预言机，不是自家断言。
    """
    drv = os.path.join(ASAN, "vmdriver")
    out = []
    for p in CFG.get("negctl.probes"):
        name, kind = p["name"], p["kind"]
        if kind == "exe":
            # `args` 是给"同一个二进制、不同调用方式"的判据用的
            # （例如 `ffi_host --libs=external` 是**另一档装配**，只有另一个
            # 进程才能验）。**不接受 shell 串**：参数拆分的解释权不该交给 shell。
            cmd = [os.path.join(ASAN, p["target"]), *p.get("args", [])]
        elif kind == "driver":
            cmd = [drv, *p.get("flags", []), os.path.join(tmp, p["corpus"])]
        elif kind == "caps":
            cmd = ("caps", os.path.join(tmp, p["corpus"]))
        elif kind == "net":
            cmd = None
        elif kind == "tool":
            # **工具本身取主仓库那份，不取分片树里的副本**：`tool` 探针跑的是
            # 仓库里的 Python 判据工具，它们不是被变异的对象（变异只碰 src/），
            # 而 `tools/.refdir`（参考资产指针）**只在主仓库里有**——分片是
            # `git worktree`，忽略文件不跟过去。用 `ROOT` 拼路径会让 m8diff 这类
            # 工具在分片里 `FileNotFoundError: tools/.refdir`（2026-11-03 实测）。
            # 与 AGENTS 的约定一致：HERE（工具/语料/参考资产）永远取本仓库，
            # 只有被变异、被编译的源码树跟着 ROOT 走。
            cmd = [sys.executable,
                   os.path.join(os.path.dirname(os.path.dirname(HERE)),
                                p["path"]),
                   *p.get("args", [])]
        else:  # _validate_probes 已经拦过；这里只是防御
            raise SystemExit(f"testconfig: 探针 {name} 的 kind 不认识：{kind}")
        out.append((name, cmd, "fail"))
    return out


MOVE_OVERFLOW = """-- table.move 的**方言边界**：参考的合法起点是 1、末端上限 maxinteger；
-- 方言起点 0、末端上限 maxinteger−1（ADR-0012 的键平移）。照抄参考常量会让
-- `move({}, 0, maxI-1, 1)` 通过检查后跑 maxI 次（sort.lua:229 的期望是
-- "destination wrap around"）。源表挂 __index 抛错，变异后不会真的长循环。
-- **失败必须体现为退出码**：vmdriver 对 Lua 运行错误仍返回 0（它是对拍驱动），
-- 所以这里用 os.exit(1)，否则 negctl 的 driver 探针判据（rc != 0）永远不响。
local maxI = math.maxinteger
local src = setmetatable({}, {__index = function () error("boom") end})
local s, e = pcall(table.move, src, 0, maxI - 1, 1)
if not (not s and string.find(e, "wrap around")) then
  io.stderr:write("move-overflow: " .. tostring(e))
  os.exit(1)
end
print("OK")
"""

TM_SLOT = """-- 元方法的结果槽必须在**帧顶之上**。取早了会写回调用者的活槽——正好是
-- "等待发起的那个调用"的函数槽：`print("x", a < 10)` 报
-- "attempt to call a boolean value (global 'print')"（events.lua:187）。
-- 三格分别钉：__lt/__le（callorder_tm）、__eq（equalobj）、"nil 也算假"。
-- 失败必须体现为退出码：vmdriver 对 Lua 运行错误仍返回 0。
local function try(tag, f)
  if not pcall(f) then
    io.stderr:write("tm-slot " .. tag)
    os.exit(1)
  end
end

local t = {
  __lt = function () return true end,
  __le = function () return true end,
}
local a = setmetatable({}, t)
local b = setmetatable({}, t)

try("lt", function () return print("x", a < 10) end)
try("le", function () return print("x", a <= 10) end)
try("ge", function () return print("x", 10 <= a) end)
try("eq", function () return print("x", a == b) end)

-- events.lua:244 的**原形状**：`==` 的结果参与 `and`、再当实参传给 assert。
-- 只写成 `print("x", a == b)` 抓不到 __eq 的结果槽（那条路径 top 恰好够高）。
local et = {__eq = function () return false end}
local ea = setmetatable({}, et)
local eb = setmetatable({}, et)
try("eq-and", function () return assert(ea == ea and ea ~= eb) end)

-- l_isfalse 包含 nil：__eq / __lt 返回 nil 不能当成真
local f1 = setmetatable({}, {__lt = function () return nil end,
                             __eq = function () return nil end})
local f2 = setmetatable({}, getmetatable(f1))
if (f1 == f2) ~= false then
  io.stderr:write("tm-slot eq-nil")
  os.exit(1)
end
if (f1 < f2) ~= false then
  io.stderr:write("tm-slot lt-nil")
  os.exit(1)
end
print("OK")
"""

CONCAT_CHAIN = """-- 长链拼接里的元方法：参考 luaV_concat 每轮把 n 个操作数并成 1 个，
-- `total -= n - 1; top -= n - 1` **只在末尾减一次**（lvm.c:728）。
-- 元方法分支自己再减一次 ⇒ 长链在第一个元方法处提前收工
-- （实测 0.."a".."b"..c..d.."e".."f"..8.."g" 只剩 "0a"）。
local t = {}
t.__concat = function (x, y)
  if type(x) == 'table' then x = x.val end
  if type(y) == 'table' then y = y.val end
  return x .. y
end
local c = setmetatable({val='c'}, t)
local d = setmetatable({val='d'}, t)

local function check(tag, got, want)
  if got ~= want then
    io.stderr:write("concat-chain " .. tag .. ": " .. tostring(got))
    os.exit(1)
  end
end

check("long", 0 .. "a" .. "b" .. c .. d .. "e" .. "f" .. (5 + 3) .. "g",
      "0abcdef8g")
check("allsym", c .. d .. c .. d, "cdcd")
check("mid", 0 .. "a" .. "b" .. c .. d, "0abcd")
print("OK")
"""


TAIL_RETURN_FILL = """-- 尾调用**复用**调用者的帧，`nresults` 是"调用方要几个结果"（参考
-- luaD_pretailcall 的 Lua 分支从不碰 ci->nresults）。改成 kMultRet 之后，
-- poscall 走"全收"分支，少返回值时不再补 nil——调用方的槽里留着旧值。
-- 先把槽填成数字，让"没补 nil"一定看得出来。
local function take (...) return ... end
local pad1, pad2, pad3 = take(11, 22, 33)

local function t (n)
  if n == 0 then return 1, 2 end
  return t(n - 1)
end
local a, b, c = t(3)
if not (a == 1 and b == 2 and c == nil) then
  io.stderr:write("tail-return-fill: c=" .. tostring(c))
  os.exit(1)
end
local d, e, f, g = t(1)
if not (d == 1 and e == 2 and f == nil and g == nil) then
  io.stderr:write("tail-return-fill: 4 vars")
  os.exit(1)
end
print("OK")
"""

CLOSE_RETURN_RESULTS = """-- 带 <close> 的帧 `return f()`：多返回值的结果窗口可以**越过 ci.top**
-- （参考允许 L->top 暂时高于帧顶）。关元方法必须从当前 top 往上推，不能把
-- top 无条件压回 ci.top——否则 __close 的调用帧正好盖掉结果。实测症状：
-- 返回 (1, 那个 __close 函数, false)。locals.lua:389 的现场。
local X, Y
local function f2c (f) return setmetatable({}, {__close = f}) end

local function foo ()
  local _ <close> = f2c(function () Y = 10 end)
  assert(X == true and Y == nil)
  return 1, 2, 3
end

local function bar ()
  local _ <close> = f2c(function () X = false end)
  X = true
  do return foo() end
end

local a, b, c, d = bar()
if not (a == 1 and b == 2 and c == 3 and d == nil and X == false and Y == 10) then
  io.stderr:write("close-return-results: " .. tostring(a) .. "," ..
                  tostring(b) .. "," .. tostring(c) .. "," .. tostring(d))
  os.exit(1)
end
print("OK")
"""


ERR_NAMES = """-- 报错文案里几个"身份"来源，各自钉一格：
--   1) `('_ENV').x` 的 '_ENV' 是**字符串常量** ⇒ "field 'x'"（不是 global）；
--   2) 写 nil 上值 ⇒ "(upvalue 'a')"（varinfo 按地址认上值，传副本就丢）；
--   3) `string.dump(f, true)` 剥了调试信息 ⇒ 前缀是字面量 "?:?: "；
--   4) 元表 `__name`（FILE*）要进 luaL_check* 的 "got X"（luaT_objtypename）。
local function check(tag, got, want)
  if type(got) ~= "string" or not string.find(got, want, 0, true) then
    io.stderr:write("err-names " .. tag .. ": " .. tostring(got))
    os.exit(1)
  end
end

local f = assert(load("print(('_ENV').x + 1)"))
local ok, e = pcall(f)
check("field", e, "field 'x'")

local a
local g = function () a.x = 1 end
ok, e = pcall(g)
check("upvalue", e, "upvalue 'a'")

local h = assert(load(string.dump(function (x) return x + 1 end, true)))
ok, e = pcall(h, {})
check("stripped", e, "?:?: ")

ok, e = pcall(math.sin, io.input())
check("file-name", e, "FILE*")

print("OK")
"""

IO_ABSENT = """-- 缺实参不是"读 base 槽里的残留值"：参考 lua_type 对缺席返回 LUA_TNONE，
-- 文案是 "got no value"。`getmetatable(io.stdin).__gc()` 是最短入口。
local m = getmetatable(io.stdin)
local ok, e = pcall(m.__gc)
if ok or not string.find(e, "got no value", 0, true) then
  io.stderr:write("io-absent: " .. tostring(e))
  os.exit(1)
end
local ok2, e2 = pcall(m.__close)
if ok2 or not string.find(e2, "got no value", 0, true) then
  io.stderr:write("io-absent close: " .. tostring(e2))
  os.exit(1)
end
print("OK")
"""

GLOBAL_CLOSE = """-- `global X<close>` / `global <close> *` 都必须在**解析期**拒绝
-- （参考消息含 "cannot be"；goto.lua:302 的 checkerr）。
local f, e = load("global X<close>")
if f ~= nil or not string.find(e, "cannot be", 0, true) then
  io.stderr:write("global-close: " .. tostring(e))
  os.exit(1)
end
local f2, e2 = load("global <close> *")
if f2 ~= nil or not string.find(e2, "cannot be", 0, true) then
  io.stderr:write("global-close star: " .. tostring(e2))
  os.exit(1)
end
local f3 = load("global X<const>; return 1")
if f3 == nil then
  io.stderr:write("global-close: <const> 被误拒")
  os.exit(1)
end
print("OK")
"""


UPVAL_UNWIND = """-- 错误展开时必须**先关上值、再关 tbc**（参考 luaD_pcall →
-- luaD_closeprotected → luaF_close，lfunc.c:230）。漏了上值这一半，闭包读到的
-- 还是那个已被复用的栈槽：closure.lua:147 的 b('get') 实测返回 nil。
local b
local function f ()
  local a = "xuxu"
  b = function () return a end
  error("boom")
end
pcall(f)
if b() ~= "xuxu" then
  io.stderr:write("upval-unwind: " .. tostring(b()))
  os.exit(1)
end
print("OK")
"""


UPVAL_UNLINK = """-- 开态上值先于它的线程被释放时，必须从线程的 openupvals 里摘链
-- （luaF_unlinkupval）。allgc 是逆创建序 ⇒ 上值通常比线程先死，不摘链的话
-- 线程析构里的 do_close_upvals 会读已释放的上值（asan: heap-use-after-free）。
-- 这里的形状是**确定性**的：闭包丢掉之后上值只被线程持有，线程也丢掉，
-- 一次 GC 就按逆序释放两者。
local co = coroutine.create(function ()
  local x = 1
  local f = function () return x end   -- 开态上值指向 co 的栈
  coroutine.yield(f)                   -- 挂起，上值保持打开
end)
local ok, f = coroutine.resume(co)
assert(ok and type(f) == "function")
f = nil
co = nil
collectgarbage()
collectgarbage()
print("OK")
"""


LONGSTR_DEDUP = """-- 同一个 chunk 里的**长串字面量**只留一份（参考 llex.c:135 anchorstr
-- 查 ls->h；dump/load 那条路是 lundump.c:145 的 S->h）。漏了它，同一个字面量
-- 写在两个函数里就是两个对象——literals.lua:228 的
-- `getadd(s1) == getadd(foo2())` 实测不成立。
-- 反向那一半同样承重：**运行期拼接出来的长串不许被归一到字面量**
-- （literals.lua:233 的 getadd(sd) ~= a1），而且池子是**每个 chunk 一份**——
-- 两次 load 出来的同一字面量必须仍是两个对象（参考的 h 跟着 LexState 走）。
local L = "01234567890123456789012345678901234567890123456789"
local function f () return "01234567890123456789012345678901234567890123456789" end
local function g () return L end
local function add (s) return string.format("%p", s) end
local function bad (tag)
  io.stderr:write("longstr-dedup " .. tag)
  os.exit(1)
end

if add(L) ~= add(f()) then bad("nested-literal") end
if add(L) ~= add(g()) then bad("function-return") end

local sd = "0123456789" .. "0123456789012345678901234567890123456789"
if sd ~= L then bad("concat-value") end
if add(sd) == add(L) then bad("runtime-concat-shared") end

local a = load("return " .. string.format("%q", L))
local b = load("return " .. string.format("%q", L))
if add(a()) == add(b()) then bad("pool-leaked-across-chunks") end

-- 同一个 chunk 里经 dump/load 往返也必须仍然是一份（S->h 与 ls->h 同构）
local d = string.dump(load([==[
local L = "01234567890123456789012345678901234567890123456789"
local function f () return "01234567890123456789012345678901234567890123456789" end
return L, f()
]==]))
local x, y = load(d)()
if add(x) ~= add(y) then bad("dump-reload") end
print("OK")
"""


PAIRS_YIELD = """-- `__pairs` 里 yield：恢复后必须**继续**那次 pairs 调用（参考
-- lua_callk + pairscont），而不是把 ci.cf 从头再跑一遍。重跑的现场是
-- `__pairs` 被第二次调用、每次都从 coroutine.yield() 重新开始，循环一次也
-- 跑不到（nextvar.lua 的 "testing yield inside __pairs" 专测这一格）。
local calls = 0
local t = setmetatable({10, 20, 30}, {__pairs = function (t)
  calls = calls + 1
  local inc = coroutine.yield()
  return function (t, i)
           if i > 0 then return i - inc, t[i - inc] else return nil end
         end, t, #t
end})

local res = {}
local co = coroutine.create(function ()
  for i, p in pairs(t) do res[#res] = p end
end)

local function bad (tag)
  io.stderr:write("pairs-yield " .. tag)
  os.exit(1)
end

-- **必须走 create/resume 并检查返回值**：被摘掉续延之后，clobber 的方式是
-- `vm.call` 进不可让出区 ⇒ `coroutine.yield` 直接报 "yield across a C-call
-- boundary"，错误从 `coroutine.wrap` 的调用点抛出来。`vmdriver` 对 Lua 运行
-- 错误仍然返回 0，所以裸调 `co()` 会让探针「安静地漏掉」（实测插桩档）。
local ok, err = coroutine.resume(co)
if not ok then bad("first resume: " .. tostring(err)) end
ok, err = coroutine.resume(co, 1)
if not ok then bad("resume: " .. tostring(err)) end
if calls ~= 1 then bad("__pairs called " .. calls .. " times") end
if #res ~= 3 then bad("#res=" .. #res) end
if res[0] ~= 30 or res[1] ~= 20 or res[2] ~= 10 then
  bad("values " .. tostring(res[0]) .. "," .. tostring(res[1]) .. "," ..
      tostring(res[2]))
end
print("OK")
"""


TM_YIELD = """-- **元方法里能 yield**：Lua 代码触发的元方法可让出（参考 ltm.c:113/129 的
-- `isLuacode(ci)` 判据），resume 之后由 `finish_op`（luaV_finishOp）把被打断的
-- 指令补完。三件事一起钉：
--   ① 元方法交回的值要落到结果寄存器（__add / __index / __concat）；
--   ② 比较类要按结果决定跳转（__lt 的 if 分支）；
--   ③ **C 函数触发的元方法/回调不可让出**（table.insert 的 __newindex、
--      table.sort 的比较器）——参考走 callnoyield，报 "attempt to yield
--      across a C-call boundary"（errors.lua:401 与 coroutine.lua 两侧各钉一半）。
local function fail (tag, v)
  io.stderr:write("tm-yield " .. tag .. ": " .. tostring(v))
  os.exit(1)
end

local co = coroutine.wrap(function ()
  local a = setmetatable({}, {__add = function ()
    coroutine.yield("add")
    return 42
  end})
  return a + 1
end)
if co() ~= "add" then fail("add-tag") end
if co() ~= 42 then fail("add-result") end

local lt = setmetatable({}, {__lt = function () coroutine.yield("lt"); return true end})
local co2 = coroutine.wrap(function ()
  if lt < 1 then return "yes" else return "no" end
end)
if co2() ~= "lt" then fail("lt-tag") end
if co2() ~= "yes" then fail("lt-branch") end

-- 注意 `"a" .. cc .. "b"` 是**右结合**，luaV_concat 一次处理三个值：
-- 元方法收的是 (cc, "b")，返回 "X" ⇒ "aX"（参考实测）。
local cc = setmetatable({}, {__concat = function ()
  coroutine.yield("cat")
  return "X"
end})
local co3 = coroutine.wrap(function () return "a" .. cc .. "b" end)
if co3() ~= "cat" then fail("concat-tag") end
if co3() ~= "aX" then fail("concat-result", co3()) end

local idxt = setmetatable({}, {__index = function ()
  coroutine.yield("idx")
  return 7
end})
local co4 = coroutine.wrap(function () return idxt.k end)
if co4() ~= "idx" then fail("index-tag") end
if co4() ~= 7 then fail("index-result") end

local nt = setmetatable({}, {__newindex = function () coroutine.yield() end})
local co5 = coroutine.create(function () table.insert(nt, 99) end)
local ok, msg = coroutine.resume(co5)
if ok or not string.find(msg, "yield across", 0, true) then fail("c-tm", msg) end

local co6 = coroutine.create(function () table.sort({1, 2, 3}, coroutine.yield) end)
local ok6, msg6 = coroutine.resume(co6)
if ok6 or not string.find(msg6, "yield across", 0, true) then fail("sort", msg6) end

print("OK")
"""


# ---------- GC / 调试 / 错误 / 协程收尾（M8 波 19）----------
FINALIZER_STEP = """-- 分配要**推进 GC**：`repeat local a = {} until finish` 靠 OP_NEWTABLE 的
-- checkGC（lvm.c:1431）把终结器跑到。少了那个安全点，这个循环永远等不到
-- `__gc`（实测 gc.lua/db.lua 直接挂死）。
local finish = false
setmetatable({}, {__gc = function () finish = true end})
for i = 1, 200000 do
  local u = {}
  if finish then break end
end
if not finish then
  io.stderr:write("finalizer-step: 200k allocations, no finalizer")
  os.exit(1)
end
print("OK")
"""

GC_NAME = """-- CIST_FIN：`__gc` 里 `debug.getinfo(1)` 的 namewhat/name 是
-- `metamethod`/`__gc`（ldebug.c:665；db.lua:919-923 的终结器断言）。
local got = "none"
setmetatable({}, {__gc = function ()
  local t = debug.getinfo(1)
  got = tostring(t.namewhat) .. "/" .. tostring(t.name)
end})
collectgarbage()
if got ~= "metamethod/__gc" then
  io.stderr:write("gc-name: " .. got)
  os.exit(1)
end
print("OK")
"""

DEAD_TRACEBACK = """-- 错死的协程保留调用栈：参考的错误展开只 longjmp、不弹 CallInfo，所以
-- `debug.traceback(co)` 还看得到 error 与它上面那串 f 帧（db.lua:843-848）。
local function f (i)
  if i == 0 then error("boom")
  else coroutine.yield(); f(i - 1)
  end
end
local co = coroutine.create(function (x) f(x) end)
coroutine.resume(co, 2)
while coroutine.status(co) == "suspended" do coroutine.resume(co) end
local tb = debug.traceback(co)
if not string.find(tb, "upvalue 'f'", 0, true) then
  io.stderr:write("dead-traceback: " .. tb)
  os.exit(1)
end
print("OK")
"""

ERROR_LEVEL = """-- `error(msg, level)` 的 level 是**帧层级**：level 2 指向调用 error 的那一
-- 帧的**调用点**，不是 error 语句自己那一行（errors.lua:472-475 的 XX 四格）。
-- 注意中间不能隔 C 帧：`pcall(inner)` 会让 level 2 落到 pcall 上（无行号）。
local function inner ()
  error("@L2", 2)
end
local function outer ()
  inner()
end
local ok, e = pcall(outer)
-- 0-based：outer 里那句 `inner()` 在第 8 行（1-based）⇒ 报 :7:
if not string.find(e, ":7:", 0, true) then
  io.stderr:write("error-level: " .. tostring(e))
  os.exit(1)
end
print("OK")
"""

ERR_TOP = """-- 栈溢出被 pcall 吃掉后要**把 top 收回到函数槽**（luaD_pcall 的
-- seterrorobj(status, oldtop)）。不收的话 top 还在上限附近，紧接着 xpcall
-- 调 msgh 会再撞一次且没有保护点 ⇒ 整个 chunk 被打死。
local function deep () return 1 + deep() end
pcall(deep)
local okp, r1, r2 = pcall(xpcall, deep, function () return "handled" end)
if not okp then
  io.stderr:write("err-top: second overflow escaped: " .. tostring(r1))
  os.exit(1)
end
if r1 or r2 ~= "handled" then
  io.stderr:write("err-top: " .. tostring(r1) .. "/" .. tostring(r2))
  os.exit(1)
end
print("OK")
"""

XPCALL_YIELD = """-- xpcall 保护调用里 yield：参考用 lua_pcallk(..., finishpcall) 续延。
-- 不挂续延的话 resume 回到 xpcall 帧时 run_c 会把它从头再跑一遍
-- （coroutine.lua:357 的现场：第二个实参变成 table）。
local co = coroutine.create(function ()
  local ok, v = xpcall(function ()
    coroutine.yield("Y")
    error("boom")
  end, function (e) return "H:" .. tostring(e) end)
  return ok, v
end)
local ok1, y = coroutine.resume(co)
if not ok1 or y ~= "Y" then
  io.stderr:write("xpcall-yield: first " .. tostring(y))
  os.exit(1)
end
local ok2, r1, r2 = coroutine.resume(co)
if not ok2 or r1 ~= false or not string.find(tostring(r2), "H:", 0, true) then
  io.stderr:write("xpcall-yield: second " .. tostring(r1) .. "/" .. tostring(r2))
  os.exit(1)
end
print("OK")
"""

CLOSE_ALL = """-- `coroutine.close` 关到一个不剩：`__close` 自己报错时用**新错误**继续关
-- 剩下的（luaD_closeprotected 的 for(;;)）。只关一层的话内层那个永远不跑。
local seen = nil
local function mk (tag)
  return setmetatable({}, {__close = function (_, e)
    if tag == "b" then error("B") end
    seen = tag .. ":" .. tostring(e)
  end})
end
local co = coroutine.create(function ()
  local a <close> = mk("a")   -- 后声明先关：b 先跑
  local b <close> = mk("b")
  coroutine.yield()
end)
coroutine.resume(co)
local ok, msg = coroutine.close(co)
if seen == nil or not string.find(seen, "a:", 0, true)
   or not string.find(tostring(msg), "B", 0, true) then
  io.stderr:write("close-all: seen=" .. tostring(seen) .. " msg=" .. tostring(msg))
  os.exit(1)
end
print("OK")
"""

CLOSE_TWICE = """-- 一次 close 消费掉"错死"状态：参考 luaE_resetthread → resetCI 把
-- `L->status = LUA_OK` 写回去 ⇒ 第一次返回 (false, 原错误)，第二次起
-- 返回 (true)（coroutine.lua:196 的 "after closing, no more errors"）。
local co = coroutine.create(function () error(100) end)
coroutine.resume(co)
local s1, m1 = coroutine.close(co)
local s2, m2 = coroutine.close(co)
if s1 ~= false or m1 ~= 100 or s2 ~= true or m2 ~= nil then
  io.stderr:write("close-twice: " .. tostring(s1) .. "," .. tostring(m1) ..
                  " / " .. tostring(s2) .. "," .. tostring(m2))
  os.exit(1)
end
print("OK")
"""

CLOSE_SELF = """-- `__close` 里 `coroutine.close(co)` 关自己：参考走 luaD_throwbaselevel，
-- 外层 close 按内层落定的状态收尾，**不**把 CoClose 当新错误
--（以前从槽 0 取到的是 __close 函数本身，main 拿到 (false, <function>)）。
local co
co = coroutine.create(function ()
  local x <close> = setmetatable({}, {__close = function ()
    coroutine.close(co)
  end})
  coroutine.yield()
end)
coroutine.resume(co)
local ok, msg = coroutine.close(co)
if not ok or msg ~= nil then
  io.stderr:write("close-self: " .. tostring(ok) .. "/" .. tostring(msg))
  os.exit(1)
end
print("OK")
"""

GC_COUNT = """-- `collectgarbage("count")` 的账：`restart()`/`step` 改债必须走
-- `luaE_setdebt`（保 totalbytes-debt 不变）。直接 `debt_ = 0` 会把"当前
-- 存活字节"改写成初值（实测 gc.lua 的 steps 段之后 600KB → 17GB，
-- 随后 `until gcinfo() > 2*x` 把堆撑到 20GB）。
local t = {}
for i = 1, 20000 do t[#t] = ("x"):rep(64) end
local c1 = collectgarbage("count")
collectgarbage("restart")
local c2 = collectgarbage("count")
if c2 < c1 / 2 then
  io.stderr:write("gc-count: " .. tostring(c1) .. " -> " .. tostring(c2))
  os.exit(1)
end
print("OK")
"""


MSGH_TRACE = """-- msgh 在**抛出那一刻**跑（luaG_errormsg），所以它看到的栈还没展开：
-- `debug.traceback` 必须能看到出错点的内层帧（locals.lua:544 的
-- \"in metamethod 'close'\"、errors.lua 的深递归 traceback 都靠这个）。
local function inner () error(\"boom\") end
local function outer () inner() end
local ok, tb = xpcall(outer, debug.traceback)
if ok or not string.find(tb, \"inner\", 0, true) then
  io.stderr:write(\"msgh-trace: \" .. tostring(tb))
  os.exit(1)
end
print(\"OK\")
"""

ERR_CHAIN = """-- msgh 自己可以再报错（参考 luaG_errormsg 会重新进），但要能给出一条
-- 收敛链：errors.lua:635 的 `xpcall(error, err, 170)` 期望 \"END\"；
-- 300 层时由 C 栈那一档收成 \"C stack overflow\"（errors.lua:639）。
local function err (n)
  if type(n) ~= \"number\" then return n
  elseif n == 0 then return \"END\"
  else error(n - 1) end
end
local res, msg = xpcall(error, err, 170)
if res or msg ~= \"END\" then
  io.stderr:write(\"err-chain 170: \" .. tostring(msg))
  os.exit(1)
end
local res2, msg2 = xpcall(error, err, 300)
if res2 or msg2 ~= \"C stack overflow\" then
  io.stderr:write(\"err-chain 300: \" .. tostring(msg2))
  os.exit(1)
end
print(\"OK\")
"""

ERRERR = """-- msgh 永远报错 ⇒ 递归到硬上限后收成 \"error in error handling\"
-- （errors.lua:591 的 `xpcall(error, error)`；cstack.lua:29 同一条）。
local ok, r1, r2 = pcall(xpcall,
                         function () error(\"a\") end,
                         function () error(\"b\") end)
if not ok or r1 ~= false or r2 ~= \"error in error handling\" then
  io.stderr:write(\"errerr: \" .. tostring(ok) .. \"/\" .. tostring(r1) ..
                  \"/\" .. tostring(r2))
  os.exit(1)
end
print(\"OK\")
"""

CLOSE_ERRFUNC = """-- `coroutine.close` 要清掉挂起中的 xpcall 留下的 msgh（参考 resetCI 的
-- `L->errfunc = 0`）：__close 里的 error(134) 不能被那个 msgh 吃掉
-- （coroutine.lua:560-573）。
local c = coroutine.create(function ()
  local clo <close> = setmetatable({}, {__close = function ()
    local x = 134   -- 覆盖 msgh 槽
    error(x)
  end})
  xpcall(coroutine.yield, function () return \"XXX\" end)
end)
assert(coroutine.resume(c))
local st, msg = coroutine.close(c)
if st or msg ~= 134 then
  io.stderr:write(\"close-errfunc: \" .. tostring(st) .. \"/\" .. tostring(msg))
  os.exit(1)
end
print(\"OK\")
"""

LOAD_UPVALS = """-- binary chunk 的 upvalue 初值全是 nil 的**闭态 UpVal**（luaF_initupvals）：
-- 空的会在 `debug.getupvalue(f, n)` 里 SIGSEGV（calls.lua:427 的现场）。
global *
XX = 123
local x
local function h ()
  local y = x   -- 第 1 个上值
  return XX     -- 第 2 个上值 _ENV
end
local d = string.dump(h)
x = load(d, \"\", \"b\")
if debug.getupvalue(x, 1) ~= \"_ENV\" then
  io.stderr:write(\"load-upvals: no _ENV\")
  os.exit(1)
end
debug.setupvalue(x, 1, _G)
if x() ~= 123 then
  io.stderr:write(\"load-upvals: call\")
  os.exit(1)
end
print(\"OK\")
"""


CLOSE_UPVAL = """-- 关态上值不能是灰的（luaF_closeupval 的 nw2black + luaC_barrier）。
-- 形状取自 gengc.lua:83-105：老闭包所持的开态上值在"协程被回收"的那次
-- sweep 里才被关闭，于是它带着开态的灰进入下一轮 —— 而 markold 只重扫
-- **黑**的 OLD1 对象，它的值就再也没人标（asan：heap-use-after-free）。
-- **上面两行 collectgarbage 是承重的**：先切分代、再跑一次完整回收，
-- 进程才落在 gengc 的那种模式/相位上；少了它这格不触发（实测）。
collectgarbage("generational")
collectgarbage()
do
  local old = {10}
  collectgarbage()
  local co = coroutine.create(
    function ()
      local x = nil
      local f = function () return x[0] end
      x = coroutine.yield(f)
      coroutine.yield()
    end)
  local _, f = coroutine.resume(co)
  collectgarbage("step")
  old[0] = {"hello"}
  coroutine.resume(co, {123})
  co = nil
  collectgarbage("step")   -- 命中屏障：协程在这里被回收、上值被关闭
  collectgarbage("step")   -- 再跑一轮：值必须还在
  local v, w = f(), old[0] and old[0][0]
  if v ~= 123 or w ~= "hello" then
    io.stderr:write("close-upval: " .. tostring(v) .. "/" .. tostring(w))
    os.exit(1)
  end
  print("OK")
end
"""

TBC_NIL_TM = """-- `__close` 可以在注册之后被删掉/改坏（locals.lua:557-562、:574）。
-- 参考的 callclosemethod 把元方法**原样**压栈再 luaD_call：nil 于是报
-- \"attempt to call a nil value (metamethod 'close')\"（名字来自调用方那条
-- OP_CLOSE/OP_RETURN，ldebug.c:644）。解引用空指针是 SIGSEGV。
local function foo ()
  local xyz <close> = setmetatable({}, {__close = print})
  getmetatable(xyz).__close = nil
end
local ok, msg = pcall(foo)
-- 两条都必须是**这个**形状：既点名 metamethod 'close'（名字来自调用方那条
-- OP_CLOSE），又必须是 "nil value"（元方法缺失 ⇒ 调 nil，而不是调对象）。
if ok or not string.find(msg, "nil value", 0, true)
   or not string.find(msg, "metamethod 'close'", 0, true) then
  io.stderr:write("tbc-nil-tm: " .. tostring(ok) .. "/" .. tostring(msg))
  os.exit(1)
end
local function foo2 ()
  local a <close> = setmetatable({}, {__close = print})
  getmetatable(a).__close = 4
end
local ok2, msg2 = pcall(foo2)
if ok2 or not string.find(msg2, "number value", 0, true) then
  io.stderr:write("tbc-nil-tm2: " .. tostring(ok2) .. "/" .. tostring(msg2))
  os.exit(1)
end
print("OK")
"""

CSTACK_COUNT = """-- 栈上限与错误额外区的可观测面：MAXSTACK = 1000000、STACKERRSPACE = 200
-- （ldo.c:182），每帧 4 槽 ⇒ 250044。这个数同时钉住三件事：
--   1) 被保护函数在栈上的起点（xpcall 布局里 base+2 那个 true 占位）；
--   2) 每次调用要**在 top 之上**留 fsize 个槽（参考 checkstackp）；
--   3) 错误处理完收回错误额外区（luaD_shrinkstack）。
local count = 0
local function loop (x, y, z)
  count = count + 1
  return 1 + loop(x, y, z)
end
local res, msg = xpcall(loop, loop)
if msg ~= \"error in error handling\" then
  io.stderr:write(\"cstack-count: msg \" .. tostring(msg))
  os.exit(1)
end
if count ~= 250044 then
  io.stderr:write(\"cstack-count: \" .. tostring(count) .. \" (want 250044)\")
  os.exit(1)
end
print(\"OK\")
"""

CI_CHAIN = """-- `coroutine.close()` 关自己会清掉**当前线程整条 CI 链**（参考 resetCI）。
-- `pcall`/`xpcall` 的 catch 曾经把那条 Raise 当成 yield 处理，往一条已经不存在的
-- 调用帧上写 `cont_err` 并挂续延 —— CI 链是 `std::deque<CallInfo>`，`clear()`
-- 连节点一起 free，于是那是一次**释放后使用**。
--
-- **判据不是值**（实测）：常规构建（无 asan）下把 xpcall 那处的两道保护都摘掉，
-- 本探针照样打 `OK` —— 写进去的字节落在刚 free、暂时没被复用的内存里，一个
-- 字节都没改变结果。AGENTS §4.2："值比对型测试对 use-after-free 天生失明"。
-- 同族的先例是 `upval-unlink-asan`。
--
-- 两条负对照**响的方式不同**（都实测过，不是推的）：
--   · `pcall-catch-touches-dead-frame`（只摘 guard、留 backstop）
--       → `CI chain lost at pcall` + abort，**非 asan 构建也响**（rc 134）；
--   · `xpcall-catch-touches-dead-frame`（guard 与 backstop 一起摘）
--       → asan 报 heap-use-after-free（写点 `c_xpcall`，释放点 `c_close` 里
--         `deque::clear()`），只在 asan 构建响（rc 1）。
-- 所以 negctl 的 driver 探针跑在 asan 构建上是**必须**的；pcall 那一格是这一族
-- 里唯一在 release 构建也有声音的。
--
-- 为什么形状要**三层** pcall：CI 链的 deque 一个节点装 4 个 CallInfo（libstdc++
-- 节点 512 字节，`sizeof(CallInfo)` = 0x80 = 128，llvm-dwarfdump 量的），元素
-- 不足一个节点时 `clear()` 根本不 free，asan 无从报起（实测两层不响、三层必响，
-- 与"链长 4 vs 6"对得上）。**这不是"两层就没 bug"**——写进已析构元素的内存
-- 同样是释放后使用，只是没有页可报。别拿两层的绿当证据。
local function f2c (f) return setmetatable({}, {__close = f}) end

local function bad(msg)
  io.stderr:write("ci-chain: " .. msg .. "\\n")
  os.exit(1)
end

-- ① 三层 pcall + 关自己：协程就此结束（0 结果），close 之后的语句不执行
local reached = false
local co = coroutine.create(function ()
  pcall(function () pcall(function () pcall(function ()
    coroutine.close()
  end) end) end)
  reached = true
end)
local ok, a = coroutine.resume(co)
if not ok then bad("① resume 报错 " .. tostring(a)) end
if a ~= nil then bad("① 期望 0 个结果") end
if reached then bad("① close 之后还继续跑") end
if coroutine.status(co) ~= "dead" then bad("① status 错") end

-- ② xpcall 那一侧同样漏过（它当时的条件写反了：`if (!raw_unwind(...)) throw;`
--    而 raw_unwind 含 CoClose）。**每层都要给 msgh**：`xpcall(f)` 少第二个参数
--    会当场报 "bad argument #2 to 'xpcall'"，那一格根本走不到 close ——
--    第一版就是把它写成了一格**空检查**（两侧都"通过"，因为 close 从来没跑过）。
local co2 = coroutine.create(function ()
  xpcall(function () xpcall(function () xpcall(function ()
    coroutine.close()
  end, function () return "M3" end) end, function () return "M2" end)
  end, function () return "M1" end)
  reached = true
end)
local ok2, b = coroutine.resume(co2)
if not ok2 then bad("② resume 报错 " .. tostring(b)) end
if reached then bad("② close 之后还继续跑") end
if coroutine.status(co2) ~= "dead" then bad("② status 错") end

-- ③ 挂着的 <close> 变量要关（参考 lua_closethread → luaD_closeprotected）
local closed = false
local co3 = coroutine.create(function ()
  local _ <close> = f2c(function () closed = true end)
  pcall(function () pcall(function () pcall(function ()
    coroutine.close()
  end) end) end)
end)
local ok3 = coroutine.resume(co3)
if not ok3 then bad("③ resume 报错 " .. tostring(ok3)) end
if not closed then bad("③ __close 没跑") end

-- ④ 收尾之后同一个 VM 还得能正常开/关协程（close 把 n_cont 归零，若 catch 又
--    给它加回去，后面的 resume 收尾会走错分支）。这一格是**代理**：它不直接
--    读 n_cont，只保证"脏了以后有地方响"。
for i = 0, 3 do
  local cok = coroutine.create(function (x) return x + 1 end)
  local o, v = coroutine.resume(cok, i)
  if not (o and v == i + 1) then bad("④ 第 " .. i .. " 次 resume 坏了") end
end

print("OK")
"""

RESUME_CAP = """-- auxresume 的**结果侧 checkstack**（lcorolib.c:41-45）：调用者的栈放不下
-- nres+1 时，参考**一个值都不搬**，返回 (false, "too many results to resume")。
--
-- 形状选"把调用者的栈基抬深"，不选"把 nres 顶到 100 万"：后者的阈值两侧本来
-- 就不同（一个程序占几格栈是实现细节，同 AGENTS §7 的 C 栈 +3 偏移那一族），
-- 钉死 n 会造出一条"一改帧布局就假红"的格子。这里两侧各有 10 万格余量。
--
-- **两条从失败里长出来的结构约束**（第一版两条都踩了，报的是假盲区）：
--   1) 摘掉机制后逃出来的是 `stack overflow`，而 vmdriver 对 Lua 运行错误
--      **仍返回 0**（它是对拍驱动）⇒ 必须有人接住它并 `os.exit(1)`，否则
--      断言整条没跑、退出码 0、negctl 判"探针没响应"。
--   2) 接的地方**不能在深栈里**：栈已经耗尽，连 `io.stderr:write` 都会再溢出
--      一次（实测 `ERR vm:21: stack overflow`，21 行正是那句 write）。所以每格
--      跑在自己的协程里（深栈属于它），**判分与退出都在浅栈的外层**。
local CALLER = 600000   -- 调用者栈基抬到约 60 万格
local NRES = 500000     -- 协程交回 50 万个值：它自己放得下，调用者放不下

local function body() return table.unpack({}, 1, NRES) end

-- 每格返回"错就返回一句描述、对就返回 nil"；外层负责写与退出。
-- 摘掉机制时这一格根本回不来（错误逃出去），由外层协程的 resume 接住。
local function deep(tag, f)
  local co = coroutine.create(function ()
    return f(table.unpack({}, 1, CALLER))
  end)
  local ok, res = coroutine.resume(co)
  if not ok then
    io.stderr:write(tag .. " 逃出了错误（机制被摘掉的样子）: "
      .. tostring(res) .. "\\n")
    os.exit(1)
  end
  if res then
    io.stderr:write(tag .. ": " .. res .. "\\n")
    os.exit(1)
  end
end
local function shallow(tag, f)
  local ok, res = pcall(f)
  if not ok then
    io.stderr:write(tag .. " 逃出了错误: " .. tostring(res) .. "\\n")
    os.exit(1)
  end
  if res then
    io.stderr:write(tag .. ": " .. res .. "\\n")
    os.exit(1)
  end
end

-- ① resume 拒收，且消息**逐字**是这一句、不带位置前缀（参考走 lua_pushliteral，
--    不是 luaG_runerror）。写成 `==` 而不是 find：加前缀要响。
deep("cap-1", function (...)
  local st, msg = coroutine.resume(coroutine.create(body))
  if st ~= false then return "resume 竟然成功了 " .. tostring(st) end
  if msg ~= "too many results to resume" then return tostring(msg) end
end)

-- ② 同样 50 万个值、调用者栈不深 ⇒ **不许**拒收（防"阈值被改成 0"这种反向坏法）
shallow("cap-2", function ()
  local ok, first = coroutine.resume(coroutine.create(body))
  if not ok then return "不该拒收 " .. tostring(first) end
  if first ~= nil then return "首个值应是 nil，得到 " .. tostring(first) end
end)

-- ③ wrap 走同一条 auxresume：错误照抛（auxwrap 的 `return lua_error(L)`），
--    且它是字符串错误对象 ⇒ luaL_where 加前缀，所以这里只能 find。
deep("cap-3", function (...)
  local ok, err = pcall(coroutine.wrap(body))
  if ok then return "wrap 竟然成功了" end
  if not string.find(err, "too many results to resume") then
    return tostring(err)
  end
end)

-- ④ **协程没报错**这一条怎么才看得见？参考的 `lua_closethread` 只在
--    `stat != LUA_OK && stat != LUA_YIELD` 时跑。用 yield 的形状照出来：
--    协程停在 yield 处，`<close>` 变量还挂着 ⇒ 走 NoSpace 时它**不许被关**
--    （关了 = 我们把它当成了错死），status 必须留在 suspended。
--    （return 的形状照不出来：函数正常返回时 OP_CLOSE 本来就要关，两侧都关，
--     那一格是空的。）
local closed = false
deep("cap-4", function (...)
  local co = coroutine.create(function ()
    local _ <close> = setmetatable({}, {__close = function ()
      closed = true
    end})
    coroutine.yield(table.unpack({}, 1, NRES))
  end)
  local ok, m = coroutine.resume(co)
  if ok ~= false then return "期望 false" end
  if m ~= "too many results to resume" then return tostring(m) end
  if closed then return "把没报错的协程当成错死了（跑了 tbc 关闭）" end
  local st = coroutine.status(co)
  if st ~= "suspended" then return "status=" .. st end
end)

print("OK")
"""

WRAP_CLOSE = """-- coroutine.wrap 的协程错死时要先关它的 tbc 变量（lcorolib.c:135 的
-- `lua_closethread(co, L)`）；`coroutine.resume` 不关。不关则 __close 永远
-- 不跑，x 停在 false（locals.lua:1031-1051 的现场）。
local function func2close (f) return setmetatable({}, {__close = f}) end
local x, y = false, false
local co = coroutine.wrap(function ()
  local xv <close> = func2close(function () x = true end)
  do
    local yv <close> = func2close(function () y = true end)
    coroutine.yield(100)
  end
  coroutine.yield(200)
  error(23)
end)
local b = co()
if b ~= 100 or x or y then
  io.stderr:write("wrap-close: first " .. tostring(b))
  os.exit(1)
end
b = co()
if b ~= 200 or x or not y then
  io.stderr:write("wrap-close: second " .. tostring(b))
  os.exit(1)
end
local a, msg = pcall(co)
if a or msg ~= 23 or not x or not y then
  io.stderr:write("wrap-close: " .. tostring(a) .. "/" .. tostring(msg) ..
                  "/" .. tostring(x) .. "/" .. tostring(y))
  os.exit(1)
end
print("OK")
"""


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

def sib_proto_src() -> str:
    """「父 proto 已老、兄弟子 proto 未生」的靶子（加载期 p 写入屏障）。

    形状是要凑的：`load_proto` 先装常量再装子 proto，**每个子 proto 收口处
    一个安全点**，所以兄弟函数越多、每个兄弟自己的常量越多，就越可能有分代
    minor 落在"父已被锚点表标过好几轮（老了）、这个兄弟还没出生"的窗口里。
    窗口开了以后，父的 `p` 里那个新子 proto 没有屏障 → 下一轮 minor 收掉它
    → 下一个兄弟的 `load_proto` 遍历父时读已释放内存。
    **常规构建不报**（内存恰好没被复用），判据是 asan——值比对就更别提了。
    实测：摘掉 load.cppm 里那条 `barrier_gc(rp, child)` 才响。
    """
    lines = ["-- 生成于 negctl.py：几十个兄弟函数，每个自带几十个常量"]
    for i in range(60):
        lines.append("local function f%02d(x)" % i)
        for j in range(40):
            lines.append('  local k%02d_%02d = "s%02d-%02d-padding-avoid-dedup"'
                         % (i, j, i, j))
        lines.append('  return x .. "tail-%02d"' % i)
        lines.append("end")
    lines.append('return #f00("z")')
    return "\n".join(lines) + "\n"


# 加载期锚点的靶子（缺口 ②）：一个有常量、有嵌套函数的 chunk。
# 探针跑法是 `--load-gc-stress`——每个加载期安全点做**完整一轮**收集，
# 于是"半成品只活在 C++ 局部里"这一格被直接暴露成 UAF。
LOAD1 = """local a = "hello world constant one"
local b = "another long string constant"
local c = 1.25
local d = 99
function f(x) return x + 1 end
function g(y) local t = {1, 2, 3} return t end
local h = function(z) return z * 2 end
return a, b, c, d, f(1), g(1), h(2)
"""

# 紧急回收抬根的靶子：闭包带 upvalue + 协程 + yield。
# 形状要求：新对象写进**当前帧 top 之上**的槽（OP_CLOSURE 的 ra 正是这种），
# 然后在那之前再来一次可失败分配（find_upval 建 UpVal）。
CLO1 = """local t = {}
local co = create(function()
  for i = 0, 5 do
    local x = i * 10
    t[i] = function() return x end
    yield(i)
  end
end)
for k = 0, 6 do resume(co) end
local out = ""
for i = 0, 5 do out = out .. (t[i] == nil and "N" or "Y") end
return out
"""

# coroutine.wrap 的靶子：wrap 里"协程只活在 C++ 局部里"那段（参考靠
# lua_newthread 的返回值压栈锚住，本侧靠锚点表）。
WRAP1 = """local n = 0
local g = wrap(function(a, b) local c = yield(a + b, a - b) return c, c * 1 end)
for i = 0, 6 do
  local ok, v = pcall(g, i, i + 1)
  if ok then n = n + (type(v) == "number" and v or 0) end
end
return n
"""

# ---------- 内存帽探针的判据与梯子 ----------
# **只认 asan/ubsan 的报告，不认退出码。** 驱动在加帽 OOM 时只往 stderr 打
# `OOM\tN` 并以 0 退出（那是帽的合法副作用，不是 bug），所以"退出码非 0"这条
# 判据既抓不到 OOM、又会把别的东西误判成命中。
# 原来这里靠 `"AddressSanitizer" in out` 子串判，而 **LeakSanitizer 的收尾行是
# `SUMMARY: AddressSanitizer: N byte(s) leaked`** —— 子串匹配把它当成了 UAF。
# 现场：本批预检三条帽探针"在干净构建上就响"，实际是启动期 OOM ⇒ VM 没关 ⇒
# LSan 报泄漏。所以 ① 精确匹配报告头，② 跑 asan 驱动一律 `detect_leaks=0`
# （memcap.py 波 4 就学过这条，negctl 抄了形状没抄这两处）。
ASAN_HIT = re.compile(r"ERROR: (AddressSanitizer|UndefinedBehaviorSanitizer)"
                      r"|runtime error: \w+")
RETRY_RE = re.compile(r"^RETRY\t(\d+)", re.MULTILINE)
OOM_RE = re.compile(r"^OOM\t(\d+)", re.MULTILINE)


def probe_env(name):
    """跑一条探针该用的环境变量。

    `tool` 类（跑仓库里的 Python 判据工具）与语料类网必须指到 **asan 那一棵树**：
    negctl 只重建 `build-asan`，而工具自己读 `LUACPP_BUILD` 找要跑的可执行文件，
    默认值是 `build`。两边不一致的后果不是报错而是**静默跑旧二进制**——分片树里
    根本没有 `build/`，工具就退化成"找不到文件"（预检当场响），而在主树里跑则
    会读到上一轮变异留下的产物，把"没抓到"写成结论。

    **预检与变异循环共用这一个函数**：两处各写一份 env，改一处忘另一处，
    预检验证的就是另一个二进制，等于没验。
    """
    p = CFG.probe(name)
    if p.get("kind") in ("tool", "net"):
        return dict(os.environ, LUACPP_BUILD=ASAN)
    return None


def run(cmd, env=None, timeout=None):
    """跑一条命令，返回 (退出码, stdout+stderr)。

    **超时必须杀整个进程组，不能只杀直接子进程**（实测代价：每跑一次 negctl
    泄漏几个 GB，几轮下来 21G swap 全满，内核 OOM killer 开始杀微信和 clangd）。
    机制：探针跑 `python3 tablediff.py`，它再 fork 出 `vmdriver`；变异让 VM 死
    循环时 vmdriver 卡住，tablediff 本来会在自己的 180s 超时里收掉它——**但
    negctl 的 30s 先到，SIGKILL 掉的是 tablediff**，那个 180s 定时器随它一起
    消失，vmdriver 变成孤儿一直转圈并持续吃内存（现场看到跑了 13 小时、RSS
    2.4G 的）。`subprocess.run(timeout=)` 只杀直接子进程，救不了孙子。所以
    `start_new_session=True` 让探针自成一个进程组，超时就 `killpg` 整组端掉。

    **binary + latin-1，不用 text=True**：语料打印的字段里可能有任意字节
    （`string.char(0)`、非 UTF-8 串、被变异改坏的字符串），utf-8 解码会抛
    UnicodeDecodeError 把**整个 negctl 运行**掀掉（波 1-B 实测：一条变异让
    消息里出现残缺的 UTF-8 序列，跑到第 3 条就崩了）。latin-1 是
    1 字节 ↔ 1 字符的双射，判据只看"退没退出"，不受影响。
    """
    lim = RUN_TIMEOUT if timeout is None else timeout
    with subprocess.Popen(cmd, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, env=env,
                          stdin=subprocess.DEVNULL,
                          start_new_session=True) as proc:
        try:
            out, _ = proc.communicate(timeout=lim)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                proc.kill()
            try:
                proc.communicate(timeout=10)  # 管道收干净，别留 fd
            except Exception:
                pass
            return 124, "TIMEOUT"
    # utf-8 + errors="replace"：**不许用 text=True**（残缺序列会抛，把整个
    # 运行掀掉），也不许用 latin-1（中文日志全成乱码，读不懂的日志等于没有）。
    dec = lambda b: b.decode("utf-8", errors="replace")  # noqa: E731
    return proc.returncode, dec(out)


# ---- 孤儿探针清扫 -----------------------------------------------------------
# 上面的 killpg 管得住"我们主动超时"，管不住 negctl 自己被 SIGKILL 留下的东西
# （AGENTS.md 记着：后台跑时 SIGINT 叫不动，只能 SIGKILL，而 SIGKILL 不走
# finally）。所以每次运行**开头和结尾**各扫一遍。判据锚在"可执行文件是我们
# 编出来的二进制"上——只按命令行匹配会误杀用户手跑的 vmdriver，只按 RSS 匹配
# 会杀到 clangd。再加"不是本次运行的后代"和"活了 5 分钟以上"两道闸。
STRAY_MIN_AGE_S = 300
# main() 解析完参数再补进来的额外构建目录（插桩档的 --instrumented、分片树）。
STRAY_ROOTS = []


# /proc/<pid>/stat 的字段偏移。comm（第 2 项）可以带空格甚至括号，所以只能按
# **最后一个 ')'** 切，切完之后 tail[0] 是第 3 项 state ⇒ **tail[i] = 第 i+3 项**。
# 这里数错过一次三位：把 pgrp 当 ppid、把 vsize 当 starttime，结果是"清扫器
# 一条都找不到"（看起来像没泄漏）。所以偏移写成常量并各配一条断言式注释。
_F_STATE, _F_PPID, _F_PGRP = 0, 1, 2      # 第 3/4/5 项
_F_STARTTIME, _F_RSS = 19, 21             # 第 22/24 项
_HZ = os.sysconf("SC_CLK_TCK")
_PAGE_KB = os.sysconf("SC_PAGE_SIZE") // 1024


def _uptime_s():
    return float(open("/proc/uptime").read().split()[0])


def _procinfo(pid):
    """返回 (ppid, 已运行秒数, RSS 千字节)，取不到就抛。"""
    with open(f"/proc/{pid}/stat", "rb") as fh:
        tail = fh.read().rsplit(b")", 1)[1].split()
    return (int(tail[_F_PPID]),
            _uptime_s() - int(tail[_F_STARTTIME]) / _HZ,
            int(tail[_F_RSS]) * _PAGE_KB)


def _descendants():
    """本进程及其所有后代的 pid。清扫器靠它放行"本次运行正在跑的探针"。"""
    kids = {}
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        try:
            kids.setdefault(_procinfo(int(d))[0], []).append(int(d))
        except (OSError, IndexError, ValueError):
            continue
    seen, stack = set(), [os.getpid()]
    while stack:
        for c in kids.get(stack.pop(), ()):
            if c not in seen:
                seen.add(c)
                stack.append(c)
    return seen


def sweep_strays(label, kill=True):
    """清扫上一轮泄漏的孤儿探针，返回 (条数, KB)。

    四道闸，缺一条就会误杀：① 可执行文件在构建目录里；② **父进程已经是
    systemd**（孤儿的签名——开发者手跑的进程父进程是 shell，绝不会被扫到）；
    ③ 不是本次运行的后代；④ 活了 5 分钟以上（另一棵树的构建产物可能正在用）。
    """
    roots = [os.path.abspath(os.path.join(ROOT, "build")),
             os.path.abspath(os.path.join(ROOT, "build-asan"))]
    roots += [os.path.abspath(r) for r in STRAY_ROOTS]
    if ASAN:
        roots.append(os.path.abspath(ASAN))
    live = _descendants()
    n, rss_kb = 0, 0
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        pid = int(d)
        if pid in live:
            continue
        try:
            exe = os.path.realpath(f"/proc/{pid}/exe")
        except OSError:
            continue
        if not any(exe.startswith(r + os.sep) for r in roots):
            continue
        try:
            ppid, age_s, rss_k = _procinfo(pid)
            pcomm = open(f"/proc/{ppid}/comm", "rb").read().decode()
        except (OSError, IndexError, ValueError):
            continue
        if "systemd" not in pcomm:
            continue  # 父进程还活着 ⇒ 是别人正在跑的，不是孤儿
        if age_s < STRAY_MIN_AGE_S:
            continue
        try:
            cmd = open(f"/proc/{pid}/cmdline", "rb").read() \
                .replace(b"\0", b" ").decode("utf-8", "replace").strip()
        except OSError:
            cmd = ""
        if kill:
            # **只有孤儿自己是进程组组长时才 killpg。**
            #
            # 现场（2026-11-04，`./test.sh negctl` 两次红）：并行分片里
            # 1/2/4 的日志是 **0 字节**，而 3/5 完整 —— `>file 2>&1` 下 Python
            # 是块缓冲，**只有 SIGKILL 才会一个字节都不留**。代码里唯一的
            # SIGKILL 就是这里，而 `negctl_fan` 起分片时**没有 setsid**，所以
            # 每个分片都和 `test.sh` 同一个进程组；某个分片先跑完，它的收尾
            # 清扫若扫到一条"pgid 恰好等于我们这一组"的孤儿（本会话早先在前台
            # 手跑、父进程已退出被 systemd 收养的二进制完全可能是这样），
            # `killpg` 就把**兄弟分片连同它自己**一起端掉。症状极具误导性：
            # 看起来像 OOM，而系统级与 cgroup 级的 oom_kill 计数**都是 0**。
            #
            # 判据：孤儿的 pgid == pid ⇒ 它是组长，killpg 只影响它这一组；
            # 否则只能杀它自己（它的子进程留给下一轮/系统）。**宁可漏杀，
            # 不许杀掉自己这一组** —— 漏杀下一轮还会扫到，自毁当场丢结论。
            try:
                own_group = os.getpgid(pid) == pid
            except OSError:
                own_group = False
            try:
                if own_group:
                    os.killpg(pid, signal.SIGKILL)
                else:
                    os.kill(pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                try:
                    os.kill(pid, signal.SIGKILL)
                except OSError:
                    continue
        n, rss_kb = n + 1, rss_kb + rss_k
        print(f"  [{label}] {'杀掉' if kill else '疑似'}孤儿探针 pid={pid} "
              f"已跑 {age_s}s 占 {rss_k // 1024}MB：{cmd[:80]}")
    if n:
        print(f"  [{label}] 共 {n} 条，约 {rss_kb // 1048576}MB")
    return n, rss_kb


def asan_env():
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = ",".join(
        x for x in (env.get("ASAN_OPTIONS", ""), "detect_leaks=0") if x)
    return env


# 帽**必须按语料自己的需求量出来**，不能写死。写死的梯子已经悄悄失效过两次，
# 而且两次的方向相反（这正是"写死"必然的下场）：
#   * memcap.py 那份（64K…4M）后来**全部高于**峰值 ⇒ 一次都触发不了失败路径，
#     "压过了"成了空话（波 4 实测：摘掉紧急重试，2400 例照样全过）；
#   * negctl 这份（700…3400）后来**全部低于**装配基线（库越写越长，debug 那批
#     又加了 13 个函数 + registry 的三张子表）⇒ 启动期就 OOM，语料一行没跑，
#     探针空转。本批是预检把它逼出来的（三条探针"干净构建上就响"）。
# "跑通了"的判据：退出码 0 **且** 没报 not enough memory **且** 不是超时。
# （memcap.py 那边写成"输出以 OK 开头"，因为它的语料是 `return 值` 形状；探针
# 语料是 `print(...)` 形状，那样会把跑通的判成跑不通 ⇒ 二分一路顶到 8M 交回
# None，梯子退化成写死的那四条。这里用与输出格式无关的判据。）
_NEED_CACHE = {}


def corpus_need(drv, path):
    """这份语料能跑完的最小帽（二分）。量不出来给 None。"""
    key = (drv, path)
    if key in _NEED_CACHE:
        return _NEED_CACHE[key]

    def fits(cap):
        rc, out = run([drv, f"--max-mem={cap}", path], env=asan_env())
        return (rc == 0 and "not enough memory" not in out
                and "TIMEOUT" not in out and not ASAN_HIT.search(out))

    lo = int(CFG.get("negctl.baseline_min", 1024))
    hi = int(CFG.get("negctl.baseline_max", 8_000_000))
    step = int(CFG.get("negctl.baseline_step", 512))
    if not fits(hi):
        _NEED_CACHE[key] = None  # 这份语料在 8M 下都跑不通（变异把它改坏了）
        return None
    while lo + step < hi:
        mid = (lo + hi) // 2
        if fits(mid):
            hi = mid
        else:
            lo = mid + 1
    _NEED_CACHE[key] = hi
    return hi


def caps_ladder(drv, path):
    """从"必挂"到"宽松"的帽梯子，**以语料自己的需求为中心**。

    **两段**，缺一不可：

    * 粗档（1.25× 铺）：覆盖"远低于需求 → 远高于需求"整段，让每次分配失败
      发生在**不同的对象**上（有些机制只在"加载期失败"或"库调用中途失败"才暴露）。
    * 细档（`need` 附近，步长 `max(32, need//1024)`）：**窗口可以只有一次分配那么宽**。
      现场：`wrap-anchor` 的窗口实测是 27968 与 28096 两档（128 字节），
      1.25× 的粗档正好从它上面跨过去 ⇒ 探针"安静"，而机制其实被摘了。
      这条是本批用手工密集扫帽才发现的——**梯子的密度本身就是判据的一部分**。
    """
    need = corpus_need(drv, path)
    base_min = int(CFG.get("negctl.baseline_min", 1024))
    base_max = int(CFG.get("negctl.baseline_max", 8_000_000))
    if need is None:
        return [base_max, base_max // 2, base_max // 4, base_max // 8]
    caps = set()
    c = max(base_min, need // int(CFG.get("negctl.coarse_start_div", 16)))
    while c <= need * int(CFG.get("negctl.coarse_end_mul", 2)):
        caps.add(c)
        c = int(c * float(CFG.get("negctl.coarse_ratio", 1.25))) + 1
    step = max(int(CFG.get("negctl.fine_step_min", 32)),
               need // int(CFG.get("negctl.fine_step_div", 1024)))
    lo = max(base_min, int(need * float(CFG.get("negctl.fine_lo", 0.7))))
    hi = int(need * float(CFG.get("negctl.fine_hi", 1.15)))
    n = 0
    c = lo
    # 上限 400 档：单次运行 ~10ms，最多数秒
    while c <= hi and n < int(CFG.get("negctl.fine_max", 400)):
        caps.add(c)
        c += step
        n += 1
    return sorted(caps, reverse=True)


def run_caps(drv, path, caps=None):
    """在若干内存帽下跑一遍；**任一个帽冒出 asan/ubsan 报告就算这张网抓到了**。

    三条都是波 4 的教训落到 negctl 自己身上（原来那三条只落在 memcap.py 里，
    于是同一个洞在这里又开了一次）：
      1. 帽按语料自己的需求现量（`caps_ladder`），不写死；
      2. 跑 asan 驱动一律 `detect_leaks=0`，且只精确匹配报告头 ⇒ LSan 的泄漏
         收尾行不再冒充 UAF；
      3. **收尾要求至少压到一次分配失败**（驱动打 `RETRY\tN` = 失败后救回来，
         `OOM\tN` = 失败到救不回来。两条都说明紧急回收真的跑过）。一次都没压到，
         这批帽就是空的，"探针安静"不等于"机制没问题"——那正是本工具立身要防的
         假信心，所以这里**判红**而不是放过。
    """
    caps = caps or caps_ladder(drv, path)
    env = asan_env()
    pressed = 0
    # **梯子内部并行**：各档之间彼此独立（同一份只读语料、各自一个驱动进程）。
    # 串行时一档一次进程启动，实测 `cap-closure` 一条探针就能到 400s，把一个
    # 并行分片从 45s 拖到 402s——分片的墙钟由最慢的那条探针决定。
    # 梯子的**密度是判据的一部分**（AGENTS §4：窗口可能只有一次分配那么宽），
    # 所以这里只能并行，不能减档。
    # 按批提交：命中 asan 就停，浪费最多一批。
    from concurrent.futures import ThreadPoolExecutor
    width = max(1, int(CFG.get("negctl.caps_workers", 8)))

    def one(cap):
        return cap, run([drv, f"--max-mem={cap}", path], env=env,
                        timeout=PROBE_TIMEOUT)

    with ThreadPoolExecutor(max_workers=width) as ex:
        for i in range(0, len(caps), width):
            batch = caps[i:i + width]
            for cap, (rc, out) in ex.map(one, batch):
                if ASAN_HIT.search(out):
                    return 1, f"cap={cap} asan 响"
                for pat in (RETRY_RE, OOM_RE):
                    m = pat.search(out)
                    if m:
                        pressed = max(pressed, int(m.group(1)))
    if not pressed:
        return 1, (f"帽梯子（{len(caps)} 档，最松 {caps[-1]}）一次都没压到分配失败"
                   " ⇒ 探针空转，不是机制没问题")
    return 0, f"{len(caps)} 档帽安静（压到分配失败 {pressed} 次）"


# ---------------------------------------------------------------- 变异表
# 每条：name / 文件 / 原文 / 替换 / claim（这个机制凭什么不可省）
MUTATIONS = [
    dict(
        name="cmp-int-int-double",
        file="src/vm/lua.vm.cppm",
        old="    return is_integer(r) ? li < r->payload.i : lt_intfloat(li, r->payload.n);",
        new="    return static_cast<double>(li) <\n"
            "           (is_integer(r) ? static_cast<double>(r->payload.i)\n"
            "                            : r->payload.n);  // NEGCTL: 退回 double 比",
        claim="数字序比较把整数转成 double 再比（本侧 M5 起就有的写法，mathdiff 抓到）："
              "-9223372036854775808 与 ...807 转成 double 是同一个数 ⇒ "
              "math.max(minint, minint+1) 返回较小那个。参考 LTnum 两整数走整数比较",
        probes=["vm_tests", "math-plain"],
    ),
    dict(
        name="cmp-int-fitsf",
        file="src/vm/lua.vm.cppm",
        # 只框 return：声明 `b` 留在外面，它在三元 false 臂里仍被引用
        # ⇒ 不会产生"未使用变量"。框住整两行会被判"区域顶层含声明"。
        old="  return -b <= i && i <= b;",
        new="  return true;  // NEGCTL: 假装任何整数都装得进 double",
        claim="l_intfitsf（整数能否精确表示为 double，|i|<=2^53）：装不下时参考把"
              "浮点取整成整数再比。一律当装得下 ⇒ maxint<2^63 从 true 变 false、"
              "maxint>=2^63 从 false 变 true（两侧实测相反）",
        probes=["vm_tests"],
    ),
    dict(
        name="fmod-check-order",
        file="src/lib/lua.libs.impl.cpp",
        old="""  const double y = check_num(vm, base, narg, 2);  // 先 2 后 1，见上面注释
  const double x = check_num(vm, base, narg, 1);""",
        new="""  const double x = check_num(vm, base, narg, 1);
  const double y = check_num(vm, base, narg, 2);  // NEGCTL: 改回左到右""",
        claim="math.fmod 的两个 checknumber **先查第 2 参**：参考把它们写在同一个"
              "表达式里（lmathlib.c:141），求值顺序由构建决定，实测那个二进制从右"
              "往左（fmod() 报 #2）。改回左到右就是与参考的行为偏差（参数号错一位）",
        probes=["math-plain"],
    ),
    dict(
        name="interror-isnumber",
        file="src/lib/lua.libs.impl.cpp",
        old="""  double ignored = 0;
  if (present && lua::vm::to_number_coerce(&v, &ignored))
    argerr(vm, arg, "number has no integer representation");""",
        new="""  double ignored = 0;
  if (present && is_number(&v))  // NEGCTL: 判存储类型而不是"能不能当数"
    argerr(vm, arg, "number has no integer representation");""",
        claim="checkinteger 的文案分界：参考 interror 判 **lua_isnumber（含数字串）**，"
              "所以 \"3.5\" 报 no integer representation、\"x\" 才报 number expected。"
              "判存储类型会让数字串落到后者（跨库：string.rep/sub 与 math 全中）",
        probes=["math-plain"],
    ),
    dict(
        name="log-base-special",
        file="src/lib/lua.libs.impl.cpp",
        old="""    res = b == 2.0     ? std::log2(x)
          : b == 10.0  ? std::log10(x)
                       : std::log(x) / std::log(b);""",
        new="    res = std::log(x) / std::log(b);  // NEGCTL: 去掉 log2/log10 特例",
        claim="math.log 的底数特例（lmathlib.c:158）不是优化是规格：log(1000,10) 走"
              " log10 得 3.0，换底是 2.9999999999999996（逐位不同，实测）",
        probes=["math-plain"],
    ),
    dict(
        name="project-mersenne",
        file="src/lib/lua.libs.impl.cpp",
        old="  for (int sh = 1; (lim & (lim + 1)) != 0; sh *= 2) lim |= (lim >> sh);",
        new="  // NEGCTL: 不摊开 1 位，直接拿 n 当掩码（区间端点会取不到）",
        claim="math.random 的区间投影（lmathlib.c:570）先把 n 摊成不小于它的梅森数"
              "再掩码拒绝。少了摊开：n 不是 2^k-1 时高位被抹掉，**某些值永远取不到**"
              "（驱动尾部那条 INTERVALS 性质会翻成 false）",
        probes=["math-plain"],
    ),
    dict(
        name="extreme-first-wins",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (vm::lessthan(vm, a, b)) best = i;",
        new="    if (!vm::lessthan(vm, b, a)) best = i;  // NEGCTL: 相等时换成后者",
        claim="math.max/math.min 相等时返回**先出现**的那个（参考只在严格小于时移动"
              "下标）。改成「不小于就换」 ⇒ max(3, 3.0) 从整数 3 变成浮点 3.0",
        probes=["math-plain"],
    ),
    # ============ M6 波 4：string.format（lstrlib.c 的 STRING FORMAT 段）============
    # 这一族的特色：**结果缓冲与"规格合法性"是隐式契约**。参考是 C，它把
    # "snprintf 的返回值可能大于缓冲"这类事交给 luaL_Buffer 的扩容去兜，
    # 一个"看起来更保守"的实现（夹住、不扩、少跳一步）反而立刻偏离逐字节。
    dict(
        name="format-add-shrinks-by-n",
        file="src/lib/lua.libs.impl.cpp",
        old="    buf.resize(start + static_cast<std::size_t>(n));",
        new="    buf.resize(buf.size() - static_cast<std::size_t>(n));  // NEGCTL",
        claim="Out::add 是 luaL_addsize：收拢成'**从 start 起** n 个字节'。从尾部丢掉 n 个"
              "（本批真实犯过的错）会让每个规格后面拖一串 resize 补出来的 0——"
              "`[%s]` 配 abc 出来是 abc\\0\\0…。值比对一眼就看见，但**只截前 40 字节的"
              "探针看不见**，所以语料要测整条相等。"
              "**反面教材**：我第一版登记的这条是'夹在 room 上'，实测是等价变异——"
              "合法规格的最坏输出（`%.99f` 配 1e308 = 409）压根不超过腾出的空间，"
              "那道 min 永远不触发。据此把多余的余量删了（见 Out 的注释）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-s-no-modifier-hatch",
        file="src/lib/lua.libs.impl.cpp",
        old="        if (form.size() == 2) {  // 无修饰符 ⇒ 原样（**含内嵌 NUL 的全长**）",
        new="        if (false) {  // NEGCTL: 无修饰符也走 sprintf",
        claim="%s 的第一道逃生门：无修饰符时 luaL_addvalue **整条原样**。走 sprintf 就"
              "用 C 串 ⇒ `string.format('%s', 'a\\0b')` 从 3 变 1（参考实测 3）。"
              "顺带把 5000 字的串截到 MAX_ITEM",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-s-long-hatch",
        file="src/lib/lua.libs.impl.cpp",
        old="        if (form.find('.') == std::string::npos && s.size() >= 100) {",
        new="        if (false) {  // NEGCTL: 去掉'无精度且够长'那道逃生门",
        claim="%s 的第二道逃生门（loadlib 注释原话：no precision and string is too long"
              " to be formatted）：`%99s` 配 120 字的串，参考给 **120**（原样拼），"
              "少了这道门就被截到缓冲里。两道门少任何一道都只错一半形状，所以要分开摘",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-quote-always-3digits",
        file="src/lib/lua.libs.impl.cpp",
        old='          k + 1 < s.size() && c_isdigit(s[k + 1]);  // 参考读 NUL ⇒ false',
        new="            true;  // NEGCTL: 一律补零到三位",
        claim="addquoted 只在**下一个字符是数字**时写满三位（否则 \\1 与 \\12 读歧义）。"
              "一律三位是'更规整'的写法，但参考实测 `string.format('%q', 'a\\1b')` 给"
              "的是 \"a\\1b\"（6 字符），不是 \"a\\001b\"",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-quote-minint-decimal",
        file="src/lib/lua.libs.impl.cpp",
        old="        if (v.payload.i == INT64_MIN)",
        new="        if (false)  // NEGCTL: mininteger 也走十进制",
        claim="参考对 mininteger 换 0x 形式（十进制那个形状 `-9223372036854775808` 会被"
              "读成'一元负号 + 超出无符号范围'，不是合法字面量）。实测 %q 给 "
              "0x8000000000000000。**这是 %q 的'可读回'契约**，不是显示偏好",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-get2digits-one-digit",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (p < form.size() && c_isdigit(form[p])) ++p;\n  }\n  return p;",
        new="  }\n  return p;  // NEGCTL: 宽度只吃一位",
        claim="get2digits 吃**两位**（所以 %99d 合法、%1000d 整条作废）。只吃一位的话 "
              "`%99d` 会停在 '9' 上 ⇒ 报 invalid conversion specification，官方语料里"
              "大量 %9.2f 之类的宽度全废",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-check-no-width0-rule",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (fat(p) != '0') {  // 宽度不能以 '0' 开头",
        new="  if (true) {  // NEGCTL: 不查'宽度以 0 开头'",
        claim="checkformat 的 `if (*spec != '0')`：宽度**不许**以 '0' 开头（'0' 只能当 "
              "flag）。摘掉后 `%099s` 被当成合法（实测参考报 invalid conversion "
              "specification: '%099s'）。注意 `%099d` **仍然合法**——那条走的是 '0' 是 "
              "L_FMTFLAGSI 里的 flag，两件事别混",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-check-precision-always",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (fat(p) == '.' && precision) {",
        new="    if (fat(p) == '.') {  // NEGCTL: 忽略 precision 参数",
        claim="checkformat 第 4 参 precision：'c'/'s'/'p' 传 0（**不许带精度**），数字族"
              "传 1。摘掉后 `%5.3c` 被放行（实测参考报 invalid conversion "
              "specification: '%5.3c'）。**语料必须带宽度那一版**：`%.5c` 两种实现都"
              "报错，只有 `%5.3c` 分得开——这是'点名生成会报错的形状'的第四种形态",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-p-null-uses-pointer",
        file="src/lib/lua.libs.impl.cpp",
        # 锚点必须**带上三元表达式的 else 支**：只摘问号那半的话，剩下的
        # `: std::string("(null)");` 会留在原地 ⇒ `expected ';' at end of
        # declaration`，变异编不过（波 8 实测，上一轮还把这种记成"抓到"了）。
        old="""            has_ptr ? hex_ptr(is_lcf ? pv.payload.p : pv.payload.gc)
                    : std::string("(null)");""",
        new="""            hex_ptr(is_lcf ? pv.payload.p : pv.payload.gc);  // NEGCTL
            // 摘掉 (null) 分支：nil/数/布尔 也照指针打""",
        claim="参考：`if (p == NULL) { p = \"(null)\"; form[strlen(form)-1]='s'; }` ⇒ "
              "nil/数/布尔给 (null)（实测 `[%10p]` 配 nil 得 `[    (null)]`，宽度作用在"
              "**字符串**上）。直接喂指针给 %p 除了崩溃没有可比的形式",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-pct-pct-not-escaped",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (at(i) == '%') {  // %%\n      out.buf.push_back('%');",
        new="    if (false) {  // NEGCTL: %% 不转义，第二个 % 交给规格解析",
        claim="%% 必须在**主循环**里就地转义成字面 %。摘掉后第二个 % 会被当成规格开头 ⇒ "
              "`string.format('%%d', 7)` 去要实参、输出变成 7（实测参考给 '%d'）。"
              "语料 fm-pct-d 钉的就是这个",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-q-modifier-check-dropped",
        file="src/lib/lua.libs.impl.cpp",
        old="        if (form.size() != 2)\n          vm.error(\"specifier '%q' cannot have modifiers\", /*skip=*/1);",
        new="        // NEGCTL: 不查修饰符",
        claim="参考判据是 `form[2] != '\\0'` ⇒ 任何修饰符（宽度/精度/flag）都直接报错，"
              "而不是'忽略修饰符照样输出'。实测 `%5q` 报 specifier '%q' cannot have "
              "modifiers。**'忽略不认识的修饰符'是这类函数最常见的错法**",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-quotefloat-inf-as-hex",
        file="src/lib/lua.libs.impl.cpp",
        old='  if (x == HUGE_VAL) return "1e9999";',
        new='  if (false) return "1e9999";  // NEGCTL: inf 也走 %a',
        claim="%q 的输出必须是**Lua 能读回去的常量**：inf → 1e9999、-inf → -1e9999、"
              "NaN → (0/0)（实测）。走 %a 会得到 libc 的 'inf'/'-nan'，那是 %a 的显示"
              "形式，作为字面量读不回来。**同一个 inf 在 %a 与 %q 下要求不同**，"
              "这两条各有一格语料（fm-hex-inf / fm-quote-inf）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="format-hex-a-uses-own-float-io",
        file="src/lib/lua.libs.impl.cpp",
        old="        nb = num::sfmt(buf, out.maxitem, form.c_str(), x);\n        emit_buf();\n        break;\n      }\n      case 'f':",
        new="        nb = num::sfmt(buf, out.maxitem,\n"
            "                       form.back() == 'A' ? \"%.17llX\" : \"%.17llx\", x);\n"
            "        emit_buf();\n        break;\n      }\n      case 'f':",
        claim="参考在 C99 档把 lua_number2strx 定义成 l_sprintf(\"%a\")（luaconf.h:600），"
              "lstrlib.c:1013 那套手写十六进制**只在 C89 档编译**——照那段抄或者自己"
              "拼一条出码路都会丢 flags/宽度/精度（实测 %+a → '+0x1p+0'、%15a 右对齐、"
              "%.3a → '0x1.555p-2'）。这条变异把规格换成定精度，宽度/精度立刻失效",
        probes=["base-plain", "vm_tests"],
    ),
    # ============ M6 波 2a：debug 的内省面（ldblib.c + ldebug.c）============
    # 这一族的特色：**判据是文本，而文本的每一格都可能是"看起来合理但参考不是
    # 这么写的"**。所以变异全是"改回合理实现"那一类：false 代替 nil、1-based
    # 代替方言 0-based、按名字给 main 而不是按哨兵。
    dict(
        name="debug-upvaluejoin-no-barrier",
        file="src/lib/lua.libs.impl.cpp",
        old="""  vm.gc_.barrier_gc(reinterpret_cast<GCObject*>(f1),
                    reinterpret_cast<GCObject*>(up2));  // luaC_objbarrier""",
        new="""  // NEGCTL: 摘掉 luaC_objbarrier（黑闭包指白 UpVal ⇒ 前屏障）""",
        claim="参考 lua_upvaluejoin 的最后一行就是 `luaC_objbarrier(L, f1, *up1)`："
              "黑闭包新指一个白 UpVal，增量期不标灰就丢对象。**挂 dbg-plain 与 "
              "dbg-stress 两档**：它只在『标记期恰好把 f1 涂黑、把 up2 留在白』这个"
              "时机下才可能出问题——常规档一路绿灯不代表它不需要。**照抄参考的 GC "
              "协议，判据缺席时先怀疑探针的时机，别先删实现**。"
              "**实测三条探针全漏（dbg-plain / dbg-stress / vm_tests），"
              "已登记 uncatchable**。为什么难：join 之后那个 UpVal 虽然只活在黑闭包里，"
              "但闭包本身还挂在**线程栈**上，而线程每轮都会被重扫（traversethread）⇒ "
              "下一轮就补标了。要构造出真窗口，闭包必须**只经一张已涂黑的表**可达"
              "（局部变量要清空），且新 UpVal 要在该表被标黑**之后**才创建。"
              "与债-6b 同族（GC 时机窗口不可编程），不是覆盖面运气",
        uncatchable="GC 时机窗口：需要『黑表 → 黑闭包 → 本轮新建的白 UpVal』三者同时成立，"
                    "现有探针语言（Lua 语料 + --gc-stress + 内存帽）构造不出来。"
                    "屏障本身**照抄参考**（lua_upvaluejoin 最后一行 luaC_objbarrier），"
                    "不因为判据缺席就删——与 format-add-clamps-to-room 那条不同：那条是"
                    "本仓自造的余量，这条是参考的 GC 协议",
    ),
    dict(
        name="debug-pushfail-is-false",
        file="src/lib/lua.libs.impl.cpp",
        old="""  if (tt::novariant(arg_at(vm, base, narg, 1).tt) != tt::TUSERDATA) {
    set_nil(&vm.s(base));
    return 1;
  }""",
        new="""  if (tt::novariant(arg_at(vm, base, narg, 1).tt) != tt::TUSERDATA) {
    set_bool(&vm.s(base), false);  // NEGCTL: 把 fail 当成 false
    return 1;
  }""",
        claim="`luaL_pushfail` 的宏就是 lua_pushnil ⇒ 交回的是 **nil**，不是 false。"
              "直觉上 false 更'像失败'，但 `type(debug.getuservalue(1))` 在参考是 "
              "'nil'（实测），三处（getinfo 越界 / getuservalue / upvalueid 无效索引）"
              "一起错",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="debug-getupvalue-returns-nil-not-zero-values",
        file="src/lib/lua.libs.impl.cpp",
        old="""  Upvalue_ref ur;
  if (!aux_upvalue(&f, static_cast<int>(n), ur)) {
    vm.top() = base;
    return 0;
  }
  // 值先落 base+1、名字再落 base""",
        new="""  Upvalue_ref ur;
  if (!aux_upvalue(&f, static_cast<int>(n), ur)) {
    vm.ensure(base + 1);
    set_nil(&vm.s(base));  // NEGCTL: 无效索引交回 nil 而不是零个值
    if (vm.top() < base + 1) vm.top() = base + 1;
    return 1;
  }
  // 值先落 base+1、名字再落 base""",
        claim="参考 auxupvalue 是 `if (name == NULL) return 0;` ⇒ **零个返回值**。"
              "`select('#', debug.getupvalue(print, 0)) == 0`（实测）。交回 nil 是"
              "'更一致'的写法，但把'没有这个上值'与'上值是 nil'混成一谈",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="debug-index-stays-1-based",
        file="src/lib/lua.libs.impl.cpp",
        old="inline int to_ref_index(std::int64_t n) { return n >= 0 ? int(n + 1) : int(n); }",
        new="inline int to_ref_index(std::int64_t n) { return int(n); }  // NEGCTL",
        claim="DIALECT §3 把 debug.getlocal/setlocal 的变量索引翻成 0-based，本批"
              "把上值索引归进同一族。**只在边界平移一次**，内部逐字照抄参考的"
              " 1-based 算术。摘掉平移 ⇒ 四档局部名、(vararg)、setlocal 写槽全错",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="debug-main-checks-zero",
        file="src/lib/lua.libs.impl.cpp",
        old='    ar.what = (p.linedefined == -1) ? "main" : "Lua";',
        new='    ar.what = (p.linedefined == 0) ? "main" : "Lua";  // NEGCTL 照抄参考',
        claim="参考判 `linedefined == 0` 给 'main'，因为它的行号 1-based、主 chunk 是 0。"
              "本方言行号 0-based、主 chunk 哨兵是 **-1** ⇒ 照抄 `== 0` 会把**写在第 1 行"
              "的函数**误判成 main（实测 gi-named 那格翻脸）",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="debug-setmetatable-absent-means-nil",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (!present || (kind != tt::TNIL && kind != tt::TTABLE))",
        new="  if (kind != tt::TNIL && kind != tt::TTABLE)  // NEGCTL: 缺席当 nil",
        claim="参考判 `lua_type(L, 2)`，缺席是 LUA_TNONE ⇒ 报 'nil or table expected, "
              "got no value'（实测）。用 arg_at 把缺席读成 nil 就变成'摘掉元表'——"
              "**缺席与 nil 是两个值**，这一族在 base 库已经钉过一次（V105）",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="debug-funcname-ignores-tail",
        file="src/lib/lua.libs.impl.cpp",
        old="        if (ci != nullptr && !ci->tail && frame > 0) {",
        new="        if (ci != nullptr && frame > 0) {  // NEGCTL: 不看 CIST_TAIL",
        claim="参考 getfuncname 有 `!(ci->callstatus & CIST_TAIL)`：尾调用帧**推不出"
              "名字**（推名字要用调用者的字节码，而尾调用已经把那一帧跨过去了）。"
              "摘掉之后 gi-tail 那格从 'true/' 变成 'true/upvalue'，traceback 里的"
              "名字也跟着错",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="debug-traceback-level-not-preincremented",
        file="src/lib/lua.libs.impl.cpp",
        old="      const int n = last - level - kLevels2 + 1;",
        new="      const int n = last - (level - 1) - kLevels2 + 1;  // NEGCTL",
        claim="参考的 `while (lua_getstack(L1, level++, &ar))` 把 level++ 放在**循环"
              "条件**里，所以折叠分支算 n 时 level 已经是'下一层'。少这一次自增 ⇒ "
              "skipping 的数多 1、尾部少显示一帧（实测参考 21/23 行、变异 22/22 行）。"
              "**照抄语义要连循环形状一起抄**，'等价改写'在这里不等价",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="debug-lastlevel-is-size",
        file="src/lib/lua.libs.impl.cpp",
        old="  return static_cast<int>(th.cis.size()) - 1;",
        new="  return static_cast<int>(th.cis.size());  // NEGCTL",
        claim="lastlevel 要的是**最高的合法 level**（合法区间 0..size-1）。写成 size "
              "就是'帧数'，折叠点与尾部显示全错。两条变异（这条与上一条）分别盯"
              "n 的两个来源，**少一条都能被另一条掩盖**——所以不能只登记一条",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="debug-foreign-frame-reads-our-stack",
        file="src/lib/lua.libs.impl.cpp",
        old="    func = th->stack[static_cast<std::size_t>(th->cis[frame].func)];",
        new="    func = vm.s(th->cis[frame].func);  // NEGCTL: 拿错线程的栈",
        claim="`debug.getinfo(co, ...)` 的 ci.func 是**目标线程**的槽号。用 vm.s() "
              "索引我们自己的栈，读到的是同序号的另一个对象（实测 what 报成 'main'，"
              "traceback 里 [C] 那行变成 'vm:'）。**这一条是本批真实犯过的错**，"
              "是协程那格对拍把它抓出来的",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="debug-upvaluejoin-copies-value",
        file="src/lib/lua.libs.impl.cpp",
        old="""  f1->upvals[static_cast<std::size_t>(n1) - 1] = up2;""",
        new="""  state::uv_ref(f1->upvals[static_cast<std::size_t>(n1) - 1]) =
      state::uv_ref(up2);  // NEGCTL: 拷值而不是共享 UpVal""",
        claim="upvaluejoin 的契约是**共享 UpVal**：join 之后一方改另一方跟着变，"
              "且两个 upvalueid 相等（实测 true）。拷值只满足前半条的一半"
              "（当场相等、之后分道），id 那格立刻翻脸——**id 判据不是多余的**",
        probes=["dbg-plain", "vm_tests"],
    ),
    dict(
        name="chunk-id-string-keeps-46",
        file="src/err/lua.err.cppm",
        old="  constexpr std::size_t kFree = kIdSize - (kPre.size() + kRets.size() + kPos.size()) - 1;",
        new="  constexpr std::size_t kFree = kIdSize - (kPre.size() + kRets.size() + kPos.size());  // NEGCTL",
        no_template="`constexpr` 声明：运行期开关（`MUT`）不是常量表达式，插桩构建直接编不过。要救只能写成 `#ifdef` 双份、把`constexpr` 降级成 `const`，那会破坏「非变异路径逐字等于原文」这条支点，为 22s 不值得。",
        claim="参考 `bufflen -= LL(PRE RETS POS) + 1`，而 LL 是 sizeof-1 ⇒ 60-14-1=**45**。"
              "**这条变异是本网族的历史 bug 的活体标本**：原来那份实现写的就是 46，"
              "而它的单测断言也照抄 46 —— 实现与断言一起错，网永远绿。现在期望值来自"
              "直接链 liblua.a 调 luaO_chunkid 的实测。\n"
              "              **探针只能是 lex_tests**：dbgdiff 两侧 chunk 名都短，"
              "截断分支压根进不去（实测那条变异在 dbgdiff 上零翻脸）。"
              "vm_tests 也不挂：它从来不碰 chunk_id 的截断分支，挂上去只会"
              "制造一条'弱探针'（实测多次全漏）",
        probes=["lex_tests"],
    ),
    dict(
        name="debug-getinfo-rejects-gt-option",
        file="src/lib/lua.libs.impl.cpp",
        old="""  if (!options.empty() && options[0] == '>')
    argerr(vm, arg + 2, "invalid option '>'");""",
        new="""  // NEGCTL: 去掉库层的 '>' argcheck，让 aux_get_info 的 default 去拒""",
        claim="实测有**两条不同**的文案：`debug.getinfo(1, '>f')` 报 "
              "`invalid option '>'`（库层 luaL_argcheck），`debug.getinfo(1, 'Q')` 报 "
              "`invalid option`（auxgetinfo 的 default）。摘掉库层那道 ⇒ 两条都退化成 "
              "后者。**反面教训（登记在此，别再造这种变异）**：第一版登记的是"
              "`debug-getinfo-accepts-gt-option`（往 auxgetinfo 加一个 `case '>'`），"
              "首跑两条探针全绿——那不是盲区，是**假反命题**：库层已经先拦了，加进去的 "
              "`case '>'` 是**不可达代码**，摘它等于没摘。判据同 AGENTS §5 的"
              "'等价变异'：先手工验'摘掉之后输出真的变了'再登记",
        probes=["dbg-plain", "vm_tests"],
    ),
    # ============ M6 波 2c：debug.sethook/gethook（ldebug.c + ldo.c + ldblib.c）====
    # 这一族的特色：机制**长在 VM 里**，摘掉之后多数表现为【事件序列少一格/多一格】，
    # 而语料把五类事件、行号口径、ftransfer 都摊成了文本 ⇒ 一格都不能差。
    # 两条 GC/内存方向的（uses_top、抬 top）另说，见各自 claim。

    dict(
        name="hook-settraps-missing",
        file="src/vm/lua.vm.cppm",
        old="""  if (mask == 0) return;
  for (CallInfo& c : th.cis)
    if (!c.is_c) c.trap = true;""",
        new="""  if (mask == 0) return;
  // NEGCTL: 不沿 CI 链补 trap（参考 ldebug.c:116 的 settraps）""",
        claim="钩子是【在跑的过程中】装的：已经站在栈上的 Lua 帧的 trap 还是 false，"
              "不沿 CI 链补一遍，**本层剩下的代码一条事件都不发**（新函数才在 "
              "trace_call 里装 trap）。摘掉之后 hk-line-loop 起全空",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-vararg-no-defer",
        file="src/vm/lua.vm.cppm",
        old="  if (k == 0 && P::is_vararg(*ci.p->src)) return k;",
        new="  // NEGCTL: 变参函数的第 0 条也照常走 trace_exec",
        claim="参考的 luaG_tracecall 对变参函数 return 0（局部 trap 归零），CALL "
              "钩子推迟到 OP_VARARGPREP 之后发；本侧只有一份 trap 标志，不补这一档，"
              "行钩子就会**抢在 CALL 钩子前面**多发一次（实测：参考是 line 42, call, "
              "line 40，本侧第一版是 line 42, line 40, call）。这是本批**由语料抓出来"
              "的真 bug**，不是假想反命题",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-rethook-no-oldpc",
        file="src/vm/lua.vm.cppm",
        old="""  if (idx > 0) {
    const CallInfo& prev = vm.cis()[idx - 1];
    if (!prev.is_c) th.oldpc = static_cast<int>(prev.pc) - 1;  // pcRel
  }""",
        new="  // NEGCTL: 只发 RET 事件，不给调用者设 oldpc（参考 ldo.c:512）",
        claim="rethook 的后半句**与 return 钩子开关无关**：行钩子拿 oldpc 判【行变过"
              "没有】，漏了它，函数返回后的第一条指令会被当成换行 ⇒ 多一次 line 事件。"
              "参考把它放在 hookmask & MASKRET 那个 if 之外是有意的",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-callhook-no-pc-advance",
        file="src/vm/lua.vm.cppm",
        old="""  ci.pc++;
  // 参考这里写死 ftransfer=1，那是"第一个实参"的 **1-based** 编号；方言里
  // 同一个槽的编号是 0（DIALECT：`debug.getlocal` 的变量索引 0-based，而
  // ftransfer 就是这套编号里的一个索引）。
  call_hook(vm, event, -1, 0, ci.p->src->numparams);
  ci.pc--;""",
        new="""  // NEGCTL: 不前后移动 pc（参考 ldo.c:484 的 savedpc++/--）
  call_hook(vm, event, -1, 0, ci.p->src->numparams);""",
        claim="参考注释原话【hooks assume 'pc' is already incremented】：CALL 钩子里 "
              "`debug.getinfo(2,\"l\")` 看到的是**第一条指令之后**的位置。摘掉这一对，"
              "hk-pc 的 call 档行号就错一格",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-traceexec-no-savepc",
        file="src/vm/lua.vm.cppm",
        old="  ci.pc = static_cast<std::uint32_t>(k + 1);  // savepc",
        new="  // NEGCTL: 行/计数钩子期间不落 pc（参考 ldebug.c:947）",
        claim="行钩子里 `debug.getinfo(2,\"l\").currentline` 必须是**正在执行**的那条"
              "指令的行。参考在 luaG_traceexec 里先存 savedpc 再发事件；本侧对应把 "
              "ci.pc 前移。摘掉后钩子看到的行号退一条（hk-pc 的 line 档）",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-count-never-resets",
        file="src/vm/lua.vm.cppm",
        old="  if (counthook) th.hookcount = th.basehookcount;  // resethookcount",
        new="  if (counthook) th.hookcount = 0;  // NEGCTL: 不重置",
        no_template="锚点后面紧跟 `else`（悬挂 else）：包成 `if/else` 会关掉 if-chain，后面的 `else if` 失去配对。而最小化会把公共的 `else if` 行剥成后缀、重新制造同一个悬挂 else，所以这条**结构上**没有安全模板。",
        claim="resethookcount（ldebug.h:21）把计数恢复成 basehookcount，否则整轮只发"
              "一次 count 事件。hk-count 四档（cap=1/4/100/4000）钉的是**密度**，"
              "不只是【发过一次】",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-allowhook-gate-gone",
        file="src/vm/lua.vm.cppm",
        old="  th.allowhook = false;      // cannot call hooks inside a hook",
        new="  // NEGCTL: 不关重入（参考 ldo.c:458）",
        claim="钩子里再触发事件会**无限递归**：本侧 hn-reentry 那格在钩子里调两个 Lua "
              "函数，闸门一摘就是爆栈（不是【数字差一点】）。参考同一条 "
              "lua_assert(!L->allowhook)",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-allowhook-not-restored-at-pcall",
        file="src/state/lua.state.cppm",
        old="      cur->thread.allowhook = old_allowhook;",
        new="      // NEGCTL: 不在保护边界还原 allowhook（参考 ldo.c:1093）",
        claim="钩子里报错会跳过 call_hook 尾部的 allowhook=true（参考靠 longjmp 天然"
              "跳过，还原点在 luaD_pcall）。少了这条还原，**一次钩子报错之后本线程"
              "再也收不到任何钩子事件**；he-caught 之后紧跟的 he-alive 就是盯它的",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-yieldable",
        file="src/vm/lua.vm.cppm",
        old='  VM::NoYieldGuard nog{vm};  // 见上面"钩子里 yield 不可达"',
        new="  // NEGCTL: 钩子函数按可 yield 的普通调用跑（参考 hookf 用 lua_call）",
        no_template="RAII 守卫声明（`VM::NoYieldGuard nog{vm};`）：同 emergency-topraise。",
        claim="参考的 hookf 用 lua_call（= luaD_callnoyield）调钩子函数 ⇒ "
              "coroutine.yield 在钩子里报【attempt to yield across a C-call boundary】，"
              "且 coroutine.isyieldable() 在钩子里是 **false**（两条实测都进语料了）。"
              "顺带：正因为不可 yield，参考那套 CIST_HOOKYIELD（钩子里 yield 后 resume "
              "要回退一条指令）在本侧没有对应程序",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-ftransfer-not-shifted",
        file="src/vm/lua.vm.cppm",
        old="    call_hook(vm, kRet, -1, firstres - ci.func - 1, nres);",
        new="    call_hook(vm, kRet, -1, firstres - ci.func, nres);  // NEGCTL: 1-based",
        claim="ftransfer 是**局部变量索引**（DIALECT §3 那一族，0-based），参考的 "
              "firstres - ci->func 是 1-based ⇒ 方言必须减 1。不减的话 "
              "`debug.getlocal(2, ftransfer)` 读到的是**下一个**槽（tf-* 六格全红）。"
              "CALL 事件同族：参考写死 1，本侧写死 0",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-cret-results-not-relocated",
        file="src/vm/lua.vm.cppm",
        old="""  if (vm.cur->thread.hookmask & hook::kMaskRet) {
    const int dst = base + narg;
    vm.ensure(dst + n);
    for (int i = n - 1; i >= 0; i--) vm.s(dst + i) = vm.s(base + i);
    vm.top() = dst + n;
  } else {
    vm.top() = base + n;
  }""",
        new="  vm.top() = base + n;  // NEGCTL: 不按参考布局重摆 C 帧结果",
        claim="参考的 C 函数把结果**压**在实参之上，本侧的 CFn 契约是【结果写回 base】。"
              "这个布局差会从 ftransfer 的**射程**漏到可观测面：钩子里 "
              "`debug.getlocal(2, ftransfer + k)` 要读到的正是那串结果。重摆只在装了 "
              "return 钩子时发生（常规路径零改动），代价是钩子开着时多一次 n 格拷贝。"
              "摘掉它 tf-sin/tf-concat/tf-max 读回 nil",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-return01-fastpath-ignores-hookmask",
        file="src/vm/lua.vm.cppm",
        old="""    case P::OP_RETURN0: {
      if (vm.cur->thread.hookmask != 0) {  // 参考 lvm.c:1209：有钩子就走慢路""",
        new="""    case P::OP_RETURN0: {
      if (false) {  // NEGCTL: 快路不查钩子（参考 lvm.c:1209 要查）""",
        claim="OP_RETURN0/1 是【零分配返回】的快路，它自己弹帧、不走 poscall ⇒ RET "
              "钩子发不出来。参考为此在 L->hookmask 非 0 时改走 poscall（源码注释 "
              "no hurry...）。摘掉之后 function () end() 这类返回一个值的函数少一格 "
              "return",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-poscall-no-rethook",
        file="src/vm/lua.vm.cppm",
        old="""  if (vm.cur->thread.hookmask != 0)
    hook::rethook(vm, vm.cis().size() - 1, nres);""",
        new="  // NEGCTL: 收尾不发 RET 钩子（参考 ldo.c:607 的 luaD_poscall）",
        claim="RET 事件的唯一发点在 luaD_poscall 开头（moveresults 之前），因为它读的"
              "是被返回函数自己留在栈上的那串值。摘掉之后 hk-cr 只剩 call",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-ccall-no-callhook",
        file="src/vm/lua.vm.cppm",
        old="""      if (vm.cur->thread.hookmask & hook::kMaskCall)
        hook::call_hook(vm, hook::kCall, -1, 0, vm.top() - func - 1);""",
        new="      // NEGCTL: C 函数不发 CALL 钩子（参考 precallC，ldo.c:651）",
        claim="C 函数同样进 CALL 事件（参考在 precallC 里、**推帧之后**发），官方 "
              "db.lua 的 eqseq(inp, {3}) 就是拿 math.sin 测的。摘掉之后 "
              "hk-cr/hk-tail/tf-sin 全红",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-lua-entry-no-tracecall",
        file="src/vm/lua.vm.cppm",
        old="      hook::trace_call(vm, vm.cis().back());",
        new="      // NEGCTL: 进 Lua 帧不装 trap、不发 CALL 钩子（luaG_tracecall）",
        claim="这一行同时管两件事：给新帧装 trap（行/计数钩子的开关），以及发 Lua "
              "函数的 CALL 钩子。摘掉之后 Lua 函数一侧全哑",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-tailcall-no-tracecall",
        file="src/vm/lua.vm.cppm",
        old="          hook::trace_call(vm, ci);",
        new="          // NEGCTL: 尾调用复用帧不补 trace_call（参考 goto startfunc）",
        claim="尾调用的 Lua 目标**复用当前帧**（不经过 precall），所以参考靠 goto "
              "startfunc 重新走一遍入口逻辑；本侧必须在改写完之后自己调一次。摘掉之后 "
              "hk-tail 少掉全部 tail call 事件",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-find-hook-uses-main-thread",
        file="src/vm/lua.vm.cppm",
        old="""  Value key;
  state::set_thread(&key, vm.cur);
  const Value* f = vm.gc_.t_get(obj::gco2t(gc_value(tab)), key);""",
        new="""  Value key;
  state::set_thread(&key, vm.main_co);  // NEGCTL: 恒查主线程的钩子
  const Value* f = vm.gc_.t_get(obj::gco2t(gc_value(tab)), key);""",
        claim="钩子是**线程局**的（参考 L->hook 每 lua_State 一份，hookf 用 "
              "lua_pushthread 取键）。恒查主线程 ⇒ debug.sethook(co, f, \"c\") 那种给"
              "协程装钩子的形状全哑（ht-co）；反过来【协程里装的钩子漏到主线程】也会被 "
              "hk-* 的序列抓到",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-key-table-not-weak",
        file="src/lib/lua.libs.impl.cpp",
        old='    vm.gc_.t_set(t, k, v);                    // hooktable.__mode = "k"',
        new="    // NEGCTL: 不建弱键（参考 ldblib.c:373 的 hooktable.__mode = k）",
        claim="官方 db.lua:328 直接断言 `getmetatable(registry._HOOKKEY).__mode == "
              "\"k\"`。弱键的意义是【线程死了钩子函数就跟着放掉】——不弱就是拿 registry "
              "当协程的墓碑。**注意：摘掉 __mode 不会让 hookkey-entry/cleared 两格变红**，"
              "它们测的是 rawset/rawremove 的可见性，不是生死；钉形状的是 hookkey 那格",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-key-metatable-not-self",
        file="src/lib/lua.libs.impl.cpp",
        old="    vm.gc_.set_metatable(t, t);               // metatable(hooktable) = hooktable",
        new="    // NEGCTL: 不给 _HOOKKEY 设元表（参考 ldblib.c:376）",
        claim="参考那张表的元表**就是它自己**（lua_pushvalue(L, -1); "
              "lua_setmetatable(L, -2)）——一个少见的自指结构，官方 db.lua 靠 "
              "`getmetatable(...).__mode` 读到 k 正是走这条自指。摘掉之后 hookkey 那格"
              "的 mt 变 nil",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-mask-string-order",
        file="src/vm/lua.vm.cppm",
        old="""  if (mask & kMaskCall) s += 'c';
  if (mask & kMaskRet) s += 'r';""",
        new="""  if (mask & kMaskRet) s += 'r';
  if (mask & kMaskCall) s += 'c';  // NEGCTL: 交换 c/r 的出串顺序""",
        claim="unmakemask 的出串顺序是**固定的 c,r,l**（ldblib.c:352）。lcr 装进去、"
              "gethook 交回的是 crl 而不是 lcr——顺序不是排版细节，它是这个 API 的"
              "返回值本身（hg-3 钉死）",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-sethook-count-required",
        file="src/lib/lua.libs.impl.cpp",
        old="    count = static_cast<int>(opt_int_at(vm, base, narg, arg + 3, 0));",
        new="    count = static_cast<int>(check_int_at(vm, base, narg, arg + 3));",
        claim="参考是 luaL_optinteger(L, arg+3, 0)：**缺席取 0**。改成 check 版，"
              "debug.sethook(f, \"l\")（不写 count，最常见的那种写法）直接报 number "
              "expected, got no value。**这条是本批第一版真实写错并被冒烟测试抓住的**，"
              "登记在此作为【合理实现不等于参考实现】的样本",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-sethook-checks-func-first",
        file="src/lib/lua.libs.impl.cpp",
        old="""    const Value m = strlib::str_arg_value_at(vm, base, narg, arg + 2);
    check_type(vm, vm.s(base + arg), tt::TFUNCTION, arg + 1);""",
        new="""    check_type(vm, vm.s(base + arg), tt::TFUNCTION, arg + 1);  // NEGCTL: 先判函数
    const Value m = strlib::str_arg_value_at(vm, base, narg, arg + 2);""",
        claim="db_sethook 的判序是 checkstring(mask) → checktype(function) → "
              "optinteger(count)。换序之后 debug.sethook(5) 报 #1（函数）而参考报 #2"
              "（串）——**参数检查的顺序也是可观测面**（namediff 一族早就为此立过规矩）",
        probes=["dbg-plain", "dbg-stress", "name-plain"],
    ),
    dict(
        name="hook-gethook-returns-one-value",
        file="src/lib/lua.libs.impl.cpp",
        old="""  set_str(vm, &vm.s(base + 1), lua::vm::hook::mask_string(th.hookmask));
  set_int(&vm.s(base + 2), th.basehookcount);
  return 3;""",
        new="""  set_str(vm, &vm.s(base + 1), lua::vm::hook::mask_string(th.hookmask));
  return 2;  // NEGCTL: 少交回 count（参考 db_gethook 是 3 个）""",
        claim="db_gethook 交回**三个**值（函数/掩码串/原始计数）。少一个的写法在 "
              "`local f, m, c = debug.gethook()` 里表现为 c 是 nil；hg-3 还钉了 "
              "`select('#', debug.gethook()) == 3`，以及关钩子时是**一个** nil",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-funcname-ignores-hooked",
        file="src/ltm/lua.ltm.cppm",
        old="""  if (ci.hooked) {  // CIST_HOOKED：钩子里报错。位置算不出（钩子是被 VM 调的，
    static const std::string kHookName("?");  // 没有调用点那条字节码可走）
    *name = &kHookName;
    return "hook";
  }""",
        new="  // NEGCTL: 不认 CIST_HOOKED（参考 ldebug.c:661）",
        blind=["name-plain"],
        miss_why={
            "name-plain": "namediff 的形状里分不出来：行钩子落在\u201c这一行的第一条指令\u201d，"
                          "而那条指令通常不是 CALL/SETPARAMS ⇒ funcnamefromcode 本来就"
                          "推不出名字，摘掉 CIST_HOOKED 分支也照样退回 '?'。判据的家在 "
                          "dbgdiff 的 hn-errname（那里的行形状第一条指令是 pcall 的调用，"
                          "摘掉分支会报 'pcall'）。**探针不抓就别挂**（AGENTS §5）",
        },
        claim="钩子函数是 **C 函数**且它报参数错时，它的调用者帧就是那个被钩住的帧，"
              "而参考对带 CIST_HOOKED 的帧给 ?/hook。语料 hn-errname 用 "
              "`debug.sethook(math.sin, \"l\")` 打这个形状：带分支得到 bad argument #1 "
              "to '?'，摘掉分支后从被钩住那一帧的字节码推出 'pcall'。**这条补掉 AGENTS "
              "§7 挂了两批的 namediff 欠账（③ 的第一格）**；另一格 CIST_FIN 仍然不做"
              "（本侧 __gc 报错静默丢弃，无对应程序）",
        probes=["dbg-plain", "dbg-stress", "name-plain"],
    ),
    dict(
        name="hook-yield-error-gets-position",
        file="src/vm/lua.vm.cppm",
        old='    vm.error("attempt to yield across a C-call boundary", /*skip=*/0);',
        new='    vm.error("attempt to yield across a C-call boundary", /*skip=*/1);',
        claim="luaG_runerror 只在 isLua(L->ci) 时加位置前缀，而报这句时 ci 是 "
              "coroutine.yield 自己的 **C 帧** ⇒ 参考打的是光的一句（实测）。skip=1 取"
              "调用点，调用点是 Lua 帧时就多出一段 vm:NNN:。**同一条判据此前已经修过"
              "一次**（outside a coroutine 那支），这次是它的姊妹分支漏改——两条消息不"
              "一样，但加前缀的规则一样",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-uses-top-always-raise",
        file="src/vm/lua.vm.cppm",
        old="  if (!uses_top(ci.code[k])) vm.top() = ci.top;",
        new="  vm.top() = ci.top;  // NEGCTL: 无条件抬 top（参考 ldebug.c:957 分两支）",
        claim="uses_top（luaP_isIT）认的是【用 top 当参数个数】的指令：CALL/TAILCALL/"
              "RETURN 的 B==0 档与 SETLIST 的 vB==0 档，外加 VARARGPREP。对它们**不能**"
              "抬 top——top 就是实参个数，抬到帧顶等于凭空多出一串实参。语料 hk-vararg"
              "（h4(1,2,3) 的 select('#', ...)）与 tf-vararg 直接读得到多出来的参数",
        probes=["dbg-plain", "dbg-stress"],
    ),
    dict(
        name="hook-call-no-frame-top-protect",
        file="src/vm/lua.vm.cppm",
        old="  if (!ci.is_c && th.top < ci.top) th.top = ci.top;  // protect entire activation register",
        new="  // NEGCTL: 发钩子前不抬 top（参考 ldo.c:455 同一句）",
        claim="钩子在**任意指令边界**进来，那时 top 只覆盖到参数区，活动寄存器全在 top "
              "之上；而发钩子必然分配（intern 事件名）⇒ 标记路径扫不到那些槽。**预期是"
              "【值全对、只有 asan/内存帽看得见】**（AGENTS §4.2 的老账）。实现照抄参考，"
              "不因判据缺席而删",
        blind=["dbg-plain", "dbg-stress"],
        miss_why={
            "dbg-plain": "常规档 GC 按 debt 推进，钩子事件名是短串（intern 命中即不分配），"
                         "压不出【刚扫过、对象只活在未扫槽里】的时机",
            "dbg-stress": "--gc-stress 的循环头本来就把 top 抬到 ci.top（AGENTS §4.1），"
                          "抬不抬看不出区别",
        },
        uncatchable="需要【钩子事件正好落在标记期、且白对象只活在 top 之上的槽里】，而 "
                    "--gc-stress 自己就抬 top（掩盖）、常规档压不到那个时机。与 "
                    "table-scratch-inv 同族：要压它得给钩子语料配一条内存帽探针，排进"
                    "债-5（cap 档扩语料）而不是留在这里空挂",
    ),
    # ============ M6 波 2a：debug 的内省面（ldblib.c + ldebug.c）============
    # ============ M6 波 1-B：require / package（loadlib.c 逐字照抄）============
    # 这一族的特色：**消息文本本身就是判据**（not found 的整段路径清单），所以
    # "前缀簿记""切分规则""C 串截断"这类看起来无害的细节全都有格子盯着。
    dict(
        name="require-cache-ignores-false",
        file="src/lib/lua.libs.impl.cpp",
        old="      p != nullptr && !is_nil(p) && !is_false(p)) {  // lua_toboolean",
        new="      p != nullptr && !is_nil(p)) {  // NEGCTL: false 也算缓存命中",
        claim="参考用 lua_toboolean(L, -1) 判缓存 ⇒ loaded[x] = false 等于没加载"
              "（实测 require 会重新找一遍）。用 `~= nil` 判是把 false 当成了值",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="findloader-no-buffsub",
        file="src/lib/lua.libs.impl.cpp",
        old="      msg.erase(msg.size() - 2);  // luaL_buffsub(&msg, 2)",
        new="      // NEGCTL: 不撤最后一条前缀",
        claim="findloader 每条消息前都加了换行前缀，循环结束时要把**最后**那条撤掉"
              "（loadlib.c:632）。不撤 ⇒ 空 searchers 时消息尾部多一个空行，"
              "官方 attrib.lua 的 expected 全文比对当场翻脸",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="findloader-no-first-prefix",
        # **第一版只改初值，进程直接 abort**：msg 空了之后
        # `msg.erase(msg.size() - 2)` 下溢成巨大 pos → std::out_of_range。
        # 那也算"抓到了"（探针确实红），但把 C++ 异常当成判据是在骗自己：
        # 换一个"两处一起改"的写法才是这条机制真正的反命题。
        file="src/lib/lua.libs.impl.cpp",
        patches=[
            ("src/lib/lua.libs.impl.cpp",
             '  std::string msg = "\\n\\t";  // 参考：进循环前先加一条前缀',
             '  std::string msg;  // NEGCTL: 前缀改成只在每条消息后面加'),
            ("src/lib/lua.libs.impl.cpp",
             "      msg.erase(msg.size() - 2);  // luaL_buffsub(&msg, 2)",
             "      // NEGCTL: 配套改动（否则 erase 下溢抛异常）"),
        ],
        claim="另一头也要动：第一条前缀是**进循环前**加的。少它 ⇒ 首条消息直接贴在"
              "not found 后面（没有换行），而 buffsub 又会把唯一一条真消息的前缀撤掉"
              "——两处簿记必须配对，改一处就错一处",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="findloader-isstring-exact",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (is_string(&r1) || is_number(&r1))  // lua_isstring 含数字（见上）",
        new="    if (is_string(&r1))  // NEGCTL: 按宏名理解 isstring",
        claim="lua_isstring 是 ttisstring(o) || cvt2str(o)（lapi.c:314）⇒ searcher "
              "返回**数字**也算错误消息，会被拼进 not found 的文案。按名字理解成"
              "只认串就漏（实测返回 42 ⇒ 消息里多出一行 42）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="searchpath-trailing-empty-entry",
        # **等价变异（本批查清）**：多切出来的尾部空条目只会被 `readable("")`
        # 拒掉（fopen("") 恒 ENOENT），而**消息是对整条路径做 addgsub**，
        # 与切分循环无关 ⇒ 摘掉这条规则两侧输出一个字节都不差。
        # 我原先的 claim 写"只有消息与搜索开始不一致"是**推的**，不是测的——
        # 跑出来才发现。真正被网钉住的是消息那一半（searchpath-msg-from-entries
        # + sp-trailing-sep 那格），切分那一半不可观察 ⇒ 不假装测过。
        uncatchable="等价变异：readable(\"\") 恒假，且消息由整条路径 addgsub 得出"
                    "⇒ 尾部空条目这一侧不可观察（消息那一侧另有变异钉住）",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (j == std::string::npos) break;\n    i = j + 1;",
        new="    i = j + 1;\n    if (j == std::string::npos) break;  // NEGCTL: 多切一次",
        claim="getnextfilename 的切分：**结尾的 ; 不产生空条目**（'a;' 只有一个条目 a），"
              "中间的 ; 才产生（'a;;b' → a、空、b）。先推进再判尾 ⇒ 多试一个空条目。"
              "readable(空串) 恰好也失败，所以**搜索行为看不出差别**，只有消息与搜索"
              "开始不一致。**这句是推的，实测不成立**：消息不经过切分循环，"
              "所以两侧逐字节同 ⇒ 已改登记为 uncatchable",
        probes=[],
    ),
    dict(
        name="searchpath-msg-from-entries",
        # **第一版是等价变异**：只把 err 那一行换成逐条目拼，而它自己再切一遍循环
        # 时照样会切出结尾的空条目 ⇒ 与 addgsub 逐字节同。要造出差别，必须让它
        # **复用搜索循环收集到的条目表**（那才是"逐条目拼消息"的真实写法）。
        file="src/lib/lua.libs.impl.cpp",
        old="""  std::size_t i = 0;
  for (;;) {
    if (i >= sub.size()) break;
    const std::size_t j = sub.find(';', i);
    const std::string entry = j == std::string::npos ? sub.substr(i)
                                                     : sub.substr(i, j - i);
    if (readable(entry)) {
      filename = entry;
      return true;
    }
    if (j == std::string::npos) break;
    i = j + 1;
  }
  err = "no file '" + gsub(sub, ";", "'\\n\\tno file '") + "'";""",
        new="""  std::size_t i = 0;
  std::vector<std::string> seen;  // NEGCTL: 逐条目拼消息（复用搜索循环）
  for (;;) {
    if (i >= sub.size()) break;
    const std::size_t j = sub.find(';', i);
    const std::string entry = j == std::string::npos ? sub.substr(i)
                                                     : sub.substr(i, j - i);
    seen.push_back(entry);
    if (readable(entry)) {
      filename = entry;
      return true;
    }
    if (j == std::string::npos) break;
    i = j + 1;
  }
  err = "no file '";
  for (std::size_t k = 0; k < seen.size(); k++) {
    if (k) err += "\\n\\tno file '";
    err += seen[k];
  }
  err += "'";""",
        claim="参考的 pusherrornotfound 是对**整条替换后的路径**做 addgsub，不是逐条目"
              "拼。差别只在**结尾分号**：'a.;' 搜索时只有一个条目（getnextfilename 不"
              "产生尾部空条目），消息里却有两条（no file 'a.' 加 no file 空串）。"
              "**波 1-B 我自己先写成了逐条目拼**，V129g 的 g1 那格把它钉死",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="package-fullstring-names",
        # 两处一起改：① findfile 读的 path；② require/searcher 的模块名。
        # 只改 ① 只有 sp-nul-path 那格会响（require 的名字仍走 cstr）。
        patches=[
            ("src/lib/lua.libs.impl.cpp",
             "  if (is_string(&v)) { out = cstr(vm.string_view_of(v)); return true; }",
             "  if (is_string(&v)) {  // NEGCTL: 保留全长（含内嵌 NUL）\n"
             "    out = std::string(vm.string_view_of(v));\n    return true;  }"),
            ("src/lib/lua.libs.impl.cpp",
             "  return cstr(arg_str_at(vm, base, narg, 1));",
             "  return arg_str_at(vm, base, narg, 1);  // NEGCTL: 名字不截断"),
        ],
        claim="loadlib 通篇是 **C 串语义**（luaS_new/strchr/fopen/%s 都在第一个 NUL 停）"
              "⇒ require(a NUL b) 查的是 loaded[a]、报错文案里的名字也截断，"
              "package.path 带 NUL 时在参考里也在 NUL 处截。用 Lua 串全长是更正确的"
              "做法，也正是因此它是偏差（官方 attrib.lua:230 就写了带 NUL 的 path）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="croot-nodot-returns-msg",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (dot == std::string::npos) return 0;",
        new='  if (dot == std::string::npos) { emit_str(vm, base, "root"); return 1; }  // NEGCTL',
        claim="searcher_Croot 在名字没有点号时**返回 0 个值**（loadlib.c:587 的 is root）。"
              "返回一条消息会让每个 require 单段名都多一行假文案；返回 nil 则被 "
              "findloader 当成没找到且没消息，从 require 看不出差别——**所以判据只能"
              "从 Lua 侧直接调 searcher 数返回值**（V129d）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="require-drops-loaded-value",
        file="src/lib/lua.libs.impl.cpp",
        old="      result = *q;",
        new="      // NEGCTL: 交回 loader 的返回值（nil）而不是 loaded 里读回来的值",
        claim="参考是 `if (lua_getfield(L, 2, name) == LUA_TNIL)`——**读回来的那个值**"
              "才是结果。loader 自己写 loaded 再返回 nil 的形状，交回 nil 就错了"
              "（实测交回 setinit）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="require-nil-not-stored",
        file="src/lib/lua.libs.impl.cpp",
        old="""    if (q == nullptr || is_nil(q)) {  // loader 没留下值 ⇒ 用 true 当结果
      set_bool(&result, true);
      vm.gc_.t_set(vm.loaded, key, result);
    } else {""",
        new="""    if (q == nullptr || is_nil(q)) {  // NEGCTL: 不存 true，直接交回 nil
      set_nil(&result);
    } else {""",
        claim="参考把 true 当占位值存进 LOADED[name]（loadlib.c:677），于是加载成功但"
              "没有返回值与没加载过在第二次 require 时表现不同（前者命中缓存返回 true，"
              "后者重新加载）。不存 ⇒ 每次 require 都重跑 loader",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="searchpath-args-left-to-right",
        file="src/lib/lua.libs.impl.cpp",
        old="""  const std::string rep = opt_str_at(vm, base, narg, 4, kDirSep);
  const std::string sep = opt_str_at(vm, base, narg, 3, ".");
  const std::string path = cstr(arg_str_at(vm, base, narg, 2));
  const std::string name = cstr(arg_str_at(vm, base, narg, 1));""",
        new="""  const std::string name = cstr(arg_str_at(vm, base, narg, 1));
  const std::string path = cstr(arg_str_at(vm, base, narg, 2));
  const std::string sep = opt_str_at(vm, base, narg, 3, ".");
  const std::string rep = opt_str_at(vm, base, narg, 4, kDirSep);""",
        claim="参考把四个取值写在一次调用里，C++ **不规定**求值顺序，参考那套构建实测"
              "从右往左（package.searchpath() 报 #2 而不是 #1）。这条是抄观测而不是"
              "抄合理的标本：改成从左往右更合直觉，但就与参考不同",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="setpath-no-double-semi",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (mark == std::string::npos) {\n      val = path;",
        new="    if (true) {\n      val = path;  // NEGCTL: 不做 ;; 展开",
        claim="LUA_PATH 里的 ;; 要换成默认路径（setpath，loadlib.c:283）。环境里有没有"
              " LUA_PATH 是可观察面（两侧驱动同进程同环境 ⇒ 可对拍），语料用 package.path"
              " 的**全文**钉它",
        # **这台机器默认没设 LUA_PATH ⇒ 在常规档上是等价变异**（`;;` 分支压根走
        # 不到）。所以给它单独一档探针：base-env 在环境里注入带 ";;" 的
        # LUA_PATH/LUA_CPATH，两侧驱动同进程同环境 ⇒ 展开结果必须逐字节同。
        probes=["base-env"],
    ),
    dict(
        name="searchers-index-one-based",
        file="src/lib/lua.libs.impl.cpp",
        old="      set_int(&idx, i);  // Dialect: lua_rawgeti 的下标（参考从 1 起，本侧从 0）",
        new="      set_int(&idx, i + 1);  // NEGCTL: 照抄参考的 1 起",
        claim="**方言站点**：findloader 的 rawgeti 循环在参考从 1 起、本侧从 0 起。"
              "改回 1 起会跳过第一个 searcher（preload 整个失效），而 "
              "package.searchers = {f} 这种表构造器写出来的表在方言侧首元素就在 0",
        probes=["base-plain", "base-stress", "vm_tests"],
    ),
    dict(
        name="package-loaded-not-shared",
        file="src/lib/lua.libs.impl.cpp",
        old="""    set_gc(&v, reinterpret_cast<GCObject*>(vm.loaded));
    vm.gc_.t_set(vm.registry, k, v);
    set_const(vm, pkg, "loaded", v);  // package.loaded **就是**那张表（不是副本）""",
        new="""    obj::Table* separate = vm.gc_.new_table();  // NEGCTL: 另建一张
    vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(separate));
    set_gc(&v, reinterpret_cast<GCObject*>(separate));
    vm.gc_.t_set(vm.registry, k, v);
    set_const(vm, pkg, "loaded", v);  // NEGCTL""",
        claim="参考的 package.loaded **就是** registry 里的 LOADED 表（同一个对象），"
              "所以 package.loaded.x = v 直接喂 require 的缓存。另建一张 ⇒ 两边各走"
              "各的（实测 package.loaded.man = 42 之后 require man 该给 42）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="loadlib-returns-one-value",
        file="src/lib/lua.libs.impl.cpp",
        # **第一版是空操作**：CFn 交回几个值由 `return N` 决定，函数体里改
        # `vm.top()` 会被 poscall/moveresults 覆写 ⇒ 摘了等于没摘。
        old="""  emit_str(vm, base + 2, "open");
  return 3;
}""",
        new="""  emit_str(vm, base + 2, "open");
  return 2;  // NEGCTL: 少交回第三个值（"open"）
}""",
        claim="HOST 口子也要守形状：参考失败时返回 (fail, 消息, open) 三个值"
              "（ll_loadlib 的 return 3）。调用方按 `local f, e, mode = ...` 写，少一个"
              "值就分不清这是口子与真的加载失败。**登记口子不等于可以随便返回**",
        probes=["base-plain", "vm_tests"],
    ),
    # ============ M6 波 1-A：tonumber / warn（lbaselib.c 逐字照抄）============
    # 这一族的共同点：**"合理实现"恰恰是错的**。回绕、失败返回一个 nil、
    # 数字算不算串、检查顺序——每一条都是"我会怎么写"与参考不一样的地方。
    dict(
        name="tonumber-fail-returns-nothing",
        file="src/lib/lua.libs.impl.cpp",
        old="""  set_nil(&vm.s(base));  // luaL_pushfail
  return 1;
}""",
        new="""  return 0;  // NEGCTL: 失败就返回 0 个值
}""",
        claim="参考尾部是 `luaL_pushfail(L); return 1;` ⇒ 失败返回**一个 nil**，"
              "不是返回 0 个值。差别在 `f(tonumber(x))` 的展开与 select('#') 上"
              "（实测 select('#', tonumber(nil)) == 1）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="tonumber-base-accepts-numbers",
        file="src/lib/lua.libs.impl.cpp",
        old="    check_str(vm, arg_at(vm, base, narg, 1), 1, narg >= 1);  // 数字不当串用",
        new="    if (false) check_str(vm, arg_at(vm, base, narg, 1), 1, narg >= 1);  // NEGCTL: 数字也收",
        claim="带 base 那一档参考用的是 **checktype(STRING)**，不是 checkstring ⇒ "
              "数字**不**当串用（`tonumber(1, 2)` 报 string expected, got number）。"
              "与 warn 用的 checkstring 正好相反，两处一对比就容易记混",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="tonumber-base-check-order",
        file="src/lib/lua.libs.impl.cpp",
        old="""    const std::int64_t b = check_int_at(vm, base, narg, 2);
    check_str(vm, arg_at(vm, base, narg, 1), 1, narg >= 1);  // 数字不当串用
    if (!(2 <= b && b <= 36)) argerr(vm, 2, "base out of range");""",
        new="""    const std::int64_t b = check_int_at(vm, base, narg, 2);
    if (!(2 <= b && b <= 36)) argerr(vm, 2, "base out of range");  // NEGCTL 提前
    check_str(vm, arg_at(vm, base, narg, 1), 1, narg >= 1);""",
        claim="顺序是 checkinteger(2) → **checktype(1,STRING)** → 范围。把范围检查"
              "提到前面，`tonumber(1, 2)` 就会报 base out of range 而不是 "
              "string expected, got number（报错文案是差分面）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="tonumber-base-no-wrap",
        file="src/lib/lua.libs.impl.cpp",
        old="    v = v * base + digit;             // **刻意回绕**，与参考同",
        new="    if (v > (0xFFFFFFFFFFFFFFFFull - digit) / base) return false;\n"
            "    v = v * base + digit;  // NEGCTL: 改成溢出即失败",
        claim="参考是 `lua_Unsigned n; n = n*base + digit;` ⇒ **回绕不报错**"
              "（实测 tonumber('99999999999999999999', 10) = 7766279631452241919、"
              "tonumber('9223372036854775808', 10) = minint）。"
              "『检测到溢出就失败』是更合理的语义，也正是因此它是偏差",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="tonumber-base-no-trailing-space",
        file="src/lib/lua.libs.impl.cpp",
        old="  while (isspace_(at(i))) i++;\n  if (i != n) return false;",
        new="  if (i != n) return false;  // NEGCTL: 不吃尾部空白",
        claim="b_str2int 两端各吃一次 strspn(SPACECHARS) ⇒ `tonumber(' 10 ', 2)` = 2。"
              "顺带钉住『空格只在两端』：`' - 10 '` 依然失败（中间那个不吃）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="warn-rejects-numbers",
        file="src/lib/lua.libs.impl.cpp",
        old="  for (int i = 1; i <= narg; i++) parts.push_back(arg_str_at(vm, base, narg, i));",
        new="  for (int i = 1; i <= narg; i++) {\n"
            "    check_str(vm, arg_at(vm, base, narg, i), i, true);  // NEGCTL\n"
            "    parts.push_back(arg_str_at(vm, base, narg, i));\n  }",
        claim="warn 用的是 luaL_check**string** ⇒ 数字可以（实测 warn(1) 不报错）。"
              "**本批真犯过的错**：第一版抄成 check_str（checktype 语义），"
              "basediff 的 w-num-ok/w-mixed-ok/w-extra 三格当场翻脸",
        probes=["base-plain", "vm_tests"],
    ),
    # **不做的变异**：warn 的"先查完再合成"（半条警告）。我们的宿主 sink 默认不装
    # （参考的 refrun 也不装），发没发出去在两侧都不可观察 ⇒ 现在挂上去就是空挂。
    # 要测它得先给 vmdriver/refrun 各装一个 warnfon 等价物，记进长程计划 §7。
    # ============ M6 波 1.5：弱表（__mode）与"缺席"判据 ============
    # 这一族的来头就是本批的立项理由：机器件从 M1 就在、gc_tests 全绿，
    # 而 Lua 侧从来没生效过（**机器件被测过 ≠ 接线存在**）。
    dict(
        name="weak-mode-always-strong",
        file="src/gc/lua.gc.cppm",
        old="    if (t->metatable == nullptr || mode_name_ == nullptr) return 0;",
        new="    if (true) return 0;  // NEGCTL: 弱表判据整个短路",
        claim="弱表判据的接线本身。M1b 的 T11-T17 是直接 set_mode 喂字段测的，"
              "于是'谁写字段'没人管——本条就是把那条洞照出来的形状",
        probes=["weak-plain", "weak-stress", "vm_tests"],
    ),
    dict(
        name="weak-mode-bits-swapped",
        file="src/gc/lua.gc.cppm",
        old="      if (c == 'v') m |= 1;\n      else if (c == 'k') m |= 2;",
        new="      if (c == 'v') m |= 2;\n      else if (c == 'k') m |= 1;  // NEGCTL",
        claim="getmode 的位序是 (weakkey<<1)|weakvalue ⇒ **bit0 弱值、bit1 弱键**"
              "（lgc.c:595）。写反了 'k' 会变成 'v'，而 ephemeron 的清理路径"
              "完全不同（clear_by_keys vs clear_by_values），不是等价的",
        probes=["weak-plain", "vm_tests"],
    ),
    dict(
        name="weak-mode-nonstring-weak",
        file="src/gc/lua.gc.cppm",
        old="    if (v == nullptr || !is_string(v)) return 0;",
        new="    if (v == nullptr) return 0;\n    if (!is_string(v)) return 3;  // NEGCTL",
        claim="__mode 不是串时参考**当没有**（getmode 的 !ttisstring 那一支），"
              "不是报错也不是变弱。实测 __mode=3 的表条目照常留着",
        probes=["weak-plain", "vm_tests"],
    ),
    dict(
        name="weak-array-slot-is-nil",
        file="src/gc/lua.gc.cppm",
        old="        return is_empty(&s) ? nullptr : &s;",
        new="        return is_nil(&s) ? nullptr : &s;  // NEGCTL: 只认 nil",
        claim="数组槽的'缺席'必须是 tagisempty（nil 或 empty）。弱表清除往数组槽写"
              " VEMPTY（lgc.c:818），这里判错就'条目收掉了还读得到'。"
              "**第八批之前数组部分永远不会出现 VEMPTY，所以六处同错的判据一直没被"
              "观察到**——weakdiff 的 intkeys 那格抓的",
        probes=["weak-plain", "vm_tests"],
    ),
    dict(
        name="weak-vm-gettable-is-nil",
        file="src/vm/lua.vm.cppm",
        old="            if (!is_empty(&s)) { vm.s(ra) = s; return; }",
        new="            if (!is_nil(&s)) { vm.s(ra) = s; return; }  // NEGCTL",
        claim="同上一条的**第七处**：VM 的 GETTABLE 快路径自己抄了一遍数组槽判据。"
              "只改 gc.cppm 六处不够——这就是'同一条判据抄两份'的代价"
              "（第八批把 geti/seti 收口成 vm:: 的两个函数是同一件事）",
        probes=["weak-plain", "vm_tests"],
    ),
    dict(
        name="weak-checkinvariant-no-string",
        file="src/gc/lua.gc.cppm",
        old="      } else if (o->tt == tt::VSHRSTR || o->tt == tt::VLNGSTR) {",
        new="      } else if (false) {  // NEGCTL: 串也交给 ext_ 钩子",
        claim="不变式自检的对象类型知识必须与 really_mark 同源：串是叶对象"
              "（really_mark:1622 直接转黑），交给 ext_ 钩子的话独立使用的"
              "Collector 没装钩子 ⇒ 空指针调用直接 SEGV（本批实测，gc_tests T17 "
              "第一次让自检撞上串就炸了）",
        probes=["gc_tests", "weak-plain"],
        miss_why={"weak-plain": "vmdriver 一路都装了 ext 钩子，空指针调用只在**独立"
                                "使用的 Collector**（gc_tests）上才成立——正是这条"
                                "变异想要的形状，网不响是对的"},
    ),
    # 注：**没有**给"不许缓存 mode"做变异。要摘掉缓存只能把字段加回去再短路，
    # 那不是"摘机制"而是"换实现"；判据由 V127c 与 weakdiff 的 reread 三格钉住。
    # ============ M6 第八批：table 库（ADR-0012 站点表逐行）============
    # 这一族绝大多数是「差一格下标」，网（table-plain）是唯一能逐字节盯住它的
    # 探针；vm_tests 只钉我点名写进断言的那几格。两条都挂，是为了让「只有单测
    # 响」或「只有网响」都能被发现——第七批的教训是**只挂一种探针会漏掉整条路径**。
    dict(
        name="table-insert-bounds",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (!in_range(pos, 0, e)) argerr(vm, 2, \"position out of bounds\");",
        new="    if (!in_range(pos, 1, e)) argerr(vm, 2, \"position out of bounds\");",
        claim="insert 的 pos 合法区间是 [0, #t]（站点 #4，参考是 [1, #t+1]）。"
              "抄成 [1,e] 就是 1-based 残留：table.insert(t, 0, v) 会假报错",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-remove-default",
        file="src/lib/lua.libs.impl.cpp",
        old="  const std::int64_t last = obj_len(vm, t, scratch) - 1;\n  std::int64_t pos = opt_int_at(vm, base, narg, 2, last);",
        new="  const std::int64_t last = obj_len(vm, t, scratch);\n  std::int64_t pos = opt_int_at(vm, base, narg, 2, last);",
        claim="remove 的默认位置是 #t-1（站点 #7：参考的 #t 同时是末元素下标）。"
              "少减这一格，table.remove(t) 删的是**不存在的那一格**",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-concat-msg-index",
        file="src/lib/lua.libs.impl.cpp",
        old="               \") at index \" + std::to_string(i) + \" in table for 'concat'\",",
        new="               \"at index \" + std::to_string(i + 1) + \" in table for 'concat'\",",
        claim="concat 报错文案里的下标是**方言下标**（站点 #10，实测参考同形用例"
              "报 index 2 => 本侧必须报 1）。这是可观测面，不是内部细节",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-concat-loopvar",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (k == last) add_field(vm, t, k, scratch, out);  // 站点 #11：空区间不取",
        new="  if (i == last) add_field(vm, t, i, scratch, out);",
        claim="参考的 `if (i == last)` 判的是**循环变量**（走完区间才相等）。"
              "用原始 i 判就永远不取最后一个元素——这是本批实现时真犯过的错，"
              "tablediff 的 __len 给 3 而表里只有两格那一例抓出来的",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-unpack-defaults",
        file="src/lib/lua.libs.impl.cpp",
        old="  const std::int64_t i = opt_int_at(vm, base, narg, 2, 0);\n  const std::int64_t e = opt_int_at(vm, base, narg, 3, last);",
        new="  const std::int64_t i = opt_int_at(vm, base, narg, 2, 1);\n  const std::int64_t e = opt_int_at(vm, base, narg, 3, last);",
        claim="unpack 的 i 默认 0（站点 #12，参考默认 1）。抄成 1 就整体错一格，"
              "table.unpack(t) 少返回首元素",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-pack-n-is-count",
        file="src/lib/lua.libs.impl.cpp",
        old="  set_int(&nv, narg);\n  vm.gc_.t_set(t, nk, nv);",
        new="  set_int(&nv, narg - 1);\n  vm.gc_.t_set(t, nk, nv);",
        claim="pack 的 n 字段是**计数**，不平移（站点 #14）。元素下标要减一而 n "
              "不要，这一对最容易一起改掉",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-pack-index-shift",
        file="src/lib/lua.libs.impl.cpp",
        old="  for (std::int64_t i = narg - 1; i >= 0; i--) {\n    Value k;",
        new="  for (std::int64_t i = narg; i >= 1; i--) {\n    Value k;",
        claim="pack 的元素落在 t[0..n-1]（站点 #14 的另一半：参考是 t[1..n]）",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-move-eq-dropped",
        file="src/lib/lua.libs.impl.cpp",
        old="        (dstarg != 1 && !vm::equalobj(vm, &src, &dst, /*raw=*/false));",
        new="        (dstarg != 1);",
        claim="move 的方向判据里那次 lua_compare(LUA_OPEQ) **走 __eq**，而异表时"
              "它是唯一可观察面（实测：同表 0 次、异表恰好 1 次；方向本身在两表"
              "区间不重叠时看不出来）",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-move-dest-bound",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (!(t <= kMaxInt - n)) argerr(vm, 4, \"destination wrap around\");",
        new="    if (!(t <= kMaxInt - n + 1)) argerr(vm, 4, \"destination wrap around\");",
        claim="目的地末端上限在方言里是 maxinteger−1（参考 maxinteger）。多留一格"
              "会让 `move({}, 0, maxI-1, 1)` 通过检查后跑 maxI 次",
        probes=["move-overflow"],
    ),
    # ============ msgh 在 raise 侧（M8 波 20）============
    dict(
        name="msgh-not-at-raise",
        file="src/state/lua.state.cppm",
        old="    if (ef >= 0) {\n      // 见 kMsghSoftDepth/kMsghHardDepth：两档上限。",
        new="    if (false) {  // NEGCTL: msgh 不跑\n      // 见 kMsghSoftDepth/kMsghHardDepth：两档上限。",
        claim="msgh 在抛出那一刻跑（luaG_errormsg），traceback 才看得到展开前的栈"
              "（locals.lua:544 的 in metamethod 'close'）",
        probes=["msgh-trace"],
    ),
    dict(
        name="msgh-soft-depth-off",
        file="src/state/lua.state.cppm",
        old="      if (cur->thread.msgh_depth >= kMsghSoftDepth) {",
        new="      if (false) {  // NEGCTL: 不换 C stack overflow",
        claim="msgh 递归到软上限时错误对象换成 C stack overflow（errors.lua:639），"
              "而不是直接跳到 errerr",
        probes=["err-chain"],
    ),
    dict(
        name="msgh-hard-depth-off",
        file="src/state/lua.state.cppm",
        old="      if (cur->thread.msgh_depth >= kMsghHardDepth) errerr();",
        new="      if (false) errerr();  // NEGCTL: 没有硬上限",
        claim="msgh 永远报错要收在 error in error handling（errors.lua:591）；"
              "没有硬上限就是原生栈溢出",
        probes=["errerr"],
    ),
    dict(
        name="coroutine-close-keeps-errfunc",
        file="src/vm/lua.vm.cppm",
        # 锚点要带上一行注释：`reset_dead_thread` 里有同样的一句（波 21 加的），
        # 不带上下文就"不是恰好一次"。
        old="""  // 专测这个形状（`local x = 134` 覆盖 msgh 槽，期望 close 返回 134）。
  c->thread.errfunc = -1;""",
        new="""  // 专测这个形状（`local x = 134` 覆盖 msgh 槽，期望 close 返回 134）。
  // NEGCTL: 不清挂起 xpcall 的 msgh""",
        claim="coroutine.close 要清 errfunc（参考 resetCI）：否则 __close 的错误"
              "被挂起中的 msgh 吃掉（coroutine.lua:560）",
        probes=["close-errfunc"],
    ),
    dict(
        name="resume-results-cap",
        file="src/vm/lua.vm.cppm",
        old="""  if (resbase + static_cast<int>(out.size()) + 1 > state::kMaxStack)
    return {Kind::NoSpace, 0};  // 消息由调用方写（resume 与 wrap 的包装不同）""",
        new="""  if (false)  // NEGCTL: 没有结果侧 checkstack，值照搬
    return {Kind::NoSpace, 0};  // 消息由调用方写（resume 与 wrap 的包装不同）""",
        claim="auxresume 的 lua_checkstack(L, nres+1)（lcorolib.c:42）：调用者栈"
              "放不下协程交回的值时要拒收并报 too many results to resume；"
              "缺它则官方 coroutine.lua:835（全门）炸成顶层 stack overflow",
        probes=["resume-cap"],
    ),
    dict(
        name="pcall-catch-touches-dead-frame",
        file="src/vm/lua.vm.cppm",
        old="    if (e.reason != DeoptReason::Yield) throw;\n"
            "    // 链空 = 上面那句推理断了",
        new="    if (false) throw;  // NEGCTL: CoClose 也当成 yield 挂续延\n"
            "    // 链空 = 上面那句推理断了",
        claim="coroutine.close() 关自己抛的 CoClose 会清掉整条 CI 链（deque 连节点"
              "一起 free），pcall 的 catch 不许把它当 yield 往帧上写——那是释放后"
              "使用；参考 luaD_throwbaselevel 直接跳到 base level，不读中间帧状态",
        probes=["ci-chain"],
    ),
    dict(
        name="xpcall-catch-touches-dead-frame",
        file="src/lib/lua.libs.impl.cpp",
        old='    if (e.reason != DeoptReason::Yield) throw;\n'
            '    if (vm.cis().empty()) state::ci_chain_lost("xpcall");',
        new='    // NEGCTL: 回到旧形状 `if (!raw_unwind(e.reason)) throw;`（含 CoClose）\n'
            '    if (false) throw;\n'
            '    if (false) state::ci_chain_lost("xpcall");',
        claim="xpcall 与 pcall 是同一个坑的两个出口（它当时的条件写反了："
              "`if (!raw_unwind(...)) throw;` 而 raw_unwind 含 CoClose）；"
              "摘掉后往已 free 的 CallInfo 节点写 cont_err",
        probes=["ci-chain"],
    ),
    dict(
        name="load-no-upvalue-init",
        file="src/load/lua.load.cppm",
        old="""  for (auto& u : cl->upvals) {
    UpVal* uv = vm.new_upval();
    uv->closed = true;
    u = uv;""",
        new="""  for (auto& u : cl->upvals) {
    if (true) continue;  // NEGCTL: 不建闭态 nil 上值
    UpVal* uv = vm.new_upval();
    uv->closed = true;
    u = uv;""",
        claim="binary chunk 的每个 upvalue 要有闭态 nil UpVal（luaF_initupvals）："
              "空的会在 debug.getupvalue 里 SIGSEGV（calls.lua:427）",
        probes=["load-upvals"],
    ),
    # ============ GC 推进 / 终结器 / 死亡协程 / 错误层级（M8 波 19）============
    dict(
        name="gc-newtable-no-charge",
        file="src/vm/lua.vm.cppm",
        old="""      vm.gc_.check_gc();
      return;
    }
    case P::OP_SELF: {""",
        new="""      // NEGCTL: 新表不推进 GC
      return;
    }
    case P::OP_SELF: {""",
        claim="lvm.c:1431 的 checkGC 在 OP_NEWTABLE：少了它 `repeat local a = {} "
              "until finish` 永远等不到终结器（gc.lua/db.lua 直接挂死）",
        probes=["finalizer-step"],
    ),
    dict(
        name="cist-fin-missing",
        file="src/ltm/lua.ltm.cppm",
        old="  if (ci.fin) {  // CIST_FIN：这次调用是个终结器（ldebug.c:665）",
        new="  if (false) {  // NEGCTL: 不认终结器帧",
        claim="funcnamefromcall 要认 CIST_FIN：`__gc` 里 debug.getinfo(1) 的 "
              "namewhat/name 是 metamethod/__gc（ldebug.c:665，db.lua:920）",
        probes=["gc-name"],
    ),
    dict(
        name="dead-coroutine-no-frames",
        file="src/vm/lua.vm.cppm",
        old="      vm.install_dead_frames();",
        new="      // NEGCTL: 不保留错误栈快照",
        claim="错死的协程要保留调用栈（参考只 longjmp 不弹 CI）："
              "debug.traceback(co) 还看得到 error 与递归帧（db.lua:843-848）",
        probes=["dead-traceback"],
    ),
    dict(
        name="error-level-ignored",
        file="src/vm/lua.vm.cppm",
        old="    vm.error(std::string(vm.string_view_of(v)), static_cast<int>(level));",
        new="    vm.error(std::string(vm.string_view_of(v)), 1);  // NEGCTL: level 恒 1",
        claim="error(msg, level) 的 level 是帧层级（luaL_where），不是布尔；"
              "errors.lua:472-475 的 XX 四格钉着",
        probes=["error-level"],
    ),
    # **`err-top-not-restored` 已退役（等价变异）**：它原本摘的是
    # `luaD_pcall` 里 `top() = func + 1` 那一行。波 20 加了 `shrink_stack()`
    # （错误额外区收回去）之后，那条摘法在 asan 与常规构建下都**观测不到**
    # ——ERR_TOP 探针照样写 OK（实测，重跑一致）。所以改成摘真正的承重件：
    # 见下面的 `stack-no-shrink`。top 那行保留（它是 luaD_pcall 的语义，
    # 而且 shrink_stack 的 inuse 就是按 top 算的；少了它每线程会留 16MB 栈）。
    dict(
        name="stack-no-shrink",
        file="src/state/lua.state.cppm",
        old="      shrink_stack();  // luaD_pcall：错误处理后收回错误额外区",
        new="      // NEGCTL: 不收回错误额外区",
        claim="错误处理完要把 ERRORSTACKSIZE 那片额外区收回去"
              "（luaD_pcall → luaD_shrinkstack）；不收的话栈尺寸一直 "
              "> MAXSTACK，下一次 xpcall 的 msgh 直接撞 errerr"
              "（ERR_TOP 探针：pcall(深递归) 之后 xpcall 必须能跑通）",
        probes=["err-top"],
    ),
    dict(
        name="precall-stack-check-ignores-args",
        file="src/vm/lua.vm.cppm",
        old="      vm.ensure(func + narg + fsize + 2);",
        new="      vm.ensure(func + 1 + fsize + 1);  // NEGCTL: 少算实参",
        claim="每次调用要在 **top 之上**再留 fsize 个槽（参考 checkstackp(fsize) "
              "的 `stack_last - top <= fsize`）。少算实参 ⇒ 溢出层级差一格 "
              "（cstack.lua 的 final count 250044 → 250045）",
        probes=["cstack-count"],
    ),
    dict(
        name="xpcall-called-at-result-slot",
        file="src/lib/lua.libs.impl.cpp",
        old="  const int func = base + 3;\n  vm.ensure(base + 4 + nargs);",
        new="  const int func = base + 2;  // NEGCTL: 不预留 true 占位槽\n"
            "  vm.ensure(base + 4 + nargs);",
        claim="xpcall 的布局是参考 luaB_xpcall 的 rotate 结果：base+2 是"
              "\"第一个结果\"的 true 占位，被保护函数从 base+3 起。少这一格 ⇒ "
              "被保护递归整体下移一格，溢出层级差一格（final count 250045）",
        probes=["cstack-count"],
    ),
    dict(
        name="close-upval-stays-gray",
        file="src/gc/lua.gc.cppm",
        old="""    if (iswhite(uv)) return;  // 白/死上值不碰（参考同判据）
    nw2black(uv);             // 闭态上值涂黑
    if (v.is_collectable())
      barrier_gc(uv, gc_value(&v));  // 白值重标（luaC_barrier）""",
        new="""    if (iswhite(uv)) return;  // NEGCTL: 不涂黑、不上屏障
    (void)uv; (void)v;""",
        claim="关闭开态上值时要把灰涂黑并给值上屏障（luaF_closeupval 的 "
              "`nw2black` + `luaC_barrier`）：灰的闭态上值下一轮 markold 会被 "
              "跳过，它的值被当垃圾收掉（gengc.lua:83-105 的 UAF）",
        probes=["close-upval"],
    ),
    # **`source_only`**：这一条的插桩形态 `MUT(id) ? (*tm) : …` 编译得过、
    # 但**行为不变**——实测 `LUACPP_MUT=close-metamethod-deref-null`（以及数字
    # id 0xb/11）跑探针仍然 rc=0，而源码变异版稳定 SIGSEGV（139）。断点验证：
    # 函数入口 g_active == 11，可 `*tm` 那条路径根本没执行（编译器的
    # 未定义行为推理把不可达的 else 消掉了）。**插桩通道表达不了它**，就明确
    # 交给源码通道——不然它会以"插桩档已覆盖"的名义两边都不跑（正是 §5 的
    # 零工作量假绿）。生成器对 `source_only` 的变异不插桩、也不发 id。
    dict(
        name="close-metamethod-deref-null",
        source_only=True,
        file="src/ltm/lua.ltm.cppm",
        old="  const Value tmv = tm != nullptr ? *tm : Value{};",
        new="  const Value tmv = *tm;  // NEGCTL: 元方法被删掉就解引用空指针",
        claim="__close 可以在注册之后被删掉（locals.lua:557-562）：参考把 nil "
              "原样当函数调，报 \"metamethod 'close'\"；解引用空指针是 SIGSEGV",
        probes=["tbc-nil-tm"],
    ),
    dict(
        name="close-metamethod-calls-object",
        file="src/ltm/lua.ltm.cppm",
        old="  const Value tmv = tm != nullptr ? *tm : Value{};",
        new="  const Value tmv = tm != nullptr ? *tm : vm.s(obj_slot);",
        claim="__close 缺失时要把 **nil** 当函数调（参考 callclosemethod 原样"
              "压栈）：换成对象本身就会报 \"attempt to call a table value\"，"
              "判据是消息里的 \"nil value\" 与 \"metamethod 'close'\" 同时成立",
        probes=["tbc-nil-tm"],
    ),
    dict(
        name="wrap-errored-no-closethread",
        file="src/vm/lua.vm.cppm",
        old="    const Value e = reset_dead_thread(vm, c);",
        new="    const Value e = vm.s(base);  // NEGCTL: 不跑 lua_closethread",
        claim="coroutine.wrap 的协程错死时要先关它的 tbc 变量"
              "（lcorolib.c:135 的 lua_closethread）；coroutine.resume 不关。"
              "不关则 __close 永远不跑（locals.lua:1031-1051）",
        probes=["wrap-close"],
    ),
    dict(
        name="xpcall-no-continuation",
        file="src/lib/lua.libs.impl.cpp",
        old="    vm.arm_cont(*self, &c_xpcall_cont);",
        new="    // NEGCTL: 不挂 xpcall 续延",
        claim="xpcall 保护调用里 yield 要挂 finishpcall 续延；不挂则 resume 回来 "
              "run_c 把 c_xpcall 从头再跑（coroutine.lua:357）",
        probes=["xpcall-yield"],
    ),
    dict(
        name="coroutine-close-no-loop",
        file="src/vm/lua.vm.cppm",
        # 末尾那行注释是 c_close 独有的（reset_dead_thread 里同一段代码后面
        # 是 `vm.cis().clear();`），用它把锚点钉成唯一。
        old="""      failed = true;
      errval = vm.s(static_cast<int>(r.err_value.raw()));
    }
  }
  // 协程已死：栈、上值、tbc、续延全部作废""",
        new="""      failed = true;
      errval = vm.s(static_cast<int>(r.err_value.raw()));
      break;  // NEGCTL: 关一层就收工
    }
  }
  // 协程已死：栈、上值、tbc、续延全部作废""",
        claim="__close 自己报错时要用新错误继续关剩下的（luaD_closeprotected 的 "
              "for(;;)）；只关一层会让另一个 __close 永远不跑",
        probes=["close-all"],
    ),
    dict(
        name="coroutine-errored-sticky",
        file="src/vm/lua.vm.cppm",
        old="""  c->errored = false;
  c->err = Value{};
  vm.ensure(base + 2);""",
        new="""  // NEGCTL: 错死状态不清（第二次 close 仍返回原错误）
  vm.ensure(base + 2);""",
        claim="一次 close 消费掉\"错死\"状态（luaE_resetthread → resetCI 写回 "
              "LUA_OK）；第二次起 close 返回 true（coroutine.lua:196）",
        probes=["close-twice"],
    ),
    dict(
        name="self-close-is-error",
        file="src/vm/lua.vm.cppm",
        # 同上：`if` 行在 c_close 里没有行尾注释，reset_dead_thread 里有
        # `// __close 里 close 了自己` ⇒ 带上它才唯一。
        old="""      if (r.reason == DeoptReason::CoClose) {
        failed = c->errored;
        errval = c->err;
        break;""",
        new="""      if (r.reason == DeoptReason::CoClose) {
        failed = true;  // NEGCTL: 把 CoClose 当新错误
        errval = c->err;
        break;""",
        claim="__close 里 coroutine.close(co) 关自己不是新错误（luaD_throwbaselevel）："
              "外层按内层落定的状态收尾",
        probes=["close-self"],
    ),
    dict(
        name="gc-count-debt-zero",
        file="src/gc/lua.gc.cppm",
        old="""  void restart() {
    set_debt(0);
    stopped_ = false;
    refresh_urgent_();
  }""",
        new="""  void restart() {
    debt_ = 0;  // NEGCTL: 直接清零（破坏 totalbytes-debt 不变式）
    stopped_ = false;
    refresh_urgent_();
  }""",
        claim="LUA_GCRESTART 必须走 luaE_setdebt：直接 debt_=0 会把 "
              "collectgarbage(\"count\") 改写成初值（gc.lua 的 steps 段 600KB→17GB）",
        probes=["gc-count"],
    ),
    # ============ 元方法里的 yield（M8 波 18）============
    dict(
        name="call-not-noyield",
        file="src/state/lua.state.cppm",
        old="    NoYieldGuard nog{*this};\n    return call_fn(*this, func, narg, nresults);",
        new="    return call_fn(*this, func, narg, nresults);  // NEGCTL: 不进不可让出区",
        claim="`lua_call` 是不可让出的 C 边界（5.5 的 luaD_call 传 nyci）："
              "table.sort 的比较器 / gsub 的替换函数 yield 必须报 \"yield across\"",
        probes=["tm-yield"],
    ),
    dict(
        name="tm-call-always-yieldable",
        file="src/ltm/lua.ltm.cppm",
        old="  return !ci.is_c && !ci.hooked;",
        new="  return true;  // NEGCTL: 不管触发者是谁都让出",
        claim="元方法只在 **Lua 代码**触发时可让出（ltm.c 的 isLuacode）；"
              "C 函数触发的（table.insert 的 __newindex）必须不可让出",
        probes=["tm-yield"],
    ),
    dict(
        name="finishop-missing-mmbin-store",
        file="src/vm/lua.vm.cppm",
        old="""      const int res = ci.base + proto::get_a(ci.code[k - 1]);
      vm.s(res) = vm.s(vm.top() - 1);
      vm.top() -= 1;
      return;""",
        new="""      const int res = ci.base + proto::get_a(ci.code[k - 1]);
      (void)res;  // NEGCTL: 元方法结果不落寄存器
      return;""",
        claim="yield 打断的算术指令要在 resume 后把元方法结果搬进结果寄存器"
              "（参考 luaV_finishOp 的 OP_MMBIN 分支）",
        probes=["tm-yield"],
    ),
    dict(
        name="finishop-missing-condjump",
        file="src/vm/lua.vm.cppm",
        old="      if (res != static_cast<bool>(proto::get_k(inst))) ci.pc++;",
        new="      (void)res;  // NEGCTL: 比较结果不决定跳转",
        claim="yield 打断的比较指令要在 resume 后按结果跳过/不跳过 JMP"
              "（参考 luaV_finishOp 的 LT/LE/EQ 分支）",
        probes=["tm-yield"],
    ),
    dict(
        name="finishop-missing-concat-store",
        file="src/vm/lua.vm.cppm",
        old="      vm.s(res - 2) = vm.s(res);  // 元方法结果摆到左操作数位",
        new="      // NEGCTL: 元方法结果不搬到左操作数位",
        claim="yield 打断的拼接要把元方法结果摆回左操作数位再继续拼"
              "（参考 luaV_finishOp 的 OP_CONCAT 分支）",
        probes=["tm-yield"],
    ),
    dict(
        name="yield-pc-not-recorded",
        file="src/vm/lua.vm.cppm",
        old="      if (r.reason == DeoptReason::Yield) ci.yield_pc = static_cast<int>(k);",
        new="      // NEGCTL: 不记被打断的指令下标",
        claim="yield 时要把被打断的指令下标记在 CI 上（参考 savedpc-1），"
              "否则 resume 后没法补 finish_op",
        probes=["tm-yield"],
    ),
    # ============ 可 yield 的 C 函数（M8 波 17）============
    dict(
        name="pairs-no-continuation",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (call_metafield(vm, t, \"__pairs\", 4, r, &c_pairs_cont)) {",
        new="  if (call_metafield(vm, t, \"__pairs\", 4, r)) {  // NEGCTL: 不挂续延",
        claim="`__pairs` 里 yield 后必须**续跑** pairs（参考 lua_callk+pairscont）；"
              "不挂续延 ⇒ resume 回到本 C 帧时 ci.cf 从头再跑，__pairs 被二次调用",
        probes=["pairs-yield"],
    ),
    # ============ chunk 内的长串字号（M8 波 16）============
    dict(
        name="loadproto-no-longstr-pool",
        file="src/load/lua.load.cppm",
        old="        if (c.s.size() > kMaxShortLen && strpool != nullptr) {",
        new="        if (false) {  // NEGCTL: 不查 chunk 串池",
        claim="加载期长串常量必须在一个 chunk 内归一（参考 llex.c:135 的 ls->h）；"
              "不归一 ⇒ 同一字面量写在两个函数里是两个对象（literals.lua:228）",
        probes=["longstr-dedup"],
    ),
    # ============ 错误展开关了哪些东西（M8 波 15）============
    dict(
        name="pcall-unwind-keeps-upvals-open",
        file="src/state/lua.state.cppm",
        old="      close_upvals(func);\n      int eslot",
        new="      // NEGCTL: 不关错误展开范围内的上值\n      int eslot",
        claim="错误展开要关上值（参考 luaF_close 先 upval 后 tbc）；不关的话闭包"
              "读到被复用的栈槽（closure.lua:147）",
        probes=["upval-unwind"],
    ),
    # ============ 报错文案的身份来源 / 解析期属性（M8 波 14）============
    dict(
        name="parse-global-close-accepted",
        file="src/parse/lua.parse.cppm",
        old="      LUA_TRY(kind, getglobalattr(defattr));",
        new="      LUA_TRY(attr_, getvarattribute(defattr));  // NEGCTL\n"
            "      const std::uint8_t kind =\n"
            "          attr_ == Attr::Const ? code::kGdkConst : code::kGdkReg;",
        claim="globalnames 必须走 getglobalattr（带 to-be-closed 检查）；"
              "退回 getvarattribute 会接受 `global X<close>`（goto.lua:302）",
        probes=["global-close"],
    ),
    dict(
        name="env-name-from-constant",
        file="src/ltm/lua.ltm.cppm",
        old="""    if (what == nullptr ||
        (std::strcmp(what, "local") != 0 && std::strcmp(what, "upvalue") != 0))
      name = nullptr;""",
        new="""    if (what == nullptr) name = nullptr;  // NEGCTL: 常量也算 _ENV""",
        claim="isEnv 只认 local/upvalue：`('_ENV').x` 里的 '_ENV' 是字符串常量，"
              "参考报 field 'x'（errors.lua:169）",
        probes=["err-names"],
    ),
    dict(
        name="varinfo-settabup-copy",
        file="src/vm/lua.vm.cppm",
        old="      Value& upv = upval_ref(a);",
        new="      Value upv = upval_value(a);  // NEGCTL: 传副本",
        claim="varinfo 按**地址**认上值；SETTABUP 传副本会丢掉 \"(upvalue 'a')\""
              "（errors.lua:169 的 a.x = 1）",
        probes=["err-names"],
    ),
    dict(
        name="error-prefix-no-null-source",
        file="src/state/lua.state.cppm",
        old='    if (!target.p->src->source) return "?:?: ";',
        new='    if (!target.p->src->source) return {};  // NEGCTL: 剥了调试信息就不加前缀',
        claim="参考 luaG_addinfo 在 src == NULL 时打 \"?:?: \"，不是干脆不加"
              "（errors.lua:309 只对 stripped dump 有这一格）",
        probes=["err-names"],
    ),
    dict(
        name="checknum-typename-without-name",
        file="src/lib/lua.libs.impl.cpp",
        old='  argerr(vm, k, "number expected, got " + got_text(vm, *v, true));',
        new='  argerr(vm, k, "number expected, got " +  // NEGCTL\n'
            '         std::string(VM::typename_of(v->tt)));',
        claim="luaL_checknumber 走 luaL_typeerror → luaT_objtypename（__name 优先），"
              "不是 luaO_typename（errors.lua:272 的 FILE*）",
        probes=["err-names"],
    ),
    dict(
        name="io-tolstream-ignores-narg",
        file="src/lib/lua.libs.impl.cpp",
        old="  return check_stream(vm, arg_at(vm, base, narg, 1), 1, narg >= 1);",
        new="  return check_stream(vm, arg_at(vm, base, 1, 1), 1, true);  // NEGCTL",
        claim="缺实参必须按 LUA_TNONE 报 \"no value\"；读 base 槽会拿到残留值"
              "（`getmetatable(io.stdin).__gc()`）",
        probes=["io-absent"],
    ),
    # ============ 调用帧的 nresults 与帧顶（M8 波 13）============
    dict(
        name="tailcall-nresults-multret",
        file="src/vm/lua.vm.cppm",
        old="""          ci.pc = 0;
          // **不许改 nresults**：尾调用复用本帧""",
        new="""          ci.pc = 0;
          ci.nresults = kMultRet;  // NEGCTL: 改回"全收"
          // **不许改 nresults**：尾调用复用本帧""",
        claim="尾调用复用调用者的帧，nresults 必须保持调用方的期望值"
              "（参考 luaD_pretailcall 的 Lua 分支不碰它）。改成 kMultRet ⇒ "
              "少返回值不补 nil（vararg.lua:101 / locals.lua:389）",
        probes=["tail-return-fill"],
    ),
    dict(
        name="raise-top-lowers-to-frame-top",
        file="src/ltm/lua.ltm.cppm",
        old="""  if (!vm.cis().empty() && !vm.cis().back().is_c &&
      vm.top() < vm.cis().back().top)
    vm.top() = vm.cis().back().top;""",
        new="""  if (!vm.cis().empty() && !vm.cis().back().is_c)  // NEGCTL: 无条件压回
    vm.top() = vm.cis().back().top;""",
        claim="raise_top 只能升不能降：多返回值的结果窗口可以暂时越过 ci.top，"
              "压回去会让 __close 的调用帧盖掉结果（locals.lua:389 的现场）",
        probes=["close-return-results"],
    ),
    # ============ 元方法调用的结果槽 / 拼接的计数（M8 波 12）============
    dict(
        name="tm-order-result-before-raise",
        file="src/ltm/lua.ltm.cppm",
        old="""  raise_top(vm);
  const int res = vm.top();  // call_tmres 里 func == res，ensure(func+3) 覆盖""",
        new="""  const int res = vm.top();  // NEGCTL: 取在抬顶之前""",
        claim="比较元方法的结果槽必须取在 raise_top **之后**：取早了会写回调用者"
              "的活槽（events.lua:187 的 print 变成布尔，2026-11-01 实测）",
        probes=["tm-slot"],
    ),
    dict(
        name="tm-eq-result-before-raise",
        file="src/vm/lua.vm.cppm",
        old="""      M::raise_top(vm);
      const int res = vm.top();""",
        new="""      const int res = vm.top();  // NEGCTL: 取在抬顶之前""",
        claim="__eq 的结果槽同理（events.lua:244 的 assert 变成布尔）",
        probes=["tm-slot"],
    ),
    dict(
        name="tm-nil-is-false",
        patches=[
            ("src/ltm/lua.ltm.cppm",
             "    const bool r = !is_false(&vm.s(res));",
             "    const bool r = vm.s(res).tt != tt::VFALSE;  // NEGCTL"),
            ("src/vm/lua.vm.cppm",
             "      const bool r = !is_false(&vm.s(res));",
             "      const bool r = tag != tt::VFALSE;  // NEGCTL"),
        ],
        claim="l_isfalse 包含 nil：__eq/__lt 返回 nil 是假，不是真"
              "（events.lua:252 的 `... or nil` 现场）",
        probes=["tm-slot"],
    ),
    dict(
        name="concat-tm-double-count",
        file="src/vm/lua.vm.cppm",
        old="""      M::tryconcat_tm(vm);  // 结果写 p1=top-2；栈可能搬移（索引免疫）""",
        new="""      M::tryconcat_tm(vm);  // NEGCTL
      total -= 1;
      vm.top() -= 1;""",
        claim="元方法分支不能再自己减一次：末尾已有 `total -= n-1; top -= n-1`"
              "（参考 lvm.c:728 只在末尾减），多减会让长链提前收工",
        probes=["concat-chain"],
    ),
    dict(
        name="table-sort-gate-ge1",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (n > 1) {  // 站点 #19：这道门在**类型检查之前**（实测 F1/F2：",
        new="  if (n >= 1) {  // 站点 #19：这道门在**类型检查之前**（实测 F1/F2：",
        claim="sort 的 n>1 门在第二参类型检查之前 => table.sort({1}, 3) 与 "
              "table.sort({}, 3) 都**不报错**（实测 F1/F2/F3）",
        probes=["table-plain", "vm_tests"],
    ),
    # ---- 契约清单（M7 追加项 ①②：注册表 dump + 离线调用点校验）----
    # 这一族的判据面是 `tools/fficontract.py`（`kind = "tool"` 探针）。**为什么
    # 不用 Lua 语料**：这条机制的产物不是运行期行为，而是"跑之前能不能发现
    # 契约破了"——它没有可观察的 Lua 输出可看。三条变异对应清单的三种失效
    # 方式：空（不记）、撒谎（arity/params 不一致）、不可区分（丢掉借用标记）。
    # 前两条打 `fficontract`（真实清单 + 真实样例脚本），第三条打
    # `fficontract --negctl` 的 N9 格（借用与按值必须分得开）。
    dict(
        name="contract-not-recorded",
        file="src/ffi/lua.ffi.cppm",
        old="    vm.record_contract(std::move(c));",
        new="    // NEGCTL: 不往清单里记（c 仍被上面的 lambda 使用，不会变未引用）",
        claim="注册表必须能被机器读。ADR-0008 说\"注册表是契约的唯一真相源\"，"
              "而\"真相源\"只有在能被机器读的时候才成立。不记 ⇒ 清单为空 ⇒ "
              "fficontract 一路走到\"✓ 没有静态可判的错\"，那是最危险的绿",
        probes=["fficontract"],
    ),
    dict(
        name="contract-params-not-recorded",
        file="src/ffi/lua.ffi.cppm",
        old="      c.params.push_back(detail::Label<std::decay_t<T>>::of(vm));",
        new="      if (false) c.params.push_back(  // NEGCTL: 参数不记\n            detail::Label<std::decay_t<T>>::of(vm));",
        claim="参数表是清单的主体（arity 与逐位类型标签都从它来）。不记参数时"
              "清单**自洽检查照样过**——arity 与 params 一起变成 0，两边互相"
              "印证。只有拿真实脚本对调用点才会红，所以探针必须扫真语料",
        probes=["fficontract"],
    ),
    dict(
        name="contract-label-drops-borrow-mark",
        file="src/ffi/lua.ffi.cppm",
        old="""               static_cast<std::uint32_t>(registered_id<Borrowed<T>>(vm)))) + "&";""",
        new="""               static_cast<std::uint32_t>(registered_id<Borrowed<T>>(vm))));""",
        claim="借用与按值聚合体在清单里必须分得开（`Transform&` vs `Vec3`）："
              "两者的脚本用法完全不同（借用不能当表键、活不过本次宿主调用），"
              "而清单的消费者看不见 C++ 类型。少了那个 `&`，两者在清单里同名，"
              "校验器就再也问不出\"这个返回值能不能存进表里活过本帧\"",
        probes=["fficontract-negctl"],
    ),
    # ---- 每帧指令预算（ADR-0008 档位节第三件硬隔离，M7 追加项 ③）----
    # 判据面是 `ffi_host` 的 budget 那一族格（宿主侧，因为预算是宿主给的，
    # 脚本没有 API 能碰它）。九条变异对应九个**各自独立**的机制点：投递点有
    # 三处（pcall / resume / xpcall 续延），漏任意一处只有对应那一格会响——
    # 这是刻意设计成"各自漏各自"的，否则一处补上就把另外两处盖住了。
    dict(
        name="budget-trap-not-armed",
        file="src/vm/lua.vm.cppm",
        old="  ci.trap = th.hookmask != 0 || vm.budget_armed;",
        new="  ci.trap = th.hookmask != 0;  // NEGCTL: 预算不进 trap 闸门",
        claim="预算复用钩子的逐指令闸门进场。摘掉 ⇒ 新开的 Lua 帧根本不计数 ⇒"
              "① 那格的量级判据先红（消耗量塌到 0），fail-fast 直接退出，"
              "**不用**走到 ② 的死循环去撞超时。同族另一条 "
              "budget-cleanup-uncounted 才是真挂死：它前面每一格都过，只有 ⑥"
              "能抓，而 ⑥ 的表现就是跑不完",
        probes=["ffi-host"],
    ),
    dict(
        name="budget-count-stops-after-first-insn",
        file="src/vm/lua.vm.cppm",
        old="  if (!vm.budget_armed && (mask & (kMaskLine | kMaskCount)) == 0) {",
        new="  if ((mask & (kMaskLine | kMaskCount)) == 0) {  // NEGCTL",
        claim="参考的优化（只剩 call/ret 钩子就把 trap 关掉）会把预算一起关掉 ⇒ 每帧"
              "只数到一条指令。判据是 ① 的**消耗量量级**（实测 206 塌到 1），"
              "fail-fast 之后 12.4s 退出 1。方向与 budget-trap-not-armed 相反"
              "（那个完全不计数、消耗量是 0，这个每帧计 1 条），而量级判据是"
              "**唯一能便宜分开两者的东西**——只判'有没有超限'时两者都表现为挂死",
        probes=["ffi-host"],
    ),
    dict(
        name="budget-pcall-catchable",
        file="src/vm/lua.vm.cppm",
        old="    retrip_if_budget(vm, eslot);",
        new="    // NEGCTL: pcall 可以把预算错误交回脚本",
        claim="一条能被接住的资源上限等于没有上限：pcall 吞掉之后脚本继续跑，"
              "而清理预算重新充满 ⇒ 它可以反复这样活着",
        probes=["ffi-host"],
    ),
    dict(
        name="budget-resume-catchable",
        file="src/vm/lua.vm.cppm",
        old="  if (kind == Kind::Errored) retrip_if_budget(vm, base + 1);",
        new="  // NEGCTL: resume 可以把预算错误交回脚本",
        claim="协程是这条逃逸最自然的入口（coroutine.resume(loop_co)）。与 pcall"
              "是两个不同的投递点：摘掉这一条，pcall 那格照样绿",
        probes=["ffi-host"],
    ),
    dict(
        name="budget-xpcall-cont-catchable",
        file="src/lib/lua.libs.impl.cpp",
        old="    lua::vm::retrip_if_budget(vm, base);",
        new="    // NEGCTL: xpcall 的续延可以把预算错误交回脚本",
        claim="被 yield 打断过的 xpcall 由 CI 上的续延收尾，是**第三条**投递路。"
              "inline 路与续延路是两段代码，只补一段时另一段照样漏",
        probes=["ffi-host"],
    ),
    dict(
        name="budget-cleanup-uncounted",
        file="src/state/lua.state.cppm",
        old="      budget = budget_start;  // 清理的那一份",
        new="      budget_armed = false;  // NEGCTL: 展开期停止计数",
        claim="看起来更安全的写法（清理期间别再撞上限），实际是把 __close 变成"
              "免费指令：`__close = function () while true do end end` 就挂在"
              "清理里，要防的挂死换了个地方发生。摘掉之后判据是**挂死**",
        probes=["ffi-host"],
    ),
    dict(
        name="budget-trip-leaks-across-frames",
        file="src/state/lua.state.cppm",
        old="    budget_tripped = false;\n    if (!budget_armed) return;",
        new="    if (!budget_armed) return;  // NEGCTL: 不清耗尽标志",
        claim="set_budget 是'按帧 replenish'的唯一出口。耗尽状态漏到下一帧 ⇒"
              "第一格投递点就把一次正常执行判成超限（宿主每帧都进脚本，这是"
              "最贵的一种误报）",
        probes=["ffi-host"],
    ),
    dict(
        name="budget-msgh-runs",
        file="src/state/lua.state.cppm",
        old="""    push(v);
    throw Raise{SlotIndex{cur->thread.top - 1}, DeoptReason::Budget};
  }
  /// 把一个**已存在**的值以 Budget 原因抛出""",
        new="""    push(v);
    raise_value(s(cur->thread.top - 1));  // NEGCTL: 跑 msgh
  }
  /// 把一个**已存在**的值以 Budget 原因抛出""",
        claim="msgh 是脚本给的（xpcall 的第二实参）。资源上限的实现里，报错路径"
              "本身不许执行脚本代码——否则 `xpcall(f, 死循环 msgh)` 就在配额之外"
              "多拿一段可无限的指令。与 OOM 不跑 msgh 同族，但这里的理由是逃逸",
        probes=["ffi-host"],
    ),
    dict(
        name="budget-host-top-not-restored",
        file="src/embed/lua.embed.cppm",
        old="  auto restore = [&] { vm_.top() = entry_top; };",
        new="  auto restore = [&] { /* NEGCTL: 失败路径不收回栈顶 */ };",
        claim="try_call 把错误对象留在函数槽上（top = func+1）交给调用方，宿主读走"
              "message 之后没人管那格 ⇒ 错误串一直被当根，而 idle() 从此失真"
              "（错误之后与成功之后不同形）。**这条不是预算引入的**，是预算的"
              "对照格 ⓪ 把它挖出来的",
        probes=["ffi-host"],
    ),
    # ---- 逐库可裁剪的装配（ADR-0008 档位节第 2 条）----
    # 判据有两半，**各自独立**：允许的必须能用（`libs-external-overpruned` 打
    # 这一半）、禁止的必须不在（`libs-mask-ignored` 打那一半）。只验一半的实现
    # 各自都能骗过另一半的断言。
    dict(
        name="libs-mask-ignored",
        file="src/lib/lua.libs.impl.cpp",
        old="void open(VM& vm, Lib which) {",
        new="void open(VM& vm, Lib which) {\n  which = Lib::All;  // NEGCTL: 忽略掩码，全开",
        claim="档位差异必须真的落在'开了哪些库'上。忽略掩码 ⇒ 外部档拿到 io/os/"
              "debug/package ⇒ 四处逃逸口全在，白名单形同虚设。这条变异的表现是"
              "**外部档那格红**，而引擎档全绿（所以两档必须各有一个判据）",
        probes=["ffi-host-external"],
    ),
    dict(
        name="libs-external-overpruned",
        file="src/lib/lua.libs.cppm",
        old="  External = Base | Table | String | Math | Utf8,",
        new="  External = Base | Table | String | Utf8,  // NEGCTL: 少给一个库",
        claim="另一半：白名单里少一个库时，**'允许的能用'那半必须响**。只验"
              "'禁止的不在'的实现，把白名单削成空集也能全绿——那是一个什么都"
              "跑不了的外部档，与一个安全的外部档在输出上完全同形",
        probes=["ffi-host-external"],
    ),
    # ---- 堆上限（ADR-0008 档位节第四件硬隔离）----
    # 三条变异各打一个**不同的**半边，缺一条就有一类实现能混过去：
    # 忽略帽（③ 红）、跳过紧急回收（⑥ 红）、加载期 OOM 逃到宿主（⑦ 崩）。
    dict(
        name="memlimit-ignored",
        file="src/gc/lua.gc.cppm",
        old="        if (after > static_cast<std::int64_t>(limit_)) return nullptr;",
        new="        // NEGCTL: 不比上限，帽形同虚设",
        claim="帽必须真的拦住增长。摘掉之后 ③ 那格（有界 8MB 分配）会成功 ⇒ "
              "外部脚本能吃到宿主的全部内存，'内存上限'只剩一个字段",
        probes=["ffi-host"],
    ),
    dict(
        name="memlimit-no-emergency-retry",
        file="src/gc/lua.gc.cppm",
        old="        np = try_alloc();\n        if (np != nullptr) ++retry_count_;",
        new="        np = nullptr;  // NEGCTL: 不重试，直接当失败\n        if (np != nullptr) ++retry_count_;",
        claim="超限必须走'紧急 GC → 重试'那条路，而不是一超就报错：后者会把一次"
              "**本可以成功**的分配判死，于是帽紧的脚本失败率远高于它的实际用量。"
              "判据是 ⑥（最小可跑帽处必须观察到 retry），它正是 memcap.py 的口径",
        probes=["ffi-host"],
    ),
    dict(
        name="memlimit-load-oom-escapes",
        file="src/embed/lua.embed.cppm",
        old="    if (raw_unwind(r.reason)) throw;  // 装配期不该有 yield，真出现就别吞",
        new="    throw;  // NEGCTL: 装配期 OOM 直接穿到宿主",
        claim="加载期 OOM 也必须走值通道。ADR-0015 决策 11 的原话是'Raise 永远不许"
              "出现在宿主的栈上'——摘掉这个 catch，帽低于当前用量时宿主进程直接 "
              "terminate（实测：terminate called after throwing 'lua::Raise'）",
        probes=["ffi-host"],
    ),
    # ---- 交互档 REPL（M7 CLI 收尾）----
    # 判据面是 `tools/replcheck.py`（kind=tool）。四条变异各打一个**独立的**
    # 半边：表达式糖、续行、打印、严格档。四者互不覆盖——摘掉任意一条，
    # 只有对应的那几个用例会红。
    dict(
        name="repl-no-expression-attempt",
        file="src/main.cpp",
        old='    int st = repl_load(vm, "return " + line + ";", func, err);',
        new="    int st = 2;  // NEGCTL: 不试'整行是表达式'",
        claim="提示符下敲 `1+1` 想看的就是 2。少了 addreturn 那一步，它是一条"
              "语法错误（`unexpected symbol near '1'`）——而 REPL 与脚本最不一样"
              "的地方正是这里",
        # 这一条同时让 `replcheck --negctl` 的 N1（基线用例）红：N1 用的就是
        # 那个用例。**加它是对的**——一把尺子的基线都过不了时，它自己的四格
        # 自检本来就不该报绿。
        probes=["replcheck", "replcheck-negctl"],
    ),
    dict(
        name="repl-no-continuation",
        file="src/main.cpp",
        # 锚点取**完整语句**（两行 return），不是第一行的前缀：插桩模板要把
        # 原语句放进 else 支，半条 `return … &&` 会造出 `} else { return … && }`
        # 这种编不过的形状（2026-11-17 实测，编译器裁决把它判死）。
        old=("  return msg.size() >= kEof.size() &&\n"
             "         msg.compare(msg.size() - kEof.size(), kEof.size(), kEof) == 0;"),
        new="  return false;  // NEGCTL: 永不判'没写完'",
        claim="续行靠'语法错误以 <eof> 结尾'判。摘掉之后多行函数/多行表全变成"
              "一条语法错误——交互时输入一个跨行表是常态，不是边角",
        probes=["replcheck"],
    ),
    dict(
        name="repl-print-nothing",
        file="src/main.cpp",
        old="  if (n <= 0) return;",
        new="  return;  // NEGCTL: 结果一律不打印",
        claim="表达式的结果必须打出来，否则 `1+1` 在提示符下就是一条什么都不做的"
              "语句——REPL 退化成只能看副作用",
        probes=["replcheck"],
    ),
    dict(
        name="repl-strict-mode",
        file="src/main.cpp",
        old='  func = load::load_text_chunk(vm, text, "=stdin", "t", err, false, &g_globals);',
        new='  func = load::load_text_chunk(vm, text, "=stdin", "t", err, true, &g_globals);  // NEGCTL',
        claim="交互档必须按非严格载入：严格是**逐 chunk** 生效的，而 REPL 一行一个"
              "chunk ⇒ 每行都要重新 global 一遍。这条变异让'全局跨行'那格当场红",
        probes=["replcheck"],
    ),
    # ---- SIGINT（Ctrl-C，M7 CLI 收尾）----
    # 判据面是 `tools/sigintcheck.py`（kind=tool）。两格各打一条**独立的**
    # 失败方式：标志没人看（中断没生效）、EINTR 被当成 EOF（按一下 Ctrl-C
    # 就把 REPL 关了）。两者的症状完全不同，但都会让人以为"REPL 坏了"。
    dict(
        name="sigint-ignored",
        file="src/vm/lua.vm.cppm",
        old="inline void check_interrupt(VM& vm) {\n"
            "  if (vm.interrupt_requested.load(std::memory_order_relaxed)) {",
        new="inline void check_interrupt(VM& vm) {\n"
            "  if (false) {  // NEGCTL: 不看中断标志",
        claim="中断请求必须有人看。摘掉之后 Ctrl-C 对正在跑的 Lua 代码完全没有"
              "作用（信号处理器只翻了一个没人读的标志）⇒ 死循环停不下来，"
              "判据的表现是**超时**",
        probes=["sigintcheck"],
    ),
    dict(
        name="sigint-eintr-as-eof",
        file="src/main.cpp",
        old="      if (std::ferror(stdin) != 0 && errno == EINTR) {",
        new="      if (false) {  // NEGCTL: 把 EINTR 当 EOF",
        claim="提示符处按 Ctrl-C 会让 fgetc 返回 EOF 并置 EINTR（因为 install_sigint"
              " 刻意不带 SA_RESTART）。把它当 EOF ⇒ 按一下 Ctrl-C 就把 REPL 关了"
              "——最容易被当成'正常退出'而没人发现",
        probes=["sigintcheck"],
    ),
    # ---- errerr / 栈溢出的错误处理（M8 全门 errors.lua 现场）----
    # 判据面是 `m8-errors`（m8diff --only=errors --gate=full，跑官方文件本身）。
    # 只有一条变异有判据（下面那条 `shrink-stack-during-stack-error`）：修复前的
    # SIGSEGV 是**三件事的合取**，拆开之后"errerr 自己分配/压栈"这一半单独摘掉
    # 已经压不出任何差别——实测记在下面那条的 uncatchable 里，别当"测过了"。
    dict(
        name="errerr-allocates-on-full-stack",
        file="src/state/lua.state.cppm",
        old="""    const Value& msg = gc_.errerrmsg();
    if (static_cast<int>(cur->thread.stack.size()) <= kMaxStack) {""",
        new="""    const Value& msg = gc_.errerrmsg();
    if (true) {  // NEGCTL: 走 push 那一条（错误路径自己压栈）""",
        claim="错误处理路径不许分配、不许再 ensure（AGENTS §4.4 的同一条纪律）。",
        # **等价变异（2026-11-03 实测，三个形状全压不出差别）**：
        #   1. 把 errerr 换成 `push(msg)` + 原样抛出：h5、V139a/b、errors.lua
        #      全门**全部照旧**。原因——现在的 `ensure` 把数组扩到"errerr 触发
        #      阈值 +1"，而 push 只有在 `top == size` 时才会再撞 errerr；gdb 实
        #      测 errerr 触发时 top=1000195/1000196 < size=1000201 ⇒ push 直接成功。
        #   2. 连"去掉那个 +1"一起摘（= 修复前的 ensure + 修复前的 errerr）：h5
        #      仍然不崩，errors.lua 全门仍然 PASS。
        #   3. 三处一起摘（再加"溢出期间收栈"）：h5 不崩，但 errors.lua 红——
        #      那个红是**收栈**单独就能造出来的（见下一条），不是这一半。
        # 也就是说修复前的 rc=139 是合取：收栈 bug 把 top 停在数组末尾，push 才
        # 真的绕回 errerr。机制的"缺席必挂"由下一条承担；这一半留作 OOM 路径的
        # 纪律（与 init_memerrmsg 同族），**没有自己的判据**。
        # 预留槽的越界写同样追不到：`std::vector` 的容量富余 ⇒ asan 看不见
        # （实测摘掉 +1 之后 asan 档 vm_tests 370/370 全绿；与 3814 行那条
        # 已登记的 uncatchable 同一个道理）。零分配那一半要压出来需要"第 N 次
        # 分配恰好失败"的确定性探针（债-6b），而这份语料光栈数组就要 ~16MB，
        # 内存帽的窗口不可能稳定命中。
        uncatchable="等价变异：`ensure` 把数组扩到阈值+1 ⇒ errerr 触发时 top 恒 "
                    "< size，`push` 必成功（gdb 实测 top=1000196/size=1000201）。"
                    "修复前的 SIGSEGV 需要与 shrink_stack 的 bug 合取，那一半由 "
                    "`shrink-stack-during-stack-error` 承担判据",
    ),
    dict(
        name="shrink-stack-during-stack-error",
        file="src/state/lua.state.cppm",
        old="    if (inuse > kMaxStack) return;  // 还在额外区里用着，别收",
        new="    // NEGCTL: 处理栈溢出时也收栈（会把保护点的槽剪掉）",
        claim="栈溢出期间保护点/错误对象可能就停在额外区（> kMaxStack）；收栈会把"
              "它们从数组里剪掉。之后 try_call 的 ensure(func+1) 在 catch 块里"
              "重新报 stack overflow，ERRERR 便从内层 pcall 穿出去，外层 xpcall "
              "拿到的不是 msgh 的返回值（errors.lua 全门 assert(msg == 15)）。"
              "**判据必须是 errors.lua 本身**：这个形状对栈布局敏感（V139 那种"
              "多一层 pcall 的写法实测抓不到，换成 h7 也不稳定——摘掉 guard 后"
              "返回值看起来仍然对，只有 msgh 被重入）。",
        probes=["m8-errors"],
    ),
    # ---- CLI 的两处可观测形状（M8 全门 main.lua 现场）----
    # 判据面是 `m8-cli`（跑 m8diff 的 main/files：真解释器端到端）。
    dict(
        name="luainit-chunkname-commandline",
        file="src/main.cpp",
        old="      } else if (do_string(vm, init, false, init_name) != 0) {",
        new="      } else if (do_string(vm, init, false) != 0) {  // NEGCTL: 丢掉 LUA_INIT 的 chunk 名",
        claim="`LUA_INIT` 的 chunk 名是 `=LUA_INIT`（或 `=LUA_INIT_5_5`），会进"
              "错误消息前缀；退回默认的 `=(command line)` 之后，main.lua 的"
              "`LUA_INIT:1: msg` 那格找不到消息",
        probes=["m8-cli"],
    ),
    dict(
        name="warn-prefix-per-part",
        file="src/main.cpp",
        old="""  if (!g_warn_cont) {
    std::fputs("Lua warning: ", stderr);
    g_warn_cont = true;
  }""",
        new="""  // NEGCTL: 每一段都重新打前缀（参考是 warnfon/warnfcont 状态机）
  std::fputs("Lua warning: ", stderr);
  g_warn_cont = true;""",
        claim="参考的多段警告只在前缀打一次（`warnfon` → `warnfcont`）："
              "`warn('a','b','c')` 输出 `Lua warning: abc`。每段都打前缀会让"
              "readline 那条三段警告变成三行，main.lua 断言整条消息时红。",
        probes=["m8-cli"],
    ),
    # ---------------- M7 FFI ----------------
    # **字段名必须是成员名本身**（2026-11-04）：注册时那个字符串以前是手抄的
    # （`.Field("x", &T::x)`），宿主改名字段 ⇒ 脚本静默拿到 nil 字段。现在名字
    # 从成员指针推（`.Field<&glm::vec3::x>()`，靠 `__PRETTY_FUNCTION__`），
    # 改名字段连编译都过不去。下面这条变异**模拟"手抄并且抄错"**：把推导换成
    # 一个写死的错名字——编得过（`member_name` 自己的 static_assert 仍然成立），
    # 但注册出来的字段名全是错的，`v.x` 变成 nil。
    dict(
        name="extern-field-name-hand-copied",
        file="src/ffi/lua.ffi.cppm",
        old="""  template <auto M>
  TypeBuilder& Field() {
    return Field(member_name<M>(), M);
  }""",
        new="""  template <auto M>
  TypeBuilder& Field() {
    return Field("field", M);  // NEGCTL: 退回"手抄一个名字"
  }""",
        claim="字段名从成员指针推，与偏移同一个来源；手抄的字符串会让『宿主"
              "结构体改名字段』变成运行期静默 nil（`v.x` 拿不到值，但注册成功、"
              "不报错）。",
        probes=["ffi-host"],
    ),
    # 内联缓存的三条语义负对照。缓存把"查表 + C 调用"换成"按偏移读"，
    # 最容易丢的恰好是三件**不在内存里**的事实：脚本改过的 __index、
    # 改过的 __newindex、以及借用的 epoch。三条都由 ffi-host 的字段段
    # 先命中缓存、再改环境来判——只读一次字段是抓不到的。
    dict(
        name="extern-ic-ignores-index-meta",
        file="src/ffi/lua.ffi.cppm",
        old="  if (!extern_meta_builtin(vm, tid, /*write=*/false)) return false;",
        new="""  // NEGCTL: 不再确认 __index 仍是内建函数
  if (false) return false;""",
        claim="内联缓存只对『__index 还是内建 C 函数』成立。脚本把 "
              "`getmetatable(t).__index` 换成自己的函数之后，直接按偏移读会"
              "静默跳过它——字段值仍然读得到，所以值比对型测试会全绿。",
        probes=["ffi-host"],
    ),
    dict(
        name="extern-ic-ignores-newindex-meta",
        file="src/ffi/lua.ffi.cppm",
        old="  if (!extern_meta_builtin(vm, tid, /*write=*/true)) return false;",
        new="""  // NEGCTL: 不再确认 __newindex 仍是内建函数
  if (false) return false;""",
        claim="写快路径同理：脚本换了 __newindex 之后，缓存仍直接写宿主对象，"
              "自定义的写入函数不执行——宿主内存被改而脚本以为没改。",
        probes=["ffi-host"],
    ),
    dict(
        name="extern-ic-ignores-borrow-epoch",
        file="src/ffi/lua.ffi.cppm",
        old="""inline bool extern_readable(VM& vm, const Value& o) {
  switch (o.tt) {
    case tt::VEXTERN_AGG:
    case tt::VEXTERN_BOX: return true;
    case tt::VEXTERN_BORROW:
      return o.payload.raw[1] == vm.borrow_epoch && o.payload.raw[0] != 0;""",
        new="""inline bool extern_readable(VM& vm, const Value& o) {
  switch (o.tt) {
    case tt::VEXTERN_AGG:
    case tt::VEXTERN_BOX: return true;
    case tt::VEXTERN_BORROW:
      // NEGCTL: 只判空，不比较 borrow_epoch
      return o.payload.raw[0] != 0;""",
        claim="缓存命中之后仍必须比较借用 epoch。摘掉之后上一帧存下来的借用"
              "会读到合法内存里的**别人的对象**——不崩、不报错，值看起来很"
              "正常，只有跨宿主边界才能判出来。",
        probes=["ffi-host"],
    ),
    # 参数槽的类型检查是整个 FFI 的地基：少了它，"声明什么就只收什么"变成
    # "按签名的布局重新解释 payload"——字符串的 payload 是个指针，直接当整数
    # 读出来就是一个巨大的数，`pcall` 还会返回 true。**值比对型测试对此失明**
    # （内存里确实有个数），所以探针必须是"这条调用必须失败"。
    # 两个外部标量类型的 payload 都是整数：把它们区分开的**只有 type_id**。
    # 摘掉这条比较之后 `tag_value(entity)` 会拿着 entity 的 payload 当 tag 用，
    # 而且 pcall 返回 true——类型系统静默失效，值和内存都没问题，只有语义错。
    dict(
        name="extern-scalar-type-id-unchecked",
        file="src/ffi/lua.ffi.cppm",
        old="      if (v.tt == tt::VEXTERN && v.type_id == want)",
        new="      if (v.tt == tt::VEXTERN /* NEGCTL: 不比 type_id */)",
        claim="外部标量的类型身份只由 type_id 承担；两个不同的 enum class 在"
              "内存里长得一模一样（TEXTERN + 整数 payload）。不比较 type_id 就是"
              "把 entity 当 tag 用而毫无察觉——值比对型测试对此完全失明。",
        probes=["ffi-host"],
    ),
    # 聚合体不能当表键（ADR-0015 决策 2）。摘掉这条拒绝之后 `t[v] = 1` 会
    # **静默成功**：哈希路径本身能算出一个位置，所以既不崩也不报错，只是
    # "按值哈希"与 `==` 的一致性从此没有保证（浮点 padding、NaN 之类）。
    # 借用 epoch（ADR-0015 决策 4）。摘掉比较之后，"上一帧存下来的句柄"仍然能
    # 解引用——而且**值常常还是对的**（宿主池子没动），所以这是最典型的
    # "值比对型测试失明"：只有跨帧形状（两个 chunk）+ 这条变异能证明机制在。
    # 契约 B（ADR-0015 决策 4）：声明了 invalidates_borrows 的宿主函数必须在
    # 返回后推 epoch。摘掉的方式是"声明被忽略"（注册时恒写 0），**不是**删推送
    # 语句——推送有两处（void / 非 void 分支），删一处等于测了半个变异。
    # 摘掉之后 `compact_pool` 搬了池子而借用继续有效，脚本读到的是**另一个实体**
    # 的组件：不崩、值也像个 Transform，只有"这里必须报错"那条断言能抓。
    # 按值副本不可写字段（ADR-0015 决策 2 的连带规则，也是"和 C++ 同规"那条：
    # `get_vec3().x = 5` 在 C++ 里也编译不过）。摘掉拒绝之后赋值**静默成功**：
    # 它改的是栈上的临时副本，原对象纹丝不动——脚本读到旧值，没有任何报错。
    dict(
        name="extern-agg-field-assign-allowed",
        file="src/ffi/lua.ffi.cppm",
        old="  if (o.tt == tt::VEXTERN_AGG) reject_copy_assign(vm, name, o);",
        new="  if (false) reject_copy_assign(vm, name, o);",
        claim="按值副本改了没人看见（可能躺在局部槽里看得见，也可能刚从表字段"
              "拷出来看不见），同一个表达式两种结果。必须拒绝。",
        probes=["ffi-host"],
    ),
    # VM 上下文必须显式挂在 Collector 上：去掉之后同一线程两台 State 会
    # 互相顶掉（roots/error/终结器全走错 VM）。
    dict(
        name="vm-ctx-not-set",
        file="src/state/lua.state.cppm",
        old="    gc_.set_ctx(this);",
        new="    // NEGCTL: 不挂 ctx",
        claim="Collector 的 error/roots/终结器/紧急抬根都从 ctx 找回 VM。不挂 "
              "ctx ⇒ 同一线程两台 State 中，A 的报错/GC 会落到 B（或空指针）。",
        probes=["multivm-host"],
    ),
    # 宿主 `embed::LuaValue` / `LuaTable` 的根槽必须进 mark_roots_vm：
    # C++ 侧只存 Value 副本，不在 VM 栈上。
    dict(
        name="host-roots-not-marked",
        file="src/state/lua.state.cppm",
        old="  for (const Value& v : vm->host_roots) c.mark(&v);",
        new="  // NEGCTL: 宿主句柄不标根",
        claim="run_values 返回的 table 句柄只由 host_roots 提着；不标根 ⇒ "
              "collectgarbage 之后表被回收，下一次 get 是 UAF。"
              "**LuaFunction 用的是同一套根槽**（不是新机制）：摘掉标记之后 "
              "`ffi-host` 里\"显式全量回收再调用句柄\"那一格也必须响——"
              "否则只能说明那个探针没真的把 GC 跑起来。",
        probes=["table-host", "ffi-host"],
    ),
    # ---- 宿主回调句柄（LuaFunction / State::call）----
    # ① 句柄的存活令牌。**安全性由 lua_value_of 兜着**，这一行负责把原因说成
    #   "State 已销毁"而不是含糊的"不是函数"——诊断也是可观测面。
    dict(
        name="lua-fn-liveness-message",
        file="src/embed/lua.embed.cppm",
        old="""  if (!fn.fn_.root_ || fn.fn_.root_->alive.expired())
    return fail("LuaFunction is no longer valid (State has been destroyed)");""",
        new="""  if (!fn.fn_.root_)  // NEGCTL: 不判存活令牌（只影响诊断，不影响安全）
    return fail("LuaFunction is no longer valid (State has been destroyed)");""",
        claim="State 析构后句柄必须报\"State 已销毁\"。摘掉存活判定之后，跨 State "
              "检查会先撞上（消息变成 different State）⇒ 宿主拿不到根因，"
              "而这正是需求文档 §2.3 点名要求的那条诊断。",
        probes=["ffi-host"],
    ),
    # ② 真正的安全网：句柄 → 根槽的翻译点必须查存活令牌。这一条摘掉是 UAF，
    #   判据只可能是 asan（值比对对 UAF 天生失明，AGENTS §4.2）。
    dict(
        name="handle-liveness-not-checked",
        file="src/embed/lua.embed.cppm",
        old="  if (!r || r->index < 0 || r->alive.expired()) return nullptr;",
        new="  if (!r || r->index < 0) return nullptr;  // NEGCTL: 不查存活令牌",
        claim="LuaValue/LuaTable/LuaFunction 的根槽索引在 State 析构后跟着 VM 一起"
              "失效。不查存活令牌 ⇒ 拿 old 句柄读已释放的 host_roots（heap-use-"
              "after-free）。ffi_host 的生命周期格把 State 放在堆上再 delete，"
              "让 asan 有页可报。",
        probes=["ffi-host"],
    ),
    # ③ 重入检查：v1 只允许宿主顶层调用。摘掉它之后，从 extern 里能"成功"
    #   回调，而外层调用看起来一切正常——这正是文档说的最坏半成品。
    dict(
        name="call-reentrant-allowed",
        file="src/embed/lua.embed.cppm",
        old="""  if (!vm_.cis().empty())
    return fail("State::call is not reentrant");""",
        new="""  if (false)  // NEGCTL: 允许从 extern 里重入
    return fail("State::call is not reentrant");""",
        claim="从 extern 里调 State::call 必须拿到 not reentrant，且外层调用正常"
              "返回。摘掉之后内层调用会\"成功\"（probe 脚本拿到 1 而不是 0），"
              "于是脚本与宿主都以为重入是支持的。",
        probes=["ffi-host"],
    ),
    # ---- extern 的宿主上下文（需求 B）----
    # ④ 上下文传递。摘成 nullptr 之后，带上下文的 extern 拿到空 this。
    dict(
        name="extern-context-dropped",
        file="src/ffi/lua.ffi.cppm",
        old="""      vm, name, reinterpret_cast<void*>(fn), static_cast<void*>(&context),
      attrs);""",
        new="""      vm, name, reinterpret_cast<void*>(fn), nullptr,  // NEGCTL: 丢上下文
      attrs);""",
        claim="强类型上下文必须在调用点真的传进去。摘成 nullptr ⇒ extern 内部"
              "解引用空 Context（bump 的计数器）。**脚本可见签名不变**这一半由"
              "另一条变异（extern-contract-counts-context）钉着，两条合起来才"
              "说明\"上下文只存在于宿主侧，且真的到了宿主侧\"。",
        probes=["ffi-host"],
    ),
    # ⑤ 契约清单把上下文算进 arity。脚本面一变，离线校验器立刻能抓到。
    dict(
        name="extern-contract-counts-context",
        file="src/ffi/lua.ffi.cppm",
        old="    (add_param(std::type_identity<A>{}), ...);",
        new="""    (add_param(std::type_identity<A>{}), ...);
    if constexpr (HasCtx) c.params.push_back("number");  // NEGCTL: 把上下文算进 arity""",
        claim="上下文的承诺是\"脚本可见签名里没有它\"。把它塞进 params ⇒ "
              "contract_sample.lua 里 `bump_a()` 的 0 个实参与清单的 arity=1 "
              "对不上，fficontract 当场报。这是唯一一条能在**跑之前**抓到"
              "签名面泄漏的判据。",
        probes=["fficontract"],
    ),
    # ---- 生成物（tools/ffi/apigen.py）----
    # ⑦ 清单的 arity 是 stub 与注册点之间唯一的漂移判据。多算一个之后，
    #   `apigen check`（对着 C++ 头文件的参数个数）与 `fficontract`（清单自洽：
    #   arity == len(params)）都必须响。
    dict(
        name="contract-arity-off-by-one",
        file="src/state/lua.state.cppm",
        # 锚点**避开字符串字面量里的花括号**：插桩模板要把片段搬进
        # `if (MUT) { … } else { … }`，而整文件的花括号配平检查会数到
        # `"{\"name\":"` 里那个 `{`（实测：整段锚点让 state 文件净花括号 +1，
        # 生成器拒绝落盘 ⇒ 插桩档 0.1s 就红）。只框 arity 那半句。
        old='",\\"arity\\":" + num(f.params.size());',
        new='",\\"arity\\":" + num(f.params.size() + 1);  // NEGCTL: 多算一个',
        claim="契约清单的 arity 是脚本可见签名。多算一个 ⇒ fficontract 的清单自洽"
              "（arity == len(params)）当场红；apigen 的 stub 生成拿它与 C++ 头文件"
              "的参数个数对账，也必须红——那两条是同一份事实的两个消费者。",
        probes=["apigen", "fficontract", "apigen-negctl"],
    ),
    # ⑧ 字段名必须来自成员指针。全叫 "x" 之后类型表能注册（编译期不报），
    #   但脚本读 `v.y` 拿到 nil——生成物的端到端探针才看得见。
    dict(
        name="field-name-always-x",
        file="src/ffi/lua.ffi.cppm",
        old="""  TypeBuilder& Field() {
    return Field(member_name<M>(), M);
  }""",
        new="""  TypeBuilder& Field() {
    return Field("x", M);  // NEGCTL: 字段名不来自成员指针
  }""",
        claim="`Field<&T::y>()` 的名字与偏移必须来自**同一个**成员指针。名字改成"
              "常量后注册仍然成功（`Field(name, M)` 照样算偏移），只有脚本侧"
              "`v.y` 变成 nil。这条也顺带钉住「生成器的字段名来自 AST」那一半："
              "生成物调用的是 `Field<&T::y>()`，名字错了它一样读不到。",
        probes=["generated-api"],
    ),
    # ⑥ 清单的 has_context 标记。它是"脚本面与宿主面可区分"的唯一机器可读出口。
    dict(
        name="extern-has-context-not-recorded",
        file="src/ffi/lua.ffi.cppm",
        old="    c.has_context = HasCtx;",
        new="    c.has_context = false;  // NEGCTL: 不记录上下文",
        claim="清单里的 has_context 是宿主侧唯一能问\"这个函数是不是带着对象\"的"
              "地方（arity/params 刻意不含它）。不记录 ⇒ 文档/校验器/诊断都失去"
              "这个区分，而脚本面完全正常——最容易被当成\"没有差别\"。",
        probes=["ffi-host"],
    ),
    # 外部类型的共享元表必须进 mark_roots_vm：C++ 侧只存裸指针。
    dict(
        name="extern-meta-not-rooted",
        file="src/state/lua.state.cppm",
        old="    c.mark(et.meta);",
        new="    // NEGCTL: 不标根",
        claim="外部类型的共享元表是 C++ 侧的裸指针，GC 只能靠根钩子看见它。"
              "不标根 ⇒ 一轮全量回收之后字段访问拿到的是已释放对象。",
        probes=["ffi-host"],
    ),
    # boxed 值（>16B，如 glm::mat4）的 UData 生命周期归 GC：Value 必须是
    # collectable，否则 mark_value 不会沿它标 UData。摘掉 ctb 之后一轮
    # collectgarbage 就把结果收掉，下一次 `mat4_equals` 读已释放内存。
    # 这条的判据是 **asan**（值比对对 UAF 天生失明，见 AGENTS §4.2）。
    dict(
        name="extern-box-not-collectable",
        file="src/core/lua.core.cppm",
        old="inline constexpr std::uint8_t VEXTERN_BOX = ctb(variant(TEXTERN, 3));",
        new="inline constexpr std::uint8_t VEXTERN_BOX = variant(TEXTERN, 3);",
        claim="boxed 值的 UData 只能从 Value 到达。Value 不带 collectable 位"
              "⇒ GC 看不见 UData ⇒ 一轮全量回收后 m1*m2 的结果被释放，"
              "下一次参数读或 equals 就是 UAF。",
        probes=["object-host"],
    ),
    # 热分发（computed goto）的负对照：把热 ADD 的实现从加法改成减法。
    # 如果热路径是死的（kHotOp 没指到、或 run_hot 没被调用），这条变异
    # 不会被任何网抓到——它同时钉"热路径真的在跑"和"语义与 step 一致"。
    dict(
        name="hot-add-becomes-sub",
        file="src/vm/lua.vm.cppm",
        old="HOT_ARITH(add, M::OpAdd)",
        new="HOT_ARITH(add, M::OpSub)",
        claim="热路径的 ADD 必须是加法；vm_tests 的算术断言必须抓到。",
        probes=["vm_tests", "corpus-plain"],
    ),
    # 热 GETUPVAL 的负对照：读错上值索引（A 域而不是 B 域）。
    dict(
        name="hot-getupval-wrong-index",
        file="src/vm/lua.vm.cppm",
        old="  const UpVal* uv = cl_value(&st[base - 1])->upvals[P::get_b(i)];\n  st[base + P::get_a(i)] = state::uv_ref(uv);",
        new="  const UpVal* uv = cl_value(&st[base - 1])->upvals[P::get_a(i)];\n  st[base + P::get_a(i)] = state::uv_ref(uv);",
        claim="热 GETUPVAL 必须读 B 域的上值；读 A 域会把结果写错。",
        probes=["vm_tests", "corpus-plain"],
    ),
    # 短串表查找快路径的负对照：跳过键比较，把同桶的另一个字符串当命中。
    # 如果 t_getstr 是死代码（快路径没进），这条变异不会被任何网抓到。
    dict(
        name="tgetstr-skips-key-compare",
        file="src/gc/lua.gc.cppm",
        old="      if (tt::novariant(n->key.tt) == tt::VSHRSTR &&\n"
            "          obj::gco2ts(gc_value(&n->key)) == key)\n"
            "        return is_empty(&n->value) ? nullptr : &n->value;",
        new="      if (tt::novariant(n->key.tt) == tt::VSHRSTR)\n"
            "        return is_empty(&n->value) ? nullptr : &n->value;  // NEGCTL: 不比较键",
        claim="短串快路径必须比较键；跳过比较会把同桶的另一个字符串当成命中。",
        probes=["table-plain", "corpus-plain"],
    ),
    # vecmath 自测的"把 add 改成减 ⇒ 当场红"现在登记成闸门判据，不再只是
    # 注释里的手工承诺。
    dict(
        name="vecmath-add-becomes-sub",
        file="src/math/lua.vecmath.cppm",
        old="inline glm::vec3 add(glm::vec3 a, glm::vec3 b) { return a + b; }",
        new="inline glm::vec3 add(glm::vec3 a, glm::vec3 b) { return a - b; }",
        claim="vec3.add 的语义是加法；自测的 add.x/add.y/add.z 三条断言必须响。",
        probes=["vecmath-selftest"],
    ),
    # 融合动词的负对照：每条都从**产品入口**打（vecmath-cli = luacpp），
    # 不能只靠 bench 自己装的那一份。
    dict(
        name="vecmath-transform-point-drops-translation",
        file="src/math/lua.vecmath.cppm",
        old="  return glm::vec3(m * glm::vec4(v, 1.0f));",
        new="  return glm::vec3(m * glm::vec4(v, 0.0f));",
        claim="transform_point 必须带平移；自测的 translate.x/y/z 三格必须响。",
        probes=["vecmath-selftest", "vecmath-cli"],
    ),
    dict(
        name="vecmath-normalize-or-zero-always-zero",
        file="src/math/lua.vecmath.cppm",
        old="  return l2 > 0.0f ? v * glm::inversesqrt(l2) : glm::vec3(0.0f);",
        new="  return glm::vec3(0.0f);",
        claim="normalize_or_zero 只对零向量返回零；非零向量的长度必须是 1。",
        probes=["vecmath-selftest", "vecmath-cli"],
    ),
    dict(
        name="vecmath-reflect-sign",
        file="src/math/lua.vecmath.cppm",
        old="  return glm::reflect(v, n);",
        new="  return -glm::reflect(v, n);",
        claim="反射的符号：v=(1,-1,0), n=(0,1,0) 必须得到 (1,1,0)。",
        probes=["vecmath-selftest", "vecmath-cli"],
    ),
    # 标准 CLI 里的 vec3/vec4/mat4 全靠 run_state 那一行装配。**vecmath_bench
    # 自己装一份，所以它对这个变异天生失明**——这正是要单独一格 vecmath-cli 的
    # 理由：摘掉之后 bench 仍然全绿，只有 luacpp 会报 `variable 'vec3' not
    # declared`（严格档的免声明名单也是在这之后才收的）。
    dict(
        name="cli-skips-vecmath",
        file="src/main.cpp",
        old="  vecmath::open(vm);\n",
        new="  // NEGCTL: 不装 vecmath\n",
        claim="发布版 CLI 必须直接能用 vec3/vec4/mat4；摘掉装配后 luacpp 跑"
              "vecmath 自测当场 not declared，而 vecmath_bench 仍然全绿。",
        probes=["vecmath-cli"],
    ),
    # VM 拥有的对象靠 `__gc` 兜底析构。摘掉 `__gc` 之后普通 close 仍能跑，
    # 但"不 close 直接丢给 GC"这条路径泄漏——object_host 的 destroy 计数
    # 正好钉这一格。
    dict(
        name="extern-owned-gc-not-finalized",
        file="src/ffi/lua.ffi.cppm",
        old="    vm.set_str(&k, \"__gc\");\n"
            "    state::set_cfunction(&v, &owned_finalize);\n"
            "    vm.gc_.t_set(t, k, v);",
        new="    // NEGCTL: 不装 __gc",
        claim="VM 拥有的对象必须靠 __gc 兜底 delete。摘掉之后不 close 的对象"
              "泄漏，而 close/<close> 两条路径仍然绿——这正是\"只测了确定性"
              "释放\"的假覆盖。",
        probes=["object-host"],
    ),
    # close 之后控制块还在（GC 还没回收），必须靠 closed 标志拒绝解引用。
    dict(
        name="extern-owned-closed-check-ignored",
        file="src/ffi/lua.ffi.cppm",
        old="      if (!c->closed) return Borrowed<T>{static_cast<T*>(c->p)};",
        new="      if (true) return Borrowed<T>{static_cast<T*>(c->p)};  // NEGCTL",
        claim="close 只置 closed + delete；句柄本身还在，直到 GC 回收控制块。"
              "摘掉 closed 检查之后 `o:close(); o:get()` 解引用已释放对象。",
        probes=["object-host"],
    ),
    # shared 的 UData 也只能从 Value 到达：Value 必须 collectable。
    dict(
        name="extern-shared-not-collectable",
        file="src/core/lua.core.cppm",
        old="inline constexpr std::uint8_t VEXTERN_SHARED = ctb(variant(TEXTERN_SHARED, 0));",
        new="inline constexpr std::uint8_t VEXTERN_SHARED = variant(TEXTERN_SHARED, 0);",
        claim="shared 句柄的 UData 只由 Value 引用；Value 不带 collectable 位 ⇒ "
              "一轮 GC 之后控制块被回收，下一次方法调用/__gc 是 UAF。",
        probes=["object-host"],
    ),
    # shared 的 close 必须释放 Lua 那一份 shared_ptr；不释放就是引用计数泄漏。
    # C++ 还持有的时候看不出来，只有 C++ 也放手之后 destroy 计数才响。
    dict(
        name="extern-shared-close-not-released",
        file="src/ffi/lua.ffi.cppm",
        old="  c->owner.reset();  // 释放 Lua 这一份；C++ 还持有则对象继续活",
        new="  // NEGCTL: 不释放 Lua 这一份",
        claim="shared 的 close/__gc 必须 reset 控制块里的 shared_ptr。摘掉之后"
              "C++ 放手、Lua 也 close 了，对象仍被控制块钉住 ⇒ 析构计数不涨。",
        probes=["object-host"],
    ),
    # close 之后 shared 句柄的 p 是 nullptr；必须靠 closed 检查拦下解引用。
    dict(
        name="extern-shared-closed-check-ignored",
        file="src/ffi/lua.ffi.cppm",
        old="      if (!c->closed && c->p != nullptr)\n"
            "        return Borrowed<T>{static_cast<T*>(c->p)};",
        new="      if (true)\n"
            "        return Borrowed<T>{static_cast<T*>(c->p)};  // NEGCTL",
        claim="shared 的 close 只释放引用并置 p=null；句柄还在直到 GC。"
              "摘掉 closed 检查之后 close 后的方法调用解引用 nullptr。",
        probes=["object-host"],
    ),
    # 方法表是 C++ 侧裸指针，必须进 mark_roots_vm；否则 `w:inc()` 的函数
    # 对象被回收，字段读还正常（元表另有一条根），行为看起来只是"方法没了"。
    dict(
        name="extern-method-table-not-rooted",
        file="src/state/lua.state.cppm",
        old="    c.mark(et.methods);",
        new="    // NEGCTL: 方法表不标根",
        claim="方法表是 C++ 侧的裸指针，GC 只能靠根钩子看见它。不标根 ⇒ "
              "一轮全量回收之后 `w:get()` 返回已释放的 C 闭包。",
        probes=["object-host"],
    ),
    # ---- 宿主异常 → Lua 错误（ADR-0015 决策 9）----
    # 实测过没有这道 catch 的现场：宿主抛异常穿过 VM 的 C++ 帧，而调用帧存在
    # std::vector 里、手工 push/pop（不是 RAII）⇒ 帧数 0→3、top 不回零、
    # <close> 不跑、上值不关，**而下一个 chunk 照样能跑**。所以探针不能只看
    # "有没有崩"，宿主脚本跑完之后还要查帧表与栈顶（ffi_host 里那两条 if）。
    dict(
        name="extern-no-catch-all",
        file="src/ffi/lua.ffi.cppm",
        old="    host_failed(vm, cl->upvalues[kUpHostErr], name);",
        new="    throw;  // NEGCTL: 不转成 Lua 错误，让宿主异常穿出去",
        claim="宿主抛出的 C++ 异常必须在边界转成 Lua 错误。放它穿出去会留下"
              "脏调用帧与脏栈顶，而解释器看起来还在正常工作。",
        # ffi-host 报"按道理的"证据（帧数 0→3）；vm_tests 是第二张网（V137b
        # 的宿主函数没有 try/catch，异常直接掀掉进程）。
        probes=["ffi-host", "vm_tests"],
    ),
    # 摘掉 Raise 那一支 ⇒ 嵌套 Lua 调用报的错被换成"宿主函数出错"，
    # 脚本自己的错误消息被吞。探针验的是消息**内容**，不是有没有报错。
    dict(
        name="extern-raise-converted-as-host-error",
        file="src/ffi/lua.ffi.cppm",
        old="""  } catch (const Raise&) {
    throw;  // 方言自己的错误：原样走，不当宿主异常、也不推 epoch
  } catch (...) {""",
        new="""  } catch (...) {  // NEGCTL: 没有 Raise 那一支，一切异常都当宿主错误""",
        claim="Raise 必须原样上抛。把它转成宿主异常，脚本里 error() 的消息就"
              "被 'error in host function' 覆盖掉了。",
        # 判据在 vm_tests（V137a）：宿主验收程序只许窄接口，构造不了 Raise。
        probes=["vm_tests"],
    ),
    # 抛出路径也要推 epoch（契约 B 的补集）：改了一半的池子比改完的更危险。
    dict(
        name="extern-throw-skips-epoch",
        file="src/ffi/lua.ffi.cppm",
        old="""    if (invalidates && !bumped) {  // 抛出路径的 epoch（负对照锚点）
      bumped = true;
      ++vm.borrow_epoch;
    }""",
        new="    // NEGCTL: 抛异常不推 epoch（只有正常返回才推）",
        claim="声明了 invalidates_borrows 的函数抛异常也算毁对象：池子改了"
              "一半，借用还指向合法内存、里面是别的实体的组件。",
        probes=["ffi-host"],
    ),
    # 消息必须**注册期** intern。改成抛出时现拼（vm.error 会 intern + 拼位置
    # 前缀），探针那格"精确相等"就红。为什么这条值得钉：异常源可能就是内存
    # 不足，在 catch 里再分配就是"报错自己还要分配 ⇒ 无限递归"（AGENTS §4.4
    # 同族）。判据是消息形状，机制是"不在抛出点分配"——**这条是代理判据，
    # 不是直接判据**，登记清楚。
    dict(
        name="extern-host-err-msg-built-at-throw",
        file="src/ffi/lua.ffi.cppm",
        old="  vm.raise_value(preinterned);",
        new='  vm.error("error in host function", 1);  // NEGCTL: 抛出点分配',
        claim="宿主异常的消息必须是注册期 intern 好的固定串：在抛出点分配，"
              "遇到 OOM 型异常就是无限递归。",
        # 两条网都是**精确匹配消息**：现拼的那版带位置前缀、且没有函数名。
        probes=["ffi-host", "vm_tests"],
    ),
    # ---- ffi::Result（ADR-0015 决策 11 第 2 种失败）----
    # 失败必须带**两个**返回值。退化成 1 个（只给 nil）之后脚本拿不到码，
    # 而 `if v == nil then` 这类写法照样工作 —— 那是"错误被静默吞掉"的形状。
    dict(
        name="result-fail-returns-one-value",
        file="src/ffi/lua.ffi.cppm",
        old="""    set_nil(&vm.s(slot));
    set_extern(&vm.s(slot + 1), static_cast<std::uint32_t>(ids.err),
               static_cast<std::int64_t>(r.error()));
    return 2;""",
        new="""    set_nil(&vm.s(slot));
    return 1;  // NEGCTL: 只给 nil，错误码丢了""",
        claim="声明可失败的函数，失败必须返回 (nil, code) 两个值：只给 nil 的话"
              "脚本知道失败了但不知道为什么，而所有 `if v == nil` 的写法照常工作。",
        probes=["ffi-host"],
    ),
    # `Result<void,E>` 成功返回 true，**不是 0 个值**。摘掉之后
    # `if not f() then` 在成功时也进分支 —— 只测"失败时不成立"那一半的探针
    # 会被这条躲过去，所以宿主脚本 B5 那格两个方向都测。
    dict(
        name="result-void-returns-nothing",
        file="src/ffi/lua.ffi.cppm",
        old="""    set_bool(&vm.s(slot), true);  // **不是 0 个值**，见 Result<void,E> 的注释
    return 1;""",
        new="""    return 0;  // NEGCTL: 成功返回 0 个值（条件里就是 nil ⇒ 假）""",
        claim="Result<void,E> 成功必须返回 true：返回 0 个值时 `if not f() then`"
              "在成功时也成立，那是能潜伏几个月、评审也看不出来的静默 bug。",
        probes=["ffi-host"],
    ),
    # 错误码必须带**类型身份**写进槽。写成普通整数之后 type() 变 number、
    # `e == ERR.x` 恒假、表键也串了 —— 而脚本看起来"拿到了一个值"。
    dict(
        name="result-err-code-loses-type-id",
        file="src/ffi/lua.ffi.cppm",
        old="""    set_extern(&vm.s(slot + 1), static_cast<std::uint32_t>(ids.err),
               static_cast<std::int64_t>(r.error()));""",
        new="""    set_int(&vm.s(slot + 1),
            static_cast<std::int64_t>(r.error()));  // NEGCTL: 丢掉类型身份""",
        claim="错误码是强类型标量：丢掉 type_id 之后它退化成裸整数，与另一个枚举"
              "的同值不再可分（`type()` 说 number、跨类型相等判真、表键串位）。",
        probes=["ffi-host"],
    ),
    # 失败路径上那句 ensure(slot + 2) 是**按调用方契约**写的，压不出差别：
    # 调用方 vmcall 只保证 ensure(func + narg + 2)，narg=0 时 base+1 并不在
    # 保证范围内；但 thread.stack 是 std::vector，尺寸按倍增增长，实际几乎
    # 总有富余 ⇒ asan 也追不到。登记下来，别让它假装"测过了"。
    dict(
        name="result-fail-second-slot-unensured",
        file="src/ffi/lua.ffi.cppm",
        old="    vm.ensure(slot + 2);",
        new="    // NEGCTL: 不 ensure 第二个结果槽",
        claim="失败写两个槽，第二个可能越过调用方保证的范围（vmcall 只 ensure"
              "到 func + narg + 2，narg=0 时 base+1 不在其中）。",
        uncatchable="std::vector 的倍增容量几乎总给得到富余，asan 追不到越界；"
                    "要压出来得让栈恰好停在 size()，而 Lua 侧没有那个旋钮"
                    "（与债-6b『必须第 N 次分配恰好失败』同族）。**契约上"
                    "承重，照抄参考的边界纪律，判据缺席时先怀疑探针而不是删实现**",
    ),
    dict(
        name="extern-invalidates-flag-ignored",
        file="src/ffi/lua.ffi.cppm",
        old="  set_int(&ups[kUpAttrs], attrs.invalidates_borrows ? 1 : 0);",
        new="  set_int(&ups[kUpAttrs], 0);  // NEGCTL: 声明被忽略",
        claim="会毁掉对象的宿主函数必须让已发出的借用失效；忽略声明之后，池子"
              "压缩了而借用照样能解引用，读到的是别的实体的组件。",
        probes=["ffi-host"],
    ),
    dict(
        name="borrow-epoch-unchecked",
        file="src/ffi/lua.ffi.cppm",
        old="      if (v.payload.raw[1] == vm.borrow_epoch)",
        new="      if (true /* NEGCTL: 不比 epoch */)",
        claim="借用句柄解引用必须比 epoch：脚本把 `world.transform(e)` 存下来、"
              "宿主返回过一次之后再用的话，那是已经不该再有效的引用。摘掉之后"
              "跨帧使用静默成功。",
        probes=["ffi-host"],
    ),
    # 借用当表键：键活得比借用久，地址还会被复用 ⇒ 必须拒绝。
    dict(
        name="extern-borrow-table-key-allowed",
        file="src/gc/lua.gc.cppm",
        old="    if (key.tt == tt::VEXTERN_BORROW) {",
        new="    if (false) {",
        claim="借用句柄不能当表键（键要活得比表达式久，借用按定义活不过本次"
              "宿主调用；按地址做键还会在对象释放、地址复用后指到错条目）。",
        probes=["ffi-host"],
    ),
    dict(
        name="extern-agg-table-key-allowed",
        file="src/gc/lua.gc.cppm",
        old="    if (key.tt == tt::VEXTERN_AGG || key.tt == tt::VEXTERN_BOX ||\n"
            "        key.tt == tt::VEXTERN_OWNED || key.tt == tt::VEXTERN_SHARED) {",
        new="    if (false) {",
        claim="聚合体做表键必须报错：按值哈希要求它与 `==` 完全一致，按身份又会"
              "出现 a == b 却占两个键。摘掉之后写入静默成功，判据是宿主脚本里"
              "`pcall(function() t[v] = 1 end)` 必须失败。",
        probes=["ffi-host"],
    ),
    dict(
        name="ffi-skip-arg-type-check",
        file="src/ffi/lua.ffi.cppm",
        old="    if (v.tt == tt::VNUMINT) return v.payload.i;",
        new="    if (true) return v.payload.i;  // NEGCTL: 不查 tag，直接读 payload",
        claim="extern 的实参必须**先验 tag 再读 payload**。摘掉之后 "
              "`add(1, 'x')` 把字符串的 payload（一个指针）当整数读，"
              "pcall 返回 true 且值是个巨大的数——类型检查静默失效。",
        probes=["ffi-host"],
    ),
    dict(
        name="table-sort-pivot-i",
        file="src/lib/lua.libs.impl.cpp",
        old="        if (i == up - 1)  // a[up-1] < P == a[up-1]：比较器自相矛盾",
        new="        if (false)  // a[up-1] < P == a[up-1]：比较器自相矛盾",
        claim="partition 的**第一条** invalid order function 自检。摘掉就变成"
              "「比较器写错了但不报错」的假宽容（实测触发形状：恒 true 的比较器"
              "在 n>=10 时报）",
        probes=["table-plain"],
    ),
    dict(
        name="table-sort-pivot-j",
        file="src/lib/lua.libs.impl.cpp",
        old="        if (j < i) vm.error(\"invalid order function for sorting\", /*skip=*/1);",
        new="        if (false) vm.error(\"invalid order function for sorting\", /*skip=*/1);",
        claim="partition 的**第二条**自检（j < i 那处）。两条是独立代码，"
              "只测一条等于另一条没测（第七批的 ccmt 两格教训）",
        probes=["table-plain"],
    ),
    dict(
        name="table-sort-pivot-choice",
        file="src/lib/lua.libs.impl.cpp",
        old="        p = (lo + up) / 2;  // 小区间或没有随机源：中间元素当主元",
        new="        p = lo + 1;  // 小区间或没有随机源：中间元素当主元",
        claim="主元选择是**算法逐位规格**：比较器被调的次数/顺序/实参都可观察"
              "（实测 n=2,3,4,5 的比较次数是 1,3,7,9）",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-checktab-checks-tables",
        # **第一版是等价变异，两个探针全漏**：把 `if (tp == TTABLE) return;` 改成
        # `if (false) return;` 之后，表会落到最后那行 `check_type(v, TTABLE)`——
        # 而 v **本来就是表**，检查照样通过 ⇒ 行为一个字节都没变。"没人抓到"有
        # 两种含义：网有洞，或者变异是假的。这次是后者（第八批实测）。
        # 现在两处一起改：① 带元表的表不再提前返回；② 让 like_table 为假时**真的**
        # 报错（把 check_type 的目标类型换成这里永远撞不上的 TTHREAD）。合起来的
        # 语义才是"给表也查元方法"，V126j 与 table-plain 的 checktab 族才抓得到。
        patches=[
            ("src/lib/lua.libs.impl.cpp",
             "  const std::uint8_t tp = tt::novariant(v.tt);\n"
             "  if (tp == tt::TTABLE) return;",
             "  const std::uint8_t tp = tt::novariant(v.tt);\n"
             "  if (tp == tt::TTABLE && vm.metatable_of(v) == nullptr)\n"
             "    return;  // NEGCTL: 带元表的表也要凑齐元方法"),
            ("src/lib/lua.libs.impl.cpp",
             "    check_type(vm, v, tt::TTABLE, k, k <= narg);",
             "    check_type(vm, v, tt::TTHREAD, k, k <= narg);  // NEGCTL"),
        ],
        claim="checktab **只对非表生效**（站点 #22，实测：只带 __index 的表调 "
              "insert 不报错）。给表也查元方法就是把 8 个函数的入口全改严了",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-objlen-no-coerce",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (!vm::to_integer_coerce(vm, &vm.s(scratch), &r, vm::kF2Ieq))",
        new="  if (!to_integer_ns(&vm.s(scratch), &r))",
        claim="luaL_len 用的是 tointeger，**含串强转**（lvm.h:61 注释原话；不转的"
              "那支叫 tointegerns）。本批第一版按字面理解用了 ns 版，实测 __len "
              "返回 3 字符串参考给 3、返回 0x10 给 16 —— 只有 __len 返回数字串"
              "那几格会响",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-unpack-stack-check",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (n >= static_cast<std::uint64_t>(std::numeric_limits<int>::max()) ||\n      n + 1 > static_cast<std::uint64_t>(state::kMaxStack - base))",
        new="  if (false)",
        claim="unpack 先查「个数会不会撑爆栈」再动手，报的是 too many results to "
              "unpack（参考 lua_checkstack 失败那一支）。摘掉就变成 ensure 的 "
              "stack overflow，文案不同（官方 sort.lua 断言这句）",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-insert-argcount",
        file="src/lib/lua.libs.impl.cpp",
        old="  } else if (narg == 3) {\n    pos = check_int_at(vm, base, narg, 2);",
        new="  } else if (narg >= 3) {\n    pos = check_int_at(vm, base, narg, 2);",
        claim="insert 按 lua_gettop 判 2/3，四个实参（含显式 nil）报的是 wrong "
              "number of arguments（站点 #6，实测 A10b）",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-geti-no-metamethod",
        file="src/vm/lua.vm.cppm",
        old="  M::finishget(vm, &t, &key, slot);\n}\n/// lua_seti：键已存在就 raw 写",
        new="  set_nil(&vm.s(slot));  // NEGCTL: 库函数不走元方法\n}\n/// lua_seti：键已存在就 raw 写",
        claim="lua_geti 的等价物必须走 __index 链：实测 insert 的移位会把 __index "
              "的值**物化进表**、concat 会读 __index、ipairs(3) 要报错而不是零次循环",
        probes=["table-plain", "vm_tests", "corpus-plain", "name-plain"],
        miss_why={"corpus-plain": "vmdiff 语料不生成「洞 + __index」的调用形状"
                                  "（补它是 vmgen 的活，已记长程计划 §7）"},
    ),
    dict(
        name="table-seti-raw-only",
        file="src/vm/lua.vm.cppm",
        old="      vm.gc_.t_set_existing(obj::gco2t(gc_value(&t)), key, v))\n    return;\n  M::finishset(vm, &t, &key, &v);",
        new="      vm.gc_.t_set_existing(obj::gco2t(gc_value(&t)), key, v))\n    return;\n  vm.gc_.t_set(obj::gco2t(gc_value(&t)), key, v);  // NEGCTL",
        claim="lua_seti 的等价物必须走 __newindex（实测 insert 追加到空表会调 "
              "__newindex，键是方言键 0）",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="tset-empty-slot-is-present",
        file="src/gc/lua.gc.cppm",
        old="        if (is_empty(&slot)) return false;  // 空槽 = 缺席（tagisempty）",
        new="        // NEGCTL: 退回「数组范围内恒存在」",
        claim="**本批挖到的既有偏差**：luaH_fastseti（ltable.h:61）只在 "
              "checknoTM(mt, TM_NEWINDEX) || !tagisempty(tag) 时才直接写。"
              "本侧此前「数组范围内恒存在」，于是「把元素置 nil 再写回来」绕过了 "
              "__newindex（tablediff 用例 45 抓到；影响面是所有 t[k]=v）",
        probes=["table-plain", "vm_tests", "corpus-plain"],
        miss_why={"corpus-plain": "同上：vmdiff 语料不生成带 __newindex 的表"},
    ),
    dict(
        name="tset-deleted-hash-is-present",
        file="src/gc/lua.gc.cppm",
        old="    if (const Value* old = getgeneric(t, key, false);\n        old != nullptr && !is_empty(old)) {",
        new="    if (const Value* old = getgeneric(t, key, false);\n        old != nullptr) {",
        claim="已删除的哈希键（键在、值 empty）**算缺席**：finishnodeset 判的是 "
              "!ttisnil(slot)，而 LUA_VEMPTY 是 nil 的变体 => 写回要走 __newindex",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="new-table-hint-zero",
        file="src/gc/lua.gc.cppm",
        old="    t->lenhint = asize / 2u;",
        new="    t->lenhint = 0;",
        claim="**M1 起就存在的偏差**：参考的 hint 由 luaH_resize 设成 asize/2"
              "（ltable.c:742），本侧 new_table 是 new+resize 融合却漏了这一行。"
              "后果是可观察的：#{1,nil,nil,4,5,6,7,8} 参考 8、漏时 1（border 不是"
              "最大键，是搜索算法的输出）。orderdiff 的带洞表用例没覆盖「洞在上半"
              "区」这种形状，所以它一直绿着",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="hash-size-gate-19",
        file="src/gc/lua.gc.cppm",
        old="  static constexpr std::uint32_t kMaxHBits = 30;",
        new="  static constexpr std::uint32_t kMaxHBits = 19;",
        no_template="同 chunk-id-string-keeps-46：`static constexpr` 无法被运行期开关驱动。",
        claim="哈希部分的容量闸门 MAXHBITS（ltable.c:91）决定 table overflow。"
              "改小之后合法容量也报错——官方 sort.lua:41 断言的就是这条边界",
        probes=["table-plain", "vm_tests"],
    ),
    dict(
        name="table-scratch-no-top",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (vm_.top() < from + n) vm_.top() = from + n;",
        new="    // NEGCTL: 不抬 top（临时槽只活在 C++ 里）",
        claim="Scratch 抬 top = 把临时槽挂上根（AGENTS 4.3）。insert 的移位会把 "
              "__index 现造的新串放在临时槽里，再交给 t_set（可能 rehash => 分配 "
              "=> GC）=> 不抬 top 就是 UAF，且**值层面也会变**：原子阶段会把 top "
              "以上的槽清成 nil（state.cppm:684），于是表里出现 nil",
        # **第八批实测：现有探针形态全都进不了这个窗口**，两条探针（--gc-stress
        # 压力档 + 四档内存帽）在摘掉机制后依然全绿。查到的因果链：
        #   1. 本侧的 GC **不挂分配点**（gc.cppm:289 明写"分配路径不触发 GC 步进"），
        #      而 C 函数体内没有 VM 指令边界 ⇒ 库函数执行期间唯一能让 GC 动的东西
        #      是**分配失败后的紧急回收**；
        #   2. --gc-stress 推的是 Lua 指令边界上的步，压根不进这个窗口；
        #   3. --max-mem 的帽按 Collector 的记账算，实测（41B/4KB 两版语料 ×
        #      3000..40000 八档）紧急回收要么没落在那次 rehash 上，要么紧到整个
        #      程序直接 OOM——**没有一档能稳定落在窗口里**。
        # 所以这条不是"网有洞"，是"缺一件工具"：要一条**第 N 次分配必失败**的
        # 确定性探针（vm_tests 里 set_allocator 数着次数返 nullptr）。已记
        # 长程计划 §7 债-6b。机制本身**保留**：它保证的是局部不变式，
        # 而紧急回收这条路确实存在（memcap.py 整张网就是为它建的）。
        uncatchable="缺'第 N 次分配必失败'的确定性探针（长程计划 §7 债-6b）",
        probes=[],
    ),
    # ---- M6 第七批：报错消息里的函数名（luaL_argerror 那条解析链）----
    # 这一组的判据全是**消息文本**，namediff 是唯一逐字节比消息的网；vm_tests 的
    # V125 矩阵是第二道（它跑得快，挂在几条最承重的上面）。
    dict(
        name="argerr-from-codesite",
        file="src/vm/lua.vm.cppm",
        old="  const char* kind = ltm::getfuncname(vm, &code_name);",
        new="  const char* kind = nullptr;  // NEGCTL: 不回溯调用者字节码\n"
            "  (void)code_name;",
        claim="getfuncname 这一步是名字解析的主路：摘掉后 `string.rep(...)` 不再报 "
              "'rep'、`local q = string.rep; q(...)` 不再报 'q'，全部退回 loaded "
              "搜索或 '?'（本批之前的行为就是'一律打注册名'，那条偏差正在这上面）",
        probes=["name-plain", "vm_tests"],
    ),
    dict(
        name="gsearch-depth",
        file="src/vm/lua.vm.cppm",
        old="  if (!find_field(vm, f, vm.loaded, 2, out)) return false;",
        new="  if (!find_field(vm, f, vm.loaded, 1, out)) return false;  // NEGCTL",
        claim="pushglobalfuncname 的搜索深度是 **2**（loaded → 库表 → 函数）。"
              "只搜一层 ⇒ `pcall(string.rep, ...)` 报 '?' 而不是 'string.rep'",
        probes=["name-plain"],
    ),
    dict(
        name="gsearch-gname-strip",
        file="src/vm/lua.vm.cppm",
        old='  if (out.rfind("_G.", 0) == 0) out = out.substr(3);',
        new="  // NEGCTL: 不剥 _G. 前缀（参考 strncmp(name, \"_G.\", 3) 那一手）",
        claim="参考对 `_G.` 开头的名字剥掉前缀（lauxlib.c:79），所以 "
              "`pcall(getmetatable, ...)` 报 'getmetatable'。不剥就成 '_G.getmetatable'",
        probes=["name-plain"],
    ),
    dict(
        name="loaded-no-g",
        file="src/lib/lua.libs.impl.cpp",
        old="    vm.gc_.t_set(vm.loaded, k, v);\n    set_str(vm, &k, \"_VERSION\");",
        new="    set_str(vm, &k, \"_VERSION\");  // NEGCTL: loaded 里不登记 _G",
        claim="loaded[\"_G\"] = 全局表本身（参考 luaL_requiref 开 base 库那一步）。"
              "少了它，base 库函数在 pushglobalfuncname 眼里就没有名字 ⇒ '?'",
        probes=["name-plain"],
    ),
    dict(
        name="argerr-method-argdec",
        file="src/vm/lua.vm.cppm",
        old="      arg--;  // self 不计数",
        new="      // NEGCTL: 冒号调用也照原样数参数",
        claim="冒号调用时 self 不计数：`(\"x\"):rep(\"3x\")` 参考报 **#1**，"
              "不减就报 #2",
        probes=["name-plain", "vm_tests"],
    ),
    dict(
        name="argerr-badself-wording",
        file="src/vm/lua.vm.cppm",
        old="      if (arg == 0)",
        new="      if (false)  // NEGCTL: 不再走 calling ... on bad self 文案",
        claim="self 本身出错时文案换成 `calling 'X' on bad self (...)`"
              "（lauxlib.c:184，实测；官方 errors.lua 断言 'bad self'）",
        probes=["name-plain", "vm_tests"],
    ),
    dict(
        name="argerr-extraargs",
        file="src/vm/lua.vm.cppm",
        old="  const int extraargs = vm.cis().back().nccmt;",
        new="  const int extraargs = 0;  // NEGCTL: 不记 __call 穿透计数",
        claim="穿过 __call 转发的实参要报 `bad extra argument #N`，且常规参数的"
              "编号要先减掉这些 extra（实测 `setmetatable({}, {__call = string.rep})("
              "\"x\",\"3x\")`；官方 errors.lua 的 __call 链一节专测）",
        probes=["name-plain", "vm_tests"],
    ),
    dict(
        name="ccmt-limit-20",
        file="src/vm/lua.vm.cppm",
        old="    if (tries + nccmt0 >= 15) vm.error(\"'__call' chain too long\");",
        new="    if (tries + nccmt0 >= 20) vm.error(\"'__call' chain too long\");  // NEGCTL",
        claim="MAX_CCMT 的字段只有 4 位（lstate.h `0xfu << CIST_CCMT`）⇒ 上限 **15**。"
              "写 20 时 16..20 层两侧行为不同（实测两侧同点：14 层可调用、15 层报错）",
        probes=["name-plain", "vm_tests"],
    ),
    dict(
        name="funcname-tforcall",
        file="src/ltm/lua.ltm.cppm",
        old="""    case proto::OP_TFORCALL: {  // 泛型 for 的迭代器
      static const std::string kForIterator = "for iterator";
      *name = &kForIterator;
      return "for iterator";
    }""",
        new="    // NEGCTL: 少了 for 迭代器这一格",
        no_template="区域以 `case proto::OP_TFORCALL: {` 开头：把 case 标签包进 `{}` 是非法 C++。",
        claim="泛型 for 的迭代器报错，名字来自 **TFORCALL** 而不是寄存器："
              "`for k in pairs(3) do end` 参考报 `bad argument #1 to 'for iterator'`",
        probes=["name-plain", "vm_tests"],
    ),
    dict(
        name="funcname-metamethod",
        file="src/ltm/lua.ltm.cppm",
        old='  *name = tmname_short(tm);\n  return "metamethod";',
        new="  return nullptr;  // NEGCTL: 元方法调用报不出名字",
        claim="经元方法调用时名字是**去掉 __ 的元方法名**（参考 tmname[tm] + 2）："
              "`-a`/`#a`/`a .. b`/`a // 2` 分别报 'unm'/'len'/'concat'/'idiv'",
        probes=["name-plain", "vm_tests"],
    ),
    dict(
        name="callerror-varinfo-only",
        file="src/ltm/lua.ltm.cppm",
        old="  if (!vm.cis().empty()) {\n    if (const char* kind = funcname_fromcall(vm.cis().back(), &name);",
        new="  if (false) {  // NEGCTL: 退回只看 varinfo\n    if (const char* kind = funcname_fromcall(vm.cis().back(), &name);",
        claim="luaG_callerror 先按'**怎么调的**'找名字（funcnamefromcall 看当前帧"
              "当前指令），找不到才 varinfo。少了前半段，`for k in nil do end` 的"
              "`(for iterator 'for iterator')` 整段括号都没了（实测）",
        probes=["name-plain", "vm_tests"],
    ),
    dict(
        name="got-text-ignores-absent",
        # **两个重载都要摘**：机制"缺席 ⇒ no value"现在同时存在于收标签的
        # got_text 与收 Value 的 got_text 里（ADR 之外的本次改动），只摘一处
        # 另一处还在兜，探针不会响 ⇒ 等价变异（假对照，AGENTS §5 债-6d）。
        # 两条 old 的正文一模一样，所以各带上**函数签名行**来消歧（预检按
        # "恰好一次"判，不带签名就是 0 次或 2 次）。
        patches=[
            ("src/vm/lua.vm.cppm",
             "inline std::string got_text(std::uint8_t tt, bool present) {\n"
             '  if (!present) return "no value";',
             "inline std::string got_text(std::uint8_t tt, bool present) {\n"
             "  // NEGCTL: 缺席不当 no value"),
            ("src/vm/lua.vm.cppm",
             "inline std::string got_text(VM& vm, const Value& v, bool present) {\n"
             '  if (!present) return "no value";',
             "inline std::string got_text(VM& vm, const Value& v, bool present) {\n"
             "  // NEGCTL: 缺席不当 no value"),
        ],
        claim="缺席实参在参考里是 LUA_TNONE ⇒ 文案 'X expected, got **no value**'。"
              "本侧此前一律先报 'value expected'，于是 `string.find(\"abc\")` 的"
              "消息与参数号双双走偏（第七批实测矩阵）",
        probes=["name-plain", "vm_tests"],
    ),
    # （第七批的 ipairs-no-geti 已删：它锚的那段手抄 geti 在第八批收口成
    #  vm::geti，覆盖面由 table-geti-no-metamethod 接手。）
    dict(
        name="no-error-object",
        file="src/state/lua.state.cppm",
        old="    if (is_nil(&obj)) obj = no_error_object();",
        new="    // NEGCTL: 去掉 nil 错误对象的兜底串",
        claim="luaG_errormsg（ldebug.c:849）：错误对象是 nil 就换成 "
              "\"<no error object>\"（实测 `error()`、`error(nil)`、msgh 返回 nil "
              "三种情形都是它；官方 errors.lua 直接断言这句）",
        probes=["name-plain", "vm_tests"],
    ),
    dict(
        name="load-k-barrier",
        file="src/load/lua.load.cppm",
        old="""    if (v.is_collectable())
      g.barrier_gc(reinterpret_cast<GCObject*>(rp),
                   reinterpret_cast<GCObject*>(gc_value(&v)));""",
        new="    // NEGCTL: 摘掉「常量写进 RProto::k」的写屏障",
        claim="加载期把常量写进 proto 常量表的前向屏障（参考 lundump.c:160-176 / "
              "lparser.c:780 每个常量一道 objbarrier）。缺了它：分代 minor 落在"
              "「父 proto 已老、常量未生」的窗口里，串被收掉，运行期读已释放内存",
        # 曾经也挂过 math-gen，**实测抓不到**（mathdiff 的语料规模不够大，加载期
        # 分配跨不过分代 minor 的阈值；matchdiff 的大常量表才够）。留一个抓不到
        # 东西的探针等于给自己造假信心，删。
        probes=["match-gen"],
    ),
    dict(
        name="load-p-barrier",
        file="src/load/lua.load.cppm",
        old="""    g.barrier_gc(reinterpret_cast<GCObject*>(rp),
                 reinterpret_cast<GCObject*>(const_cast<RProto*>(child)));""",
        new="    // NEGCTL: 摘掉「子 proto 挂进父表」的写屏障",
        claim="加载期把子 proto 挂进 RProto::p 的前向屏障（参考 lundump.c:256）。"
              "缺了它：老父 proto 指着新子 proto，minor 直接收掉子 proto，"
              "下一个兄弟 load 时遍历父表读已释放内存。"
              "**插桩档实测 matchdiff 也会响**（asan 的 UAF 落在 state 的 proto "
              "遍历上）——旧登记说'语料兄弟函数太少抓不到'是**常规构建的窗口**；"
              "插桩构建的代码形状把窗口拉长了。所以盲区登记撤掉，两条探针都算数。",
        probes=["sib-proto", "match-gen"],
    ),
    dict(
        name="cap-position-plus1",
        file="src/str/lua.str.cppm",
        old="    return {true, ms.capture[i].init - ms.src_init(), 0};",
        new="    return {true, ms.capture[i].init - ms.src_init() + 1, 0};  // NEGCTL",
        claim="ADR-0009 站点 #718：位置捕获 `()` 是 0-based 偏移（参考的 +1 必须去）。"
              "改回 +1 就是方言偏差，matchdiff 的位置捕获字段必须报差异",
        probes=["match-plain"],
    ),
    dict(
        name="find-start-plus1",
        file="src/str/lua.str.cppm",
        old="      out.start = s1 - ms.src_init();",
        new="      out.start = s1 - ms.src_init() + 1;  // NEGCTL",
        claim="ADR-0009 站点 #814：find 模式路径的起点去 +1（半开区间左端）。"
              "留着 +1 就等于把 find 退回 1-based",
        probes=["match-plain"],
    ),
    dict(
        name="metatable-barrier",
        file="src/gc/lua.gc.cppm",
        old="      barrier_gc(obj2gco(t), obj2gco(mt));",
        new="    // NEGCTL: 摘掉元表前向屏障",
        claim="set_metatable 的前向屏障：黑表挂白元表不补标 → 元表被回收",
        probes=["bar3-inv", "gc_tests"],
        miss_why={
            "bar3-inv": "实测不响（两档都是退出 0）。`setmt` 确实走 `set_metatable`，"
                        "所以不是没打到被测函数；是这个形状在当前 GC 参数下不再产生"
                        "可观测违规。**根因未查**，与 bar4/bar5 同批报名（见 "
                        "hash-value-barrier 的 miss_why）。真网是 gc_tests 的 "
                        "T31d/T31e。",
        },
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
        # 真网是 gc_tests 的 T31f（从收集器产品入口 t_set 打）。bar4-inv 报名为
        # **结构上响不了**：见 miss_why。
        probes=["gc_tests", "bar4-inv"],
        miss_why={
            "bar4-inv": "**这条探针结构上不可能响**（实测：摘掉屏障后退出 0，"
                        "源码档与插桩档都不响）。`--gc-stress` 在每个指令边界推进一步，"
                        "而新建的白值在存进表之前至少有一个边界躺在被扫的槽里 ⇒ 当场被标。"
                        "更糟的是锚点只在**新键**路径（lua.gc.cppm:459），语料 "
                        "`o.k = v` 的键恒定 ⇒ 只有第 0 轮走那条路，那时 t 还是白的。"
                        "（AGENTS §4.1 的镜像：压力档既掩盖 bug，也造不出 bug）",
        },
    ),
    dict(
        name="hash-key-barrier",
        file="src/gc/lua.gc.cppm",
        old="    barrier_back(obj2gco(t), &key);  // C: luaC_barrierback(t, key)",
        new="    // NEGCTL: 摘掉哈希键后向屏障",
        claim="newkey 的 luaC_barrierback(t, key)：黑表收白键不重访 → 键被回收，"
              "表里留下死键",
        # 真网是 gc_tests 的 T31g。键与值是两条不同的代码路（1316 vs 459），
        # 摘一条另一条照旧 ⇒ 必须各钉一格，否则"哈希屏障有网"是假的覆盖。
        probes=["gc_tests", "bar5-inv"],
        miss_why={
            "bar5-inv": "同 bar4-inv：`--gc-stress` 下白键在入表前就被扫到 ⇒ 结构上"
                        "响不了（实测两档都不响）。这条与值那半边是**同一个根**，"
                        "不是两个独立的探针缺陷。",
        },
    ),
    dict(
        name="upval-unlink",
        file="src/state/lua.state.cppm",
        old="      if (uv->is_open() && uv->owner != nullptr) {",
        new="      if (false && uv->is_open() && uv->owner != nullptr) {",
        claim="开态上值释放时摘链（luaF_unlinkupval）：M5b-2a 的真 bug，"
              "值比对单测零抓到——判据是 asan。**语料不是判据**：4000 例里"
              "121 例命中是概率事件，改成规则语料后两个 vmdiff 探针已经抓不到"
              "（实测，只报'弱探针'）；确定性形状见 upval_unlink.lua："
              "闭包丢弃 ⇒ 上值只被挂起的协程持有 ⇒ 两者一起进垃圾 ⇒ 逆创建序"
              "先释放上值，线程析构里 do_close_upvals 读悬垂指针。",
        probes=["upval-unlink-asan"],
    ),
    dict(
        name="stress-topraise",
        file="src/vm/lua.vm.cppm",
        old="  if (saved < frame_top) vm.top() = frame_top;",
        new="  // NEGCTL: 不抬 top",
        claim="推进 GC 前把 top 抬到 ci->top（ldo.c:455）：不抬则 traverse_thread "
              "把活局部清成 nil",
        probes=["corpus-stress"],
    ),
    # ---------------- 缺口 ②：加载期 GC 安全点 + 锚点 ----------------
    dict(
        name="load-anchor-proto",
        file="src/load/lua.load.cppm",
        old="  g.anchor_obj(reinterpret_cast<GCObject*>(rp));  // 锚：此刻只活在 C++ 局部里",
        new="  // NEGCTL: 摘掉 RProto 锚",
        claim="正在构造的 RProto 上锚：intern 常量时的紧急回收会把它 sweep 掉，"
              "回头 rp->k.push_back 读已释放内存（缺口 ④ 报的那个 heap-use-after-free）",
        probes=["load-stress"],
    ),
    dict(
        name="load-anchor-closure",
        file="src/load/lua.load.cppm",
        old="  g.anchor_obj(reinterpret_cast<GCObject*>(cl));\n",
        new="  // NEGCTL: 摘掉主闭包锚\n",
        claim="主闭包上锚：new_upval 那次分配触发的紧急回收会把只活在局部里的"
              "闭包收掉（load.cppm:63 那一格）",
        probes=["load-stress"],
    ),
    dict(
        name="ltm-anchor",
        file="src/ltm/lua.ltm.cppm",
        old="  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(sm));",
        new="  // NEGCTL: 摘掉字符串元表锚",
        claim="字符串元表 sm 上锚：参考不给它设锚是因为 lua_createtable 一建好就"
              "压在 Lua 栈上；本侧建表返回裸指针，同一格窗口得靠锚点表盖",
        probes=["load-stress"],
    ),
    dict(
        name="colib-anchor",
        file="src/vm/lua.vm.cppm",
        old="  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));",
        new="  // NEGCTL: 摘掉 coroutine 库表锚",
        claim="库表在挂进 globals 之前只活在 C++ 局部里，中间每个 reg() 都 intern",
        probes=["load-stress"],
    ),
    dict(
        name="wrap-anchor",
        file="src/vm/lua.vm.cppm",
        old="  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(c));\n  c->body = vm.s(base);",
        new="  c->body = vm.s(base);",
        claim="coroutine.wrap：new_c_closure 那次分配一旦走进紧急回收，只活在"
              "C++ 局部里的协程就被收掉（参考靠 lua_newthread 返回值压栈锚住）",
        probes=["cap-wrap"],
    ),
    dict(
        name="emergency-topraise",
        file="src/gc/lua.gc.cppm",
        old="        Emergency_roots guard{*this};",
        new="        // NEGCTL: 紧急回收前不抬根",
        no_template="RAII 守卫声明（`Emergency_roots guard{*this};`）：包进 `{}` 会在块尾析构，「抬根直到函数结束」这个机制被静默改掉。表达式层面无解。",
        claim="紧急回收前把 top 抬到本帧帧顶：OP_CLOSURE 把新闭包写在 top 之上的"
              "槽里，随后 find_upval 分配失败 → 回收把它 sweep → ncl->upvals[i] UAF",
        probes=["cap-closure"],
    ),
    dict(
        name="anchor-temp-root",
        file="src/gc/lua.gc.cppm",
        old="    temp_anchor_.push_back(o);\n    try {",
        new="    try {",
        claim="上锚那一步自己的临时根（参考 luaD_anchorobj 先压栈那句）："
              "t_set 插新键会 rehash → 再分配 → 紧急回收，那一刻对象还没进锚点表",
        probes=["gc_tests-anchor"],
    ),
    dict(
        name="strongtable-clearkey",
        file="src/gc/lua.gc.cppm",
        old="      if (n->value_empty())\n        clear_key(n);  // 删除残骸：键转死键，不再钉住对象（不断链）\n"
            "      else {\n        mark_key(n);\n        mark_value(&n->value);\n      }",
        new="      mark_key(n);\n      mark_value(&n->value);",
        claim="强表遍历对空槽清死键（traversestrongtable）：少了它，解锚等于没解"
              "（锚点表变只进不出的池子），且 `t[k]=nil` 后 k 永远回收不掉——"
              "后者本身就是与参考的行为偏差",
        probes=["gc_tests-anchor"],
    ),
    # ---------------- M5b-3：__gc 终结器 + 分代模式根集 ----------------
    dict(
        name="gen-sweep2old-thread",
        file="src/gc/lua.gc.cppm",
        old="        if (curr->tt == tt::VTHREAD) {\n"
            "          // 线程必须被看着：linkgclist(th, grayagain)（lgc.c:1147-1150）\n"
            "          link_list(curr, &grayagain_);\n"
            "        } else if (curr->tt == tt::VUPVAL && ext_.upval_open(curr)) {\n"
            "          set2gray(curr);  // 开态上值恒灰（它没有 gclist，靠所属线程遍历）\n"
            "        } else {\n"
            "          nw2black(curr);\n"
            "        }",
        new="        nw2black(curr);  // NEGCTL: 线程/开态上值也一律涂黑",
        claim="进分代时线程不许涂黑（lgc.c:1147）：一黑 traversethread 就再也不跑，"
              "**主栈从此不是根**，只被局部变量引用的对象下一次 minor 直接消失。"
              "M5b-2a 挂上协程之后就一直错，八张网零响应（vmdiff 从不切模式）",
        probes=["vm_tests-gen", "gen-corpus"],
    ),
    dict(
        name="gen-correctgraylist-thread",
        file="src/gc/lua.gc.cppm",
        old="      if (curr->tt == tt::VTHREAD) {  // 线程留在链上，下轮继续看\n"
            "        p = next;\n"
            "        continue;\n"
            "      }",
        new="      // NEGCTL: 线程也当普通老对象处理",
        claim="minor 收尾时非白线程留在 grayagain（lgc.c:1238 的 goto remain）："
              "漏了它，一轮 minor 之后线程就被涂黑摘链，和 sweep2old 那个漏同源",
        probes=["vm_tests-gen", "gen-corpus"],
    ),
    dict(
        name="gc-callgc-hook",
        file="src/gc/lua.gc.cppm",
        old="      callgc_fn_(*this, o);",
        new="      // NEGCTL: 只流转队列，不调 __gc",
        claim="终结器队列流转全真、但不调 Lua 闭包——这正是 M1c 的 mock 形态。"
              "摘掉它，对象照样死、内存照样回收，**只有 __gc 的副作用没了**："
              "值比对的测试如果只数存活对象，一个都不会挂",
        probes=["vm_tests-gen"],
    ),
    dict(
        name="gc-noyield-guard",
        file="src/vm/lua.vm.cppm",
        old="  state::VM::NoYieldGuard no_yield{*vm};",
        new="  // NEGCTL: __gc 里允许 yield",
        no_template="RAII 守卫声明（`state::VM::NoYieldGuard no_yield{*vm};`）：同上。",
        claim="__gc 走 luaD_callnoyield：少了守卫，协程里的 __gc 一 yield 就会"
              "把挂起点开在回收流程中间（参考报 'across a C-call boundary'，"
              "且 isyieldable 同步变 false——两条消息不一样，别合）",
        probes=["vm_tests-gen"],
    ),
    dict(
        name="gc-checkfinalizer-hook",
        file="src/vm/lua.vm.cppm",
        old="  vm.gc_.set_checkfinalizer_fn(&fin::check_finalizer);",
        new="  // NEGCTL: setmetatable 不再检查 __gc",
        claim="lua_setmetatable 里的 luaC_checkfinalizer 那一手：不检查，对象就"
              "永远不进 finobj 链，__gc 一次都不跑",
        probes=["vm_tests-gen"],
    ),
    # ================= M6 波 3：load / loadfile / dofile / string.dump =================
    # 这一族的判据主要来自 basediff 的 89 格（`base-plain`）与 vm_tests 的 V134 那批。
    # 两条刻意的设计：
    #   * **EOF 语义的变异不许死循环**：语料里 reader 都写成"再多跳一次就返回表
    #     （坏类型 ⇒ 有消息、会终止）"，所以摘掉 nil/空串判据是**换一条消息**而不是
    #     挂 1800s 超时（basegen 的 rd-nil-eof / rd-empty-eof 注释）。
    #   * `dump-accepts-c-function` 会**当场踩内存**（拿 C 闭包的字段当 RProto 用）：
    #     判据是 asan/段错误，不是消息——AGENTS §4.2 那条"值比对对 UAF 天生失明"
    #     在这里是反过来用（崩得响正是我们要的）。
    dict(
        name="load-mode-check-gone",
        file="src/load/lua.load.cppm",
        old="  if (std::strchr(m, binary ? 'b' : 't') == nullptr) {",
        new="  if (false) {  // NEGCTL: mode 一律放行",
        claim="checkmode（ldo.c:1116）的判据是 strchr(mode,'b'/'t')：不匹配就抛 "
              "\"attempt to load a text/binary chunk (mode is 'X')\"。摘掉之后 "
              "load(s,nil,\"b\") 会**成功返回函数**，md-b/md-x/md-empty/md-T 全塌",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="load-mode-empty-as-absent",
        file="src/load/lua.load.cppm",
        old="  const char* const m = mode != nullptr ? mode : \"bt\";",
        new="  const char* const m = (mode != nullptr && *mode != '\\0') ? mode : \"bt\";  // NEGCTL",
        claim="参考只在 mode **为 NULL** 时兜 \"bt\"（ldo.c:1132）；空串是用户显式给的，"
              "strchr(\"\",'t') 为空 ⇒ 必报 \"(mode is '')\"（实测）。把空串也当缺席，"
              "md-empty 那格就从报错变成放行——与\"缺席\"混掉是这类接缝最容易犯的错",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="load-binary-full-signature",
        file="src/load/lua.load.cppm",
        old="  const bool binary = !src.empty() && src[0] == '\\x1b';",
        new="  const bool binary = src.starts_with(std::string_view(\"\\x1bLua\"));  // NEGCTL",
        claim="f_parser 判的是 `c == LUA_SIGNATURE[0]`，**只看首字节**（实测 "
              "load(\"\\027x\",\"c\") 走 undump 报 truncated chunk）。判四字节签名会把"
              "两字节的输入当文本，消息从 bad binary format 变成 unexpected symbol",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="load-sheb-keeps-newline",
        file="src/load/lua.load.cppm",
        old="    src.erase(0, 1);",
        new="    // NEGCTL: 不撤那个换行",
        claim="luaL_loadfilex 在\"shebang 之后紧跟二进制签名\"时把补行号用的 '\\n' "
              "撤掉（lauxlib.c:841 的 lf.n = 0），否则签名不在首字节、走不到 undump。"
              "官方 files.lua 的 \"loading binary file with initial comment\" 测的就是"
              "这一支；摘掉之后 fl-sheb-fakebin 从 bad binary format 变成语法错",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="load-chunkname-nul-not-cut",
        file="src/load/lua.load.cppm",
        old="  const std::size_t z = chunkname.find('\\0');",
        new="  const std::size_t z = std::string::npos;  // NEGCTL: 名字不截",
        claim="参考的 chunkname 走 C 串 API（lua_load 的 luaS_new、loadfilex 的 \"%s\"）"
              "⇒ 名字里带 NUL 时后面全丢，而源文本不丢（loadbufferx 是 luaS_newlstr）。"
              "实测参考的 source 长度是 1、short_src 是 [string \"a\"]。"
              "**只有 dbgdiff 看得见它**（short_src 是 getinfo 的面），所以两条探针都挂",
        probes=["dbg-plain", "base-plain", "vm_tests"],
    ),
    dict(
        name="load-file-chunkname-no-at",
        file="src/load/lua.load.cppm",
        # 锚点**只到参数名，不含尾部参数**：这一串签名一天里长了两次
        # （default_strict、predeclared），锚到行尾就得每次跟着改（两次都是
        # 静态预检当场报的——机制是对的，但锚点选得太脆）。短锚点仍然唯一
        # （实测 count==1），且不受"往后追加参数"影响。
        old="\"@\" + path, mode,",
        new="path, mode,  // NEGCTL: 少 @ 前缀",
        claim="luaL_loadfilex 推的是 lua_pushfstring(\"@%s\", filename)。少了 '@'，"
              "luaO_chunkid 就走\"字符串源\"那一支 ⇒ 文件里的语法错从 "
              "\"path.lua:0: unexpected symbol\" 变成 \"[string \\\"path.lua\\\"]:0: ...\"",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="load-stdin-chunkname-plain",
        file="src/load/lua.load.cppm",
        # **注释必须用 /* */ 不能用 //**：锚点不到行尾时，`//` 会把同一行剩下的
        # 实参一起吞掉（实测：`mode, // NEGCTL` 吞掉了后面的
        # `/*file_semantics=*/true,`，于是 err 被当 bool 传进去，构建失败）。
        # 构建失败是**假对照**，比记成盲区更糟（AGENTS §5 债-6e）。
        old="\"=stdin\", mode,",
        new="\"stdin\", mode, /* NEGCTL: 少 = 前缀 */",
        claim="参考读 stdin 时 chunkname 是 \"=stdin\"（lauxlib.c:829）。'=' 是\"字面名\""
              "前缀，渲染成 stdin；丢了它就被当字符串源渲染成 [string \"stdin\"]。"
              "判据是 fl-stdin-source 那格（getinfo 的 source 字段）。"
              "**锚点必须是整行**：只写前缀的话，行尾剩下的实参会被新加的 // 注释吃掉"
              "（本条第一版就编不过 ⇒ 记成假对照）",
        probes=["base-plain"],
    ),
    dict(
        name="get-mode-B-accepted",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (m.find('B') != std::string::npos) argerr(vm, k, \"invalid mode\");",
        new="  // NEGCTL: 不拒大写 B",
        claim="getMode（lbaselib.c:343）把含 'B' 的 mode 判成 bad argument（参考注释 "
              "\"Lua code cannot use fixed buffers\"）。摘掉之后 'B' 会一路走到 "
              "load_chunk——本侧没有 fixed-buffer 那一支，于是**静默按非 fixed 加载**，"
              "两侧行为分叉（实测参考报 bad argument #3 to 'load'）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="load-env-by-nil-not-presence",
        file="src/lib/lua.libs.impl.cpp",
        old="  const int envk = narg >= 4 ? 4 : 0;",
        new="  const int envk = (narg >= 4 && !is_nil(&vm.s(base + 3))) ? 4 : 0;  // NEGCTL",
        claim="参考判的是 `!lua_isnone(L, 4)`（**在场**），不是\"非 nil\"。官方 "
              "files.lua:617 断言 `loadfile(f,'t',nil)` 得到的函数调用后返回 nil"
              "（_ENV 被装成了 nil）；按 nil 判就把 present-nil 当成没传，"
              "_ENV 留在全局表上，ev-nil-present / V134f 当场翻脸",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="load-aux-skips-env",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (envk != 0) {\n    Upvalue_ref ur;",
        new="  if (false) {  // NEGCTL: 不装 env\n    Upvalue_ref ur;",
        claim="load_aux 的 env 分支把实参装进 chunk 的第 1 个上值（参考系），"
              "等价于给被加载代码换 _ENV。摘掉之后 ev-table"
              "（load(\"return _MY\",...,{_MY=5})()）从 5 变成 nil",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="load-fail-returns-false",
        file="src/lib/lua.libs.impl.cpp",
        old="  set_nil(&vm.s(base));\n  vm.s(base + 1) = m;\n  return 2;",
        new="  set_bool(&vm.s(base), false);  // NEGCTL: 5.4 的 pushfail\n  vm.s(base + 1) = m;\n  return 2;",
        claim="5.5 的 luaL_pushfail 在**没定义** LUA_FAILISFALSE 时就是 pushnil"
              "（lauxlib.h:171-175）。返回 false 会让 `local f, e = load(...)` 的 "
              "`if not f` 照旧成立（假值），但 `type(f)`/`tostring(f)` 与"
              "`f == nil` 全变——basediff 的 res2 打的就是 type，V134m 也钉着",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="reader-nil-not-eof",
        file="src/lib/lua.libs.impl.cpp",
        old="      if (is_nil(&v)) break;  // nil ⇒ EOF",
        new="      // NEGCTL: nil 不算 EOF",
        claim="generic_reader 里 nil 是唯一\"正常结束\"的信号。摘掉之后语料的第三跳"
              "（返回表）会走到坏类型分支 ⇒ 消息从\"加载成功\"变成 \"reader function "
              "must return a string\"。**语料刻意写成会终止的形状**，不然这条是死循环",
        probes=["base-plain"],
    ),
    dict(
        name="reader-empty-not-eof",
        file="src/lib/lua.libs.impl.cpp",
        old="      if (piece.empty()) break;  // 空串 ⇒ size==0 ⇒ luaZ_fill 当 EOF（实测）",
        new="      // NEGCTL: 空串继续读",
        claim="luaZ_fill 判的是 `buff == NULL || size == 0` ⇒ **返回空串等于 EOF**"
              "（实测：reader 第一跳给 \"\" 时后面那串 \"return 7\" 根本不会被读）。"
              "摘掉之后 chunk 从空变成 \"return 7\"，rd-empty-eof 从\"无返回值\"变\"7\"",
        probes=["base-plain"],
    ),
    dict(
        name="reader-num-rejected",
        file="src/lib/lua.libs.impl.cpp",
        old="      if (!(is_string(&v) || is_number(&v))) {",
        new="      if (!is_string(&v)) {  // NEGCTL: 退回 5.4 的 lua_isstring",
        claim="**5.5 的 lua_isstring 是 `ttisstring(o) || cvt2str(o)`**（lapi.c:314，"
              "5.4 是只判 LUA_TSTRING 的宏）⇒ reader 返回数字**不报错**，按 "
              "lua_tolstring 转串拼进输入。实测参考把 12 与 \"return 3\" 拼成 "
              "\"12return 3\" 报 malformed number near '12r'；退回 5.4 判据会得到 "
              "\"reader function must return a string\"",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="reader-error-propagates",
        file="src/lib/lua.libs.impl.cpp",
        old="        return load_fail_value(vm, base, e);",
        new="        vm.raise_value(e);  // NEGCTL: 让 reader 的错误抛出去",
        claim="lua_load 把整个解析放在保护里 ⇒ reader 里 error() **变成 load 的失败**"
              "而不是抛出（实测 load(function() error({code=1}) end) 返回 "
              "(nil, 那个表)，pcall 的 ok 是 true）。改成抛出之后 rd-err-string/"
              "rd-err-table 两格立刻分叉（而且调用方的 pcall 语义都变了）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="reader-badtype-no-prefix",
        file="src/lib/lua.libs.impl.cpp",
        old="                       vm.pos_prefix(1) + \"reader function must return a string\");",
        new="                       \"reader function must return a string\");  // NEGCTL",
        claim="参考在 generic_reader 里用 luaL_error ⇒ 消息带 luaL_where(1) 前缀，"
              "而 level 1 是\"reader 的上一格\"= **调 load 的那一行**（实测直接调得到 "
              "\"m1.lua:2: ...\"，套在 pcall 里则没有前缀）。本侧 pos_prefix(1) 在 "
              "c_load 里取的就是\"load 的调用点\"，同一格；调用点是 C 函数时两侧都空",
        probes=["base-plain", "vm_tests"],
        # base-plain **结构上看不见这条**：语料的 pos() 会把消息里的 `:行号: ` 剥成
        # `:L: `（位置参数是方言映射面，网里不表达），而这条机制恰恰就是那个前缀。
        # 判据只能是钉了字面量的单测（V134e 写死 "vmtest:0: reader function ..."）。
        miss_why={"base-plain":
                  "basediff 刻意剥位置前缀（方言 0-based 的映射面），而这条机制就是"
                  "前缀本身 ⇒ 结构上看不见；由 vm_tests 的 V134e 用字面量钉死"},
    ),
    dict(
        name="dofile-error-returned-not-raised",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (slot < 0) vm.error_plain(err);  // lua_error：不是 (nil, msg)，是抛",
        new="  if (slot < 0) return load_fail(vm, base, err);  // NEGCTL",
        claim="luaB_dofile 的加载失败是 `return lua_error(L)`（**抛**），所以 "
              "dofile(\"nope\") 直接终止当前 chunk；改成返回 (nil,msg) 之后 "
              "pcall(dofile,...) 的 ok 从 false 变 true，df-err/df-missing/V134i 全塌",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="dofile-results-not-moved",
        file="src/lib/lua.libs.impl.cpp",
        old="  for (int i = 0; i < n; i++) vm.s(base + i) = vm.s(slot + i);",
        new="  // NEGCTL: 不把结果挪回 base",
        claim="参考 dofilecont 返回 `gettop - 1`，结果由 poscall 从\"函数那一格\"下移到 "
              "C 函数的 base。本侧 vm.call 把结果写在闭包所在槽（slot > base），"
              "不自己挪就会**多吐一个实参槽、少一个结果**：df-multi 的 select('#') "
              "从 3 变 0（返回值整个丢在 base 之上）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="dump-accepts-c-function",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (!state::is_lclosure(&v)) argerr(vm, 1, \"Lua function expected\");",
        new="  // NEGCTL: 不判 Lua 函数（参考是 lua_type==FUNCTION && !iscfunction）",
        claim="str_dump 的 luaL_argcheck 拒轻 C 函数与 C 闭包（实测 string.dump(print) "
              "与 string.dump(1) 同一句 \"Lua function expected\"）。摘掉之后 "
              "cl_value(&v)->p 读的是**C 闭包的函数指针槽**当 RProto 用 ⇒ 直接踩内存。"
              "**判据是 asan/段错误**（这条不是消息能表达的）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="dump-strip-ignored",
        file="src/lib/lua.libs.impl.cpp",
        old="  const bool strip = !(is_nil(&s) || is_false(&s));  // lua_toboolean(L, 2)",
        new="  const bool strip = false;  // NEGCTL: 永远不剥调试信息",
        claim="lua_dump 的最后一个参数是 strip（剥 lineinfo/abslineinfo/locvars/"
              "上值名）。官方 all.lua 的 dofile 包装就写 string.dump(f, strip)。"
              "摘掉之后 dp-strip-len 的长度差没了、dp-strip-roundtrip 的\"strip 后"
              "错误消息没有位置前缀\"也变回有前缀（实测参考：strip 的 chunk 报错是 "
              "\"q\"，不 strip 的是 [string \"stripped\"]:2: q）",
        probes=["base-plain", "vm_tests"],
    ),
    dict(
        name="load-text-applies-file-semantics",
        file="src/load/lua.load.cppm",
        old="/*file_semantics=*/false,",
        new="/*file_semantics=*/true, /* NEGCTL */",
        claim="skipcomment（BOM + shebang）只在 luaL_loadfilex 里做，luaL_loadbufferx "
              "不做。实测 load(\"\\xEF\\xBB\\xBFreturn 1\",\"c\") 参考报 "
              "\"[string \\\"c\\\"]:1: unexpected symbol near '<\\239>'\"；"
              "load 也跳 BOM 就变成加载成功——md-bom-in-load 那格专打它",
        probes=["base-plain", "vm_tests"],
    ),

    # 参考 lauxlib.c 的 addinfo 写 `currentline <= 0` 判"没有行信息"。它 1-based，
    # 行 0 永不出现，那个测试于是同时兼着两件事；本方言行号 0-based、哨兵 -1，
    # 第 0 行是**真行** ⇒ 必须 `< 0`。改回参考的写法，`t.lua:0: in main chunk`
    # 会打成 `t.lua: in main chunk`（整个 `:0` 没了）。
    # 判据是 dbgprobe 的 tb-line0 格（`load(src, "=TB0LINE")` 让出错落在第 0 行）。
    # **这张网在改之前是绿的**：dbgdiff 的语料此前没有任何一帧落在第 0 行。
    dict(
        name="traceback-line0-treated-as-no-line",
        file="src/lib/lua.libs.impl.cpp",
        old="    if (ar.currentline < 0)",
        new="    if (ar.currentline <= 0)  // NEGCTL: 抄参考的判据",
        claim="栈回溯里第 0 行的帧必须带 `:0`。用参考的 `<= 0` 判\u0022没有行信息\u0022"
              "会把方言里真实存在的第 0 行当成缺信息，整段位置前缀消失。",
        probes=["dbg-plain", "dbg-stress"],
    ),

    # ============ M7：严格模式的预声明名单（ADR-0011 §91-92）============
    # 这一组机制此前**根本不存在**：DIALECT §6 与 ADR-0011 都写着 stdlib 预声明
    # 名单 / `arg` 在主 chunk 预声明，而实测默认严格档下连 `print` 都报
    # not declared。CLI 的默认档就是严格档 ⇒ 跑不了任何普通脚本，而 compat 档
    # 的差分全绿。两条变异各自打"名单参与判定"与"名单是推导出来的"。
    dict(
        name="strict-predeclared-list-ignored",
        file="src/parse/lua.parse.cppm",
        old="      if (info == -2 && !predeclared && !opts_.collect_undeclared)",
        new="      if (info == -2 && !opts_.collect_undeclared)  // NEGCTL: 名单不生效",
        claim="严格模式必须让**已装上的全局**免声明。名单不参与判定 ⇒ 默认严格档"
              "下 `print`/`pcall`/`arg` 全部 not declared，任何普通脚本编不过。",
        probes=["vm_tests"],
    ),
    dict(
        name="strict-predeclared-derivation-empty",
        file="src/state/lua.state.cppm",
        old="""      if (is_string(&nk))
        out.insert(std::string(obj::gco2ts(gc_value(&nk))->view()));""",
        new="      // NEGCTL: 什么都不收（模拟名单是另一份手写清单且已过期）",
        claim="名单必须从 `globals` 表**推导**。推导失效 ⇒ 名单为空，严格模式退回"
              "什么都不让用。这一条证明判据锚的是推导，不是恰好存在的字面量。"
              "embed 的 `State::run` 现在也走同一条推导（strict 默认开）⇒ "
              "`ffi-host` 的第一段脚本就会因为在 `add` 上 not declared 而红。",
        probes=["vm_tests", "ffi-host"],
    ),

    # ---- embedding 的严格全局（ADR-0011，2026-11-17 补的洞）----
    # 这一族证明的是"strict 不是 CLI 的私有参数"：embed 默认也是严格档，
    # 且免声明名单从当前 globals 现量推导。
    dict(
        name="embed-strict-not-default",
        file="src/embed/lua.embed.cppm",
        old="  bool strict_ = true;",
        new="  bool strict_ = false;  // NEGCTL: 默认退回参考宽松语义",
        claim="embed 的默认档必须与 CLI 同一档（ADR-0011）。默认 false ⇒ "
              "`foo = 1` 静默建全局，`check_strict` 的第一格（strict()）先红。",
        probes=["ffi-host"],
    ),
    dict(
        name="embed-strict-not-applied",
        file="src/embed/lua.embed.cppm",
        old="  opts.default_strict = chunk_strict;",
        new="  opts.default_strict = false;  // NEGCTL: 装配了 strict 却不喂给解析器",
        claim="strict 开关必须真的进 `Parser::Options`。摘掉之后 `strict()` 仍报 "
              "true（宿主以为自己是严格的），而未声明全局照过——这正是"
              "「配置存在但没生效」的形状，只有行为判据抓得到。",
        probes=["ffi-host"],
    ),
    dict(
        name="embed-predeclared-not-seeded",
        file="src/embed/lua.embed.cppm",
        old="    opts.predeclared_globals = &predeclared;",
        new="    opts.predeclared_globals = nullptr;  // NEGCTL: 不享受声明名单",
        claim="严格模式必须把「实际装上的全局」喂给解析器，否则宿主注册的 extern "
              "一个都叫不到（`add` not declared）。这条与 `strict-predeclared-"
              "derivation-empty` 是一对：那条断推导，这条断喂给解析器。",
        probes=["ffi-host"],
    ),
    dict(
        name="embed-pragma-cannot-tighten",
        file="src/embed/lua.embed.cppm",
        old='  if (first == "--!strict") return true;',
        new='  if (false) return true;  // NEGCTL: 首行 pragma 不生效',
        claim="首行 `--!strict` 必须能在非严格宿主上**收紧**。摘掉之后那格"
              "从「报 not declared」变成跑通——与 `--!compat` 的「只能收紧」"
              "合起来，pragma 的策略方向才有判据。",
        probes=["ffi-host"],
    ),

    # ================= M7：外部值字段访问的两条 =================
    # 这两条都是**写 FFI 文档时探出来的**（docs/FFI-方言手册.md §6.1、§8），
    # 不是从代码评审里长出来的——259 条负对照在册，空借用这一条照样没人照得到，
    # 因为**没有任何探针走过"宿主返回 nullptr"这条路**。
    dict(
        name="extern-null-borrow-deref",
        file="src/ffi/lua.ffi.cppm",
        old="""    if (o.payload.raw[0] == 0)
      // 文案带字段名：调用点只有 `b.x`，不带名字的话"哪个字段"要人猜。
      // skip=1 与相邻两条同：pos_prefix 数 CallInfo，栈顶是 __index/__newindex
      // 那个 **C 帧**（is_c ⇒ 返回空串），skip=1 才是触发元方法的 Lua 那一行。
      // 这一片以前全写 skip=2，于是 14 条字段错误**统统没有位置前缀**。
      vm.error(std::string("attempt to ") + action + " field '" +
                   std::string(fname) + "' of a null '" +
                   std::string(vm.extern_type_name(o.type_id)) +
                   "' borrow (the host returned no object)",
               /*skip=*/1);""",
        new="    // NEGCTL: 不判空，直接解引用",
        claim="`Borrowed<T>{nullptr}` 是宿主表达\u0022没有这个对象\u0022的合法方式，"
              "而它在 Lua 侧不是 nil（`== nil` 为假、type() 就是那个类型名）。"
              "摘掉判空 ⇒ `nb.hp` 解引用空指针，实测 SIGSEGV（不是报错）。",
        probes=["ffi-host"],
    ),
    # 位置前缀这条看着像"只是诊断信息"，但**错误位置是方言的可观测面**
    # （DIALECT §3：行号 0-based）。它丢了不会让任何一条 find 型断言变红——
    # 所以必须有一条**精确相等**的断言，而这条变异证明那条断言真的承重。
    dict(
        name="extern-field-error-loses-position",
        file="src/ffi/lua.ffi.cppm",
        old="""                   "' borrow (the host returned no object)",
               /*skip=*/1);""",
        new="""                   "' borrow (the host returned no object)",
               /*skip=*/2);  // NEGCTL: 落到 C 帧 ⇒ 没有位置前缀""",
        claim="字段路径的错误必须带 `chunk:行: ` 前缀。skip=2 时 pos_prefix 取到"
              "的是 __index 那个 C 帧（is_c ⇒ 返回空串），整条消息退化成裸文案；"
              "ffi_host 用**精确相等**钉它，所以\u0022位置又丢了\u0022会当场红。",
        probes=["ffi-host"],
    ),

    # ================= M6 波 5：utf8 库 + string.pack 三件套 =================
    # 这一批的机制几乎全是"差一格 / 差一个掩码位"级别的语义，**不会崩、不会报错，
    # 只是安静地给出另一个数**——正是 AGENTS §1.3 说的"一个不可能失败的检查比
    # 没有检查更糟"要防的形状。所以每条变异都必须被 utf8-plain / pack-plain 抓住。
    dict(
        name="utf8-push-code-first-byte-mask",
        file="src/lib/lua.libs.impl.cpp",
        old="  out.push_back(static_cast<char>((~mfb << 1) | x));  // 首字节",
        new="  out.push_back(static_cast<char>((mfb << 1) | x));  // NEGCTL: 丢了 ~",
        claim="luaO_utf8esc 的首字节 = (~mfb << 1) | x，即"
              "\"高 n 位全 1\"的掩码。丢掉取反 ⇒ utf8.char(0x80) 造出 "
              "\"\\x02\\x80\" 而不是 \"\\xC2\\x80\"（实测），"
              "所有两字节以上的字符全废；而 utf8.char(code) 的**长度**不变，"
              "所以只比长度的检查抓不到它",
        probes=["utf8-plain", "vm_tests"],
    ),
    dict(
        name="utf8-codepoint-drops-last-char",
        file="src/lib/lua.libs.impl.cpp",
        old="  const char* const se = s.data() + j0 + 1;",
        new="  const char* const se = s.data() + j0;  // NEGCTL: 照抄参考的 s + pose",
        claim="utf8.codepoint 的区间是**闭**的：j0 是 0-based 闭右端 ⇒ 开区间右端"
              "要 +1。参考写 `se = s + pose` 是因为它的 pose 还是 1-based。"
              "照抄那个表达式就吞掉最后一个字符（codepoint(\"ab\",0,1) 只回 97），"
              "而 utf8.len 用的是另一条循环条件（posi <= posj），**不受影响** ⇒ "
              "两个函数会互相矛盾，len 说 2 个字符、codepoint 只给 1 个码位",
        probes=["utf8-plain", "vm_tests"],
    ),
    dict(
        name="utf8-codes-cursor-no-bump",
        file="src/lib/lua.libs.impl.cpp",
        old="  std::uint64_t i = static_cast<std::uint64_t>(ctl) + 1;",
        new="  std::uint64_t i = static_cast<std::uint64_t>(ctl);  // NEGCTL: 不 +1",
        claim="迭代器把\"上一轮让出的位置\"当下一轮的**下标**用。参考让出 1-based "
              "起点，那个数当 0-based 下标正好落在本字符之后的字节上；本侧让出 "
              "0-based 起点，直接当 0-based 下标就**停在原地**（while iscontp 一步"
              "都不走）⇒ utf8.codes(\"abc\") 无限让出同一个码位（官方 utf8.lua 的 "
              "for 循环死循环）。这一条是\"位置平移必须同时改让出值与消费它的"
              "内部游标\"的实例",
        probes=["utf8-plain"],
    ),
    dict(
        name="utf8-strict-check-dropped",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (strict && (res > kMaxUnicode || (0xD800u <= res && res <= 0xDFFFu)))",
        new="  if (false && (res > kMaxUnicode || (0xD800u <= res && res <= 0xDFFFu)))  // NEGCTL",
        claim="strict（= 参考的 !lax）额外拒两样：> MAXUNICODE(0x10FFFF) 与代理对 "
              "U+D800..U+DFFF。摘掉 ⇒ utf8.len(\"\\xED\\xA0\\x80\") 从 (nil, 0) "
              "变成 1、utf8.codepoint(\"\\xF4\\x90\\x80\\x80\") 从报错变成 "
              "0x110000，而**lax 档本来就该收这两个** ⇒ 两档塌成一档，"
              "lax 参数彻底失效（utf8.codes(s, true) 与 (s) 变得同形）",
        probes=["utf8-plain", "vm_tests"],
    ),
    dict(
        name="utf8-offset-notfound-returns-position",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (n != 0) {  // 没找到第 n 个字符",
        new="  if (false) {  // NEGCTL: 没找到也照样把游标交回去",
        claim="utf8.offset 找不到第 n 个字符时交回 **fail（nil）**，参考是 "
              "`if (n != 0) { luaL_pushfail(L); return 1; }`。摘掉 ⇒ "
              "utf8.offset(\"abc\", 5) 从 nil 变成 3、(-4) 从 nil 变成 0，"
              "而官方 utf8.lua:37-38 断言的正是 `not utf8.offset(\"alo\", 5)`。"
              "上一版这里用\"是否走到边界\"反推\"没找到\"，实测 offset(S,-9) 判错"
              "（见本函数注释），所以 n 的计数本身是承重的",
        probes=["utf8-plain"],
    ),
    dict(
        name="utf8-posrelat-sentinel-zero",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (static_cast<std::uint64_t>(-(pos + 1)) >= len) return -1;  // 0-pos > len",
        new="  if (static_cast<std::uint64_t>(-(pos + 1)) >= len) return 0;  // NEGCTL: 照抄参考的 0",
        claim="u_posrelat 越界负数在参考里返回 **0**，靠调用点的 `1 <= posi` 失败；"
              "本侧整体减一 ⇒ 那个哨兵必须是 **−1**，靠 `i0 >= 0` 失败。照抄 0 ⇒ "
              "越界负数被当成\"首字节\"，utf8.len(s, -99) 从参数错变成静默返回一个"
              "数（AGENTS §1.3 最坏的那类失败：不报错，只是安静差一格）。"
              "**映射不是单值的：连哨兵也要跟着映射**",
        probes=["utf8-plain", "vm_tests"],
    ),
    dict(
        name="utf8-charpattern-upper-bound",
        file="src/lib/lua.libs.impl.cpp",
        old="  p.append(\"\\xC2-\\xFD][\");",
        new="  p.append(\"\\xC2-\\xF4][\");  // NEGCTL: 首字节上界收到 4 字节档",
        claim="UTF8PATT 的首字节集合是 [\\0-\\x7F\\xC2-\\xFD]，上界 **0xFD** 而不是 "
              "0xF4：它要能匹配\"非法但按长度算是一整个字符\"的序列，让 utf8 的"
              "标量版与将来的 SIMD 版共用同一个模式。收到 0xF4 ⇒ "
              "string.gsub(\"\\xF5\\x80\\x80\\x80\", utf8.charpattern, \".\") 的"
              "命中数变了，而 charpattern 是**导出到 Lua 侧的常量**（官方 "
              "utf8.lua:24 拿它拼 justone）",
        probes=["utf8-plain", "vm_tests"],
    ),
    dict(
        name="pack-missing-arg-says-no-value",
        file="src/lib/lua.libs.impl.cpp",
        old="inline std::int64_t pk_int(VM& vm, int base, int narg, int k) {",
        new="inline std::int64_t pk_int(VM& vm, int base, int narg, int k) {\n"
            "  if (k > narg) argerr(vm, k, \"number expected, got no value\");  // NEGCTL",
        claim="参考的 str_pack 在进循环**之前**压了一枚 nil（lstrlib.c:1624 "
              "\"mark to separate arguments from string buffer\"），它落在 narg+1 ⇒ "
              "少给实参读到的是那枚 nil，文案是 \"got nil\"。本侧没有那个标记，"
              "靠\"永远当它存在\"的读法复现。改回\"缺席就是 no value\" ⇒ "
              "string.pack(\"i4\") 的报错文案差一个词（实测参考：got nil）。"
              "**这是\"参考的实现细节泄漏成了可观测行为\"的一格**",
        probes=["pack-plain", "vm_tests"],
    ),
    dict(
        name="unpack-next-position-ref-frame",
        file="src/lib/lua.libs.impl.cpp",
        old="  emit_int(vm, base + n, pos);",
        new="  emit_int(vm, base + n, pos + 1);  // NEGCTL: 交回参考的 1-based",
        claim="string.unpack 的\"下一位置\"是方言面（DIALECT §2：0-based 偏移 = "
              "已消费字节数）。交回 pos+1 就变回参考系 ⇒ 连续解包 "
              "`local a, p = string.unpack(\"i4\", s) string.unpack(\"i4\", s, p)` "
              "会**跳过一个字节**（本侧 p 已经是下一个字节的下标）。"
              "这一格也是转换器\"位置出现在实参位就要平移\"的运行时依据",
        probes=["pack-plain", "vm_tests"],
    ),
    dict(
        name="packint-no-sign-extension",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (neg && size > kSzInt) {",
        new="  if (false && neg) {  // NEGCTL: 多出来的字节不填 0xFF",
        claim="packint 的 neg 参数：size > sizeof(lua_Integer) 时负数要把高位字节"
              "填成 0xFF（符号扩展），否则 string.pack(\"i16\", -1) 只有前 8 字节"
              "是 FF、后 8 字节是 00 ⇒ 再 unpack 回来就不是 -1。"
              "8 字节以内的负数**不受影响**（溢出检查那一支已经保证装得下），"
              "所以这一格只有 i9…i16 够得着",
        probes=["pack-plain", "vm_tests"],
    ),
    dict(
        name="unpackint-skips-overflow-check",
        file="src/lib/lua.libs.impl.cpp",
        old="      if (static_cast<unsigned char>(str[islittle ? i : size - 1 - i]) != mask)",
        new="      if (false)",
        claim="unpackint 在 size > 8 时必须**查多读的那些字节**是不是纯符号扩展，"
              "否则报 \"N-byte integer does not fit into Lua Integer\"。摘掉 ⇒ "
              "string.unpack(\"i9\", \"\\1\\0…\\x80\") 从报错变成静默给出一个"
              "截断过的整数（参考实测报 \"9-byte integer does not fit…\"）。"
              "少报一个错 = 把数据损坏藏进成功路径",
        probes=["pack-plain", "vm_tests"],
    ),
    dict(
        name="pack-endian-always-native",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (islittle) {",
        new="  if (true) {  // NEGCTL: 端序标志整个忽略，永远按 native 拷",
        claim="copywithendian 在 islittle != native 时要**倒着拷**。恒真 ⇒ "
              "string.pack(\">i4\", 1) 与 string.pack(\"i4\", 1) 变成同一串字节，"
              "'>' 与 '<' 两档全废（参考实测 \">i4\" 是 00 00 00 01）。"
              "pack_int 的端序是另一处实现（它自己按 islittle 逐字节写），"
              "所以这条变异只打 float/double/zstr 那几支——**同一件事有两处实现"
              "就要有两处判据**（AGENTS §8\"改一处漏一处\"的同族）",
        probes=["pack-plain", "vm_tests"],
    ),
    dict(
        name="packsize-maxsize-is-size-t-max",
        file="src/lib/lua.libs.impl.cpp",
        old="inline constexpr std::size_t kMaxSize = 0x7FFFFFFFFFFFFFFFull;",
        new="inline constexpr std::size_t kMaxSize = ~std::size_t{0};  // NEGCTL",
        claim="MAX_SIZE（llimits.h:59）在 64 位平台是 **LUA_MAXINTEGER(2^63−1)**，"
              "不是 ~(size_t)0。它决定 getnum 在哪一位停住不吃数字 ⇒ "
              "string.packsize(\"i999999999999999999\") 的文案里那个数会差一整轮"
              "（参考实测 -1486618625，用 ~0 算是 -2074054201），"
              "而 packsize 的\"format result too large\"边界从 11 个选项变成 21 个",
        probes=["pack-plain", "vm_tests"],
    ),
    dict(
        name="packsize-size-not-truncated-to-int",
        file="src/lib/lua.libs.impl.cpp",
        old="    const auto shown = static_cast<std::int32_t>(static_cast<std::uint32_t>(sz));",
        new="    const auto shown = static_cast<std::int64_t>(sz);  // NEGCTL: 按值打印",
        claim="参考那句是 `luaL_error(..., \"integral size (%d) out of limits "
              "[1,%d]\", sz, MAXINTSIZE)` 而 sz 是 size_t ⇒ **%d 只吃低 32 位**"
              "（x86-64 vararg 约定）。这是参考自己的格式串事故，但它是可观测"
              "行为，照抄（AGENTS §1.2）。按值打印 ⇒ 越界宽度那条文案从 "
              "\"(-1486618625)\" 变成 \"(999999999999999999)\"",
        probes=["pack-plain", "vm_tests"],
    ),
    dict(
        name="got-text-light-userdata-plain",
        file="src/vm/lua.vm.cppm",
        old='  if (tt::novariant(tt) == tt::TLIGHTUSERDATA) return "light userdata";',
        new='  // NEGCTL: 去掉轻 userdata 的特判 ⇒ 参数报错说 "got userdata"',
        claim="luaL_typeerror 对轻 userdata 的特判（lauxlib.c:202）。摘掉后 "
              "debug.setuservalue(轻ud,{}) 的文案从 'got light userdata' 变成 "
              "'got userdata'——而 type() 那边**本来就该**说 userdata，"
              "两条同源不同规，只有 V136b 同时钉住两侧才分得开",
        probes=["vm_tests"],
    ),
    dict(
        name="got-text-metafield-name-dropped",
        file="src/vm/lua.vm.cppm",
        old="n != nullptr && is_string(n))",
        new="n != nullptr && false)  // NEGCTL: __name 永不生效",
        claim="luaL_typeerror 的 __name 档（先查元表字段，是字符串才用）。摘掉后 "
              "string.rep(setmetatable({},{__name='Foo'})) 说 'got table'。"
              "官方 errors.lua 的 named objects 块整块依赖它（M8 判据）",
        probes=["vm_tests"],
    ),
    # ---- M6 第七批：os 库（loslib.c）----
    dict(
        name="os-date-no-utc",
        file="src/lib/lua.libs.impl.cpp",
        old="    utc = true;",
        new="    utc = false;  // NEGCTL: `!` 前缀不退 UTC",
        claim="os.date 的 `!` 前缀 = 用 gmtime_r（UTC）。摘掉之后 `!%Y-%m-%d` 与"
              "不带 `!` 报同一个本地时间——只有 osdiff 的 `!*t` / `!%…` 那几格看得见。",
        probes=["os-plain"],
    ),
    dict(
        name="os-date-unchecked-format",
        file="src/lib/lua.libs.impl.cpp",
        old="""    const std::size_t n = match_option(fmt.data() + i, fmt.size() - i);
    if (n == 0) {""",
        new="""    const std::size_t n = match_option(fmt.data() + i, fmt.size() - i);
    if (false && n == 0) {  // NEGCTL: 不校验格式符""",
        claim="参考**先校验**每个 `%X` 是否在 LUA_STRFTIMEOPTIONS 里，不在就抛"
              "`invalid conversion specifier '%X'`。不校验的话非法格式被原样丢给"
              "strftime（回显或吞掉），差异只在错误路径上。",
        probes=["os-plain"],
    ),
    dict(
        name="os-time-no-writeback",
        file="src/lib/lua.libs.impl.cpp",
        old="    set_all_fields(vm, tab, ts);",
        new="    // NEGCTL: 不把 mktime 规范化后的字段写回表",
        claim="os.time(t) 会把 mktime 归一化的结果**写回那张表**（month=13 ⇒ 次年"
              "1 月）。不写回的话返回值仍然对、`t.month` 仍是 13——只有看字段的"
              "那一格能抓。",
        probes=["os-plain"],
    ),
    dict(
        name="os-difftime-args-swapped",
        file="src/lib/lua.libs.impl.cpp",
        old="  set_flt(&vm.s(base), static_cast<double>(std::difftime(t1, t2)));",
        new="  set_flt(&vm.s(base), static_cast<double>(std::difftime(t2, t1)));"
            "  // NEGCTL: 参数顺序反了",
        claim="os.difftime(t2, t1) 返回 t2 - t1（**第一个参数减第二个**）。弄反之后"
              "正负号翻，非对称用例（100,40 与 -5,5）都能抓。",
        probes=["os-plain"],
    ),
    dict(
        name="os-time-hour-default-zero",
        file="src/lib/lua.libs.impl.cpp",
        old='    ts.tm_hour = get_field_int(vm, tab, "hour", 12, 0);',
        new='    ts.tm_hour = get_field_int(vm, tab, "hour", 0, 0);  // NEGCTL: 默认 12 点写成 0',
        claim="os.time 的 hour **默认是 12**（loslib.c:390 的 getfield(…,12,0)），"
              "而 min/sec 默认 0。写成 0 之后只给 year/month/day 的那几格差 12 小时。",
        probes=["os-plain"],
    ),
    dict(
        name="os-remove-drops-fname",
        file="src/lib/lua.libs.impl.cpp",
        old="  return file_result(vm, base, std::remove(name.c_str()) == 0, name.c_str());",
        new="  return file_result(vm, base, std::remove(name.c_str()) == 0, nullptr);"
            "  // NEGCTL: 消息里不带文件名",
        claim="luaL_fileresult 在带 fname 时把消息拼成 `\"<fname>: <msg>\"`。"
              "os.remove 传 fname、os.rename 传 NULL——这一格正好把两者的差别钉住。",
        probes=["os-plain"],
    ),
    # ---- 波 8：string.rep 的上界（修 abort 时补的）----
    # 判据有两道（见 basegen 的 STRREP 注释），所以**一条机制一条变异**：
    # ① str_rep 自己的 `(len+lsep) > MAX_SIZE / n`（防乘法回绕）
    # ② luaL 缓冲区增长的 `total >= MAX_SIZE`（`rep("a", maxinteger)` 走这条）
    dict(
        name="str-rep-no-buffer-limit",
        file="src/lib/lua.libs.impl.cpp",
        old="""  if (total >= static_cast<std::size_t>(kMaxSize))
    vm.error("resulting string too large", /*skip=*/1);""",
        new="""  // NEGCTL: 去掉 luaL 缓冲区那道上界（rep("a", maxinteger) 于是变成
  // 分配 8EB ⇒ not enough memory，而参考是 resulting string too large）""",
        claim="`rep(\"a\", maxinteger)` 的 total 恰好等于 MAX_SIZE，参考在缓冲区增长那一步"
              "报 resulting string too large（不是分配失败）。摘掉之后消息变成"
              " not enough memory——两格差一，只有点名生成的那一格分得出。",
        probes=["base-plain"],
    ),
    dict(
        name="str-rep-ge",
        file="src/lib/lua.libs.impl.cpp",
        old="      static_cast<std::int64_t>(l + sl) > kMaxSize / n)",
        new="      static_cast<std::int64_t>(l + sl) >= kMaxSize / n)  // NEGCTL: > 改 >=",
        claim="上界判据是**严格大于**：`rep(\"a\", 1 << 62)` 时 MAX_SIZE/n == 1、"
              "l+sl == 1，参考放行（随后分配失败 ⇒ not enough memory）；写成 >= 就"
              "提前报 too large。这一格是两条判据的等号边界。",
        probes=["base-plain"],
    ),
    dict(
        name="str-rep-no-wrap-guard",
        file="src/lib/lua.libs.impl.cpp",
        old="  if (l > static_cast<std::size_t>(kMaxSize) - sl ||\n"
            "      static_cast<std::int64_t>(l + sl) > kMaxSize / n)",
        new="  if (false && (l > static_cast<std::size_t>(kMaxSize) - sl ||\n"
            "      static_cast<std::int64_t>(l + sl) > kMaxSize / n))  // NEGCTL",
        claim="第一道判据的**观测面只有回绕那一格**：l+sl == 2 时 `total` 不溢出，"
              "第二道照样报 too large（等价变异）；要 `rep(\"aa\", maxinteger, \"b\")`"
              " 这种 l+sl == 3 的形状才会把 3*MAXINT 回绕成 2^63-4，于是漏到"
              " not enough memory。",
        probes=["base-plain"],
    ),
    # ---- 波 8：宿主侧分配失败必须变成 Lua 错误（不是 abort）----
    dict(
        name="run-c-no-oom-catch",
        file="src/vm/lua.vm.cppm",
        old="""  } catch (const std::bad_alloc&) {
    raise_no_memory(vm);
  } catch (const std::length_error&) {
    raise_no_memory(vm);
  }""",
        new="""  } catch (const std::bad_alloc&) {
    throw;  // NEGCTL: 让 C++ 异常穿出 C 函数边界
  } catch (const std::length_error&) {
    throw;  // NEGCTL
  }""",
        claim="薄壳里的 std::string/std::vector 分配失败（rep 的 total、pack 的 c 尺寸…）"
              "在参考里走 luaD_throw 报 memerrmsg。本侧若让它穿出去就是 std::terminate，"
              "进程 abort（实测 rc=-6）。判据是两只探针：base 的 rep 与 pack 的 c。",
        probes=["base-plain", "pack-plain"],
    ),
    # ---- M6 第八批：io 库 + 全 userdata（产品入口终于有了）----
    dict(
        name="udata-metatable-by-type",
        file="src/state/lua.state.cppm",
        old="        return obj::gco2u(gc_value(&o))->metatable;",
        new="        return mt[tt::TUSERDATA];  // NEGCTL: 退回按类型共享的表",
        claim="全 userdata 的元表是**对象自带**的（ltm.c:77 / lapi.c:815）。退回"
              "按类型共享那张之后，`f:read` 找不到 __index、`getmetatable(f)` 变成"
              "所有 userdata 共用的一张——io 的句柄当场不可用。",
        probes=["io-plain", "io-stress"],
    ),
    dict(
        name="udata-no-checkfinalizer",
        file="src/gc/lua.gc.cppm",
        old="""      barrier_gc(obj2gco(u), obj2gco(mt));
      if (checkfinalizer_fn_ != nullptr)
        checkfinalizer_fn_(*this, obj2gco(u), mt);""",
        new="""      barrier_gc(obj2gco(u), obj2gco(mt));  // NEGCTL: 不登记终结器""",
        claim="set_metatable(Udata) 与表走同一条协议：写字段、屏障、**checkfinalizer**。"
              "少最后一段 ⇒ 句柄的 __gc 永远不注册；`debug.setmetatable(f,{__gc=...})`"
              " 之后 collectgarbage 看不到回调。",
        probes=["io-plain", "io-stress"],
    ),
    dict(
        name="udata-mark-metatable-skip",
        file="src/gc/lua.gc.cppm",
        old="""        if (u->nuvalue == 0) {
          mark_object(obj::obj2gco(u->metatable));  // markobjectN：可为空
          set2black(o);""",
        new="""        if (u->nuvalue == 0) {
          set2black(o);  // NEGCTL: 不标元表""",
        claim="无 uservalue 的 Udata 直接涂黑，**但元表必须先标掉**（lgc.c:356）。"
              "漏了它，只有句柄引用的元表会在同一轮被扫掉；`__gc` 的调用点随后"
              "读悬垂元表（判据是 asan + 那个 collectgarbage 后再读的语料）。",
        probes=["io-plain", "io-stress"],
    ),
    dict(
        name="udata-newfile-no-metatable",
        file="src/lib/lua.libs.impl.cpp",
        old="""  vm.s(slot) = v;  // 槽即根
  LStream* p = reinterpret_cast<LStream*>(obj::getudatamem(u));
  p->f = nullptr;
  p->closef = nullptr;
  vm.gc_.set_metatable(u, file_mt(vm));""",
        new="""  vm.s(slot) = v;  // 槽即根
  LStream* p = reinterpret_cast<LStream*>(obj::getudatamem(u));
  p->f = nullptr;
  p->closef = nullptr;
  // NEGCTL: 新句柄不挂文件元表""",
        claim="io.open/io.lines/io.tmpfile 造的句柄必须挂上 registry[\"FILE*\"] 那张表，"
              "否则 `f:read` 走不到 __index，`tostring(f)` 退化成 `userdata: 0x…`。",
        probes=["io-plain"],
    ),
    dict(
        name="io-noclose-marks-closed",
        file="src/lib/lua.libs.impl.cpp",
        old="""inline int io_noclose(VM& vm, int base, int narg) {
  LStream* p = tolstream(vm, base, narg);
  p->closef = &io_noclose;""",
        new="""inline int io_noclose(VM& vm, int base, int narg) {
  LStream* p = tolstream(vm, base, narg);
  p->closef = nullptr;  // NEGCTL: 把标准文件真的关掉""",
        claim="标准文件关不掉：io_noclose 必须把 closef 留在原地（liolib.c:770）。"
              "置空之后 `io.close(io.stdin)` 虽然照样返回 nil,msg，但 stdin 从此是"
              "closed file，后续 io.type / 读取全变。",
        probes=["io-plain"],
    ),
    dict(
        name="io-read-number-window",
        file="src/lib/lua.libs.impl.cpp",
        old="  constexpr int kMaxLen = 200;",
        new="  constexpr int kMaxLen = 2000;  // NEGCTL: 放大 200 字节窗口",
        claim="read_number 的前缀窗口是 200（liolib.c 的 L_MAXLENNUM）：1001 位的"
              "数字必须**读失败并只吃掉前 200 字节**。放大窗口之后它能整段解析出来。",
        probes=["io-plain"],
    ),
    dict(
        name="interrupt-forloop-no-check",
        file="src/vm/lua.vm.cppm",
        old="  ci.pc = pc;\n  check_interrupt(vm);\n  goto dispatch;\n }\n L_addi: {",
        new="  ci.pc = pc;\n  // NEGCTL: FORLOOP 不再查中断（纯数字 for 会静默不可中断）\n  goto dispatch;\n }\n L_addi: {",
        claim="Ctrl-C 挂在**控制流转移处**（与参考 updatetrap 同规），每一条回边是"
              "一个独立挂点。去掉 FORLOOP 这一个 ⇒ 纯数字 for 的死循环再不响应 "
              "Ctrl-C，而 while/repeat/泛型 for 照常 —— 所以判据必须**逐形状**过；"
              "只测 `while true do end` 的旧网会全绿（实测泛型 for 的融合回边就是"
              "这么漏掉的，见 sigintcheck 的 LOOP_SHAPES）。",
        probes=["sigintcheck"],
    ),
]

def patches_of(m):
    """统一成 [(file, old, new), ...]；单 patch 的简写也走同一条路。"""
    if "patches" in m:
        return m["patches"]
    return [(m["file"], m["old"], m["new"])]


# ---------------------------------------------------------------- 按需构建
# 为什么要挑目标（实测，改 src/vm/lua.vm.cppm 之后）：
#   asan 全量 20.9s，其中 `tools/reftable/vmdriver.cpp` 7.0s、
#   `tests/unit/vm_test.cpp` 8.9s —— **两个普通 TU 占 76%**；模块本体只 1.0s，
#   下游模块（lua.libs / lua.load，已并行）1.4s，15 个链接 0.2s。
#   只建 vmdriver 是 9.0s（2.3×）。
# 顺带记一条**否掉的方案**，别下次又试一遍：把 modules 依赖图从"连环珠"压平
# 不解决问题——模块链总共只占 2.3s，而且第 3、4 层本来就是 2 宽、ninja 已经在
# 并行它们。真正花钱的是**扇出**：普通 TU 间接 import 被改的模块，BMI 一变就
# 重编。要治它得做接口/实现分离（module partition，让改函数体不动 BMI），
# 那是另一个量级的改造，且与 AGENTS §6"模块宁粗勿细"要对表。
PROBE_TARGETS = {
    "vmdriver", "vm_tests", "gc_tests", "lex_tests", "str_tests", "num_tests",
    "parse_tests", "dump_tests", "code_tests", "vmrun", "luacpp", "ourdriver",
    "ourtok", "ourparse", "ourdump", "ourstr", "ourfloat", "m5_spike",
    "ffi_host", "object_host", "table_host", "multivm_host", "vecmath_bench", "astdump",
    "generated_api", "sig_dump",
}


def targets_for(wanted, tmp):
    """这批探针真正要跑的可执行文件；返回 None = 认不出探针，**回落到全量**。
    宁可慢，不可漏建：漏建一个目标 = 探针跑的是上一轮变异留下的旧二进制，
    那比慢更糟（它会把"没抓到"记成结论）。"""
    out = set()
    for name, cmd, _ in probes(tmp):
        if name not in wanted:
            continue
        p = CFG.probe(name)
        if p["kind"] == "tool":
            # tool 探针的 cmd[0] 是 python3，从它推不出真正要跑的东西。清单里
            # 声明 `targets`（工具会跑哪些可执行文件），否则**回落全量**——
            # 猜错 = 探针跑旧二进制 = 把"没抓到"记成结论。
            ts = p.get("targets")
            if not ts:
                return None
            out.update(ts)
            continue
        if cmd is None or cmd[0] == "caps":
            out.add("vmdriver")     # 语料类网与内存帽档都跑 build/vmdriver
            continue
        exe = os.path.basename(cmd[0])
        if exe not in PROBE_TARGETS:
            return None
        out.add(exe)
    return sorted(out) or None


def apply_mut(m, root):
    for rel, old, new in patches_of(m):
        path = os.path.join(root, rel)
        s = open(path).read()
        if s.count(old) != 1:
            raise RuntimeError(f"{m['name']}: {rel} 锚点出现 "
                               f"{s.count(old)} 次，不唯一")
        open(path, "w").write(s.replace(old, new, 1))


def _static_negctl():
    """`static_preflight` 的负对照：四条格子，两格必须红、两格必须绿。

    一个不会为正确的理由变红的检查等于没有检查（AGENTS 宪法 3）。这里四格：
      A 锚点在源码里**一次都没有** ⇒ 必须判红
      B 锚点**匹配多处** ⇒ 必须判红（模糊锚点与没有锚点一样危险：apply_mut 的
        精确替换会把每一处都改掉，变异范围远超那条机制）
      C 探针名不存在 ⇒ 必须判红
      D 原样 ⇒ 必须判绿（缺了它，一个恒返回 2 的预检在 A/B/C 上"全过"）
    全部在**内存里**改 MUTATIONS 的条目，不碰磁盘——这个函数跑的时候工作树
    可能是干净的 HEAD，写盘会污染并行的分片。
    """
    names = {n for n, _, _ in probes("static")}
    simple = next(i for i, m in enumerate(MUTATIONS) if "old" in m)
    fails = []

    def expect(label, want_rc, mutate):
        orig = MUTATIONS[simple]
        MUTATIONS[simple] = mutate(dict(orig))
        import contextlib, io
        buf = io.StringIO()
        try:
            with contextlib.redirect_stdout(buf):
                rc, _hint = static_preflight(names, instrumented=False)
        finally:
            MUTATIONS[simple] = orig
        if bool(rc) != bool(want_rc):
            print(buf.getvalue().rstrip())  # 判定错了才需要看诊断
        got = "红" if rc else "绿"
        want = "红" if want_rc else "绿"
        hit = bool(rc) == bool(want_rc)
        if not hit:
            fails.append(f"{label}: 期望{want}，实际{got}")
        print(f"  {'✓' if hit else '✗'} {label} → {got}（期望{want}）")

    expect("A 锚点失配（源码里没有）", True,
           lambda d: d.update(old=d["old"] + "\n// NEGCTL-NEGCTL-NEGCTL") or d)
    expect("B 锚点匹配多处", True, lambda d: d.update(old="// ") or d)
    expect("C 探针名不存在", True,
           lambda d: d.update(probes=["no-such-probe-xyz"]) or d)
    expect("D 原样（控制格）", False, lambda d: d)

    if fails:
        print("静态预检的负对照失败：")
        for x in fails:
            print("  " + x)
        return 1
    print(f"静态预检负对照：4/4 判定正确（{len(MUTATIONS)} 条变异在册）")
    return 0


def static_preflight(all_probes, instrumented=False):
    """两条**静态**预检：探针名存在 + 变异锚点恰好一次。0.2 秒，不建不跑。

    为什么单独成函数并给 `--static` 一个入口：这两条此前只在 negctl 的 main 里
    跑，而 main 在它们之前要写 40 多个探针文件、在它们之后才碰昂贵的行为预检。
    实测一次锚点失配（改 `src/load` 的签名，三条变异对不上）的代价是**整条
    negctl 流水线的 200 秒**——5 棵工作树都建完了才报"锚点对不上"，而 `quick`
    和 `full` 全程不知道。现在它是 `./test.sh check` 的一步（秒级档）。
    判据的负对照：`--negctl` 会故意改坏一条锚点，验这一步真的变红。
    """
    bad = 0
    for m in MUTATIONS:
        for key in ("probes", "blind"):
            missing = set(m.get(key, [])) - all_probes
            if missing:
                print(f"变异 {m['name']} 的 {key} 里有不存在的探针：{sorted(missing)}"
                      f"（可用：{sorted(all_probes)}）")
                bad += 1
    if bad:
        print("探针名写错 = 那条变异从来没被任何网验过，先修名字")
        return 2, None
    # **锚点也必须开工前核。** 变异写的是源码里的**精确文本**，源码一改（本批
    # 摘掉 luaL_check* 的名字参数，一次就改了 125 处）就会让锚点失配；失配本身
    # 会在 apply_mut 里响，但那要等前面几条变异跑完（每条一次重建），一条一条
    # 撞过去。放在预检：几秒钟之内把"哪几条已经对不上"全列出来。
    stale = []
    for m in MUTATIONS:
        for rel, old, _new in patches_of(m):
            path = os.path.join(ROOT, rel)
            if not os.path.exists(path):
                stale.append(f"{m['name']}: 没有 {rel}")
            elif open(path, encoding='utf-8').read().count(old) != 1:
                stale.append(f"{m['name']}: 锚点在 {rel} 里不是恰好一次")
    if stale and not instrumented:
        print(f"{len(stale)} 条变异的锚点已经对不上源码（源码改过，变异要跟着改）：")
        for x in stale:
            print("  " + x)
        return 2, None
    if stale and instrumented:
        # 插桩档**不 patch 源码**，锚点早被生成器换成了 `if (MUT(id)) {…} else {…}`
        # ⇒ 这里报"失配"是必然的，不是问题。它的等价守卫是生成器的
        # `negctl_instrument.py --check`（核 else 支是否仍逐字等于原始代码），
        # 那条不在这里做，是因为它需要 git 里的原始版本，语义完全不同。
        print(f"插桩档：{len(stale)} 条锚点已被插桩替换（预期）；"
              "等价守卫请跑 negctl_instrument.py --check")

    # 反向提示（不判失败）：没人挂的探针只在预检里响过，抓不到任何东西
    used = {p for m in MUTATIONS
            for p in list(m.get("probes", [])) + list(m.get("blind", []))}
    hint = None
    if all_probes - used:
        hint = (f"提示：这些探针没有任何变异挂它（新增机制时记得补变异）："
                f"{sorted(all_probes - used)}")
    return 0, hint


def main():
    argv = init_config(sys.argv[1:])
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default=None)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--seeds", default=CFG.get("negctl.seeds", "1-3"))
    ap.add_argument("--per", default=str(CFG.get("negctl.per", 80)))
    ap.add_argument("--jobs", type=int, default=CFG.get("negctl.jobs", 8))
    # 逃生阀 + A/B 用：默认按需建（只建探针要跑的目标）。加这个就退回"每条变异
    # 全量重建"，两条路径的结果必须一致——不一致说明 targets_for 认漏了目标。
    ap.add_argument("--full-build", action="store_true")
    # 把逐条判定写成 JSON。**A/B 门的判据是"每条变异的谁抓住"逐字一致，光有
    # 退出码不够**——退出码只说"有盲区"，不说"哪条变异的哪条探针漏了"。
    # 插桩档（LUACPP_NEGCTL）与源码变异档比判定集时，这是唯一的公共口径。
    ap.add_argument("--emit-verdicts", default=None)
    # 只跑预检（干净构建上探针必须安静）然后退出。并行分片时**只跑一次**
    # 就够：各分片用的是同一份构建、同一批探针，重复 N 遍纯属浪费。
    ap.add_argument("--preflight-only", action="store_true")
    # **只跑静态预检**（探针名 + 锚点），0.2 秒。给 `./test.sh check` 用：锚点失配
    # 过去要等 5 棵工作树建完才报，而 quick/full 全程不响。
    ap.add_argument("--static", action="store_true",
                    help="只跑静态预检（探针名 + 变异锚点），不建不跑")
    ap.add_argument("--static-negctl", action="store_true",
                    help="静态预检自己的负对照（两格必须红、两格必须绿）")
    ap.add_argument("--skip-preflight", action="store_true")
    # 插桩档：用**已经编好的** `-DLUACPP_NEGCTL` 构建跑变异，不 patch 源码、不重建。
    # 值是那个构建目录。183 次编译收敛到 1 次就靠它。
    ap.add_argument("--instrumented", default=None,
                    help="插桩构建目录；给了就走运行期选变异，不改源码不重建")
    # 把源码档切成 N 份里的第 I 份（1-based）。**为什么要切**：源码档单条要
    # 增量重建（~11-14s），合法总耗时曾经贴到 560s，而 10 分钟的挂死上限是硬
    # 规矩（用户 2026-11-02 定）——再涨一点就会把"慢"报成"坏"。切块之后每步
    # ~3 分钟，阈值重新变成诚实的挂死探测器。**切的是过滤后的序列**（已插桩
    # 的变异不归源码档），所以 I/N 的并集恰好等于原来的全集。
    ap.add_argument("--chunk", default=None,
                    help="源码档切片：I/N（1-based），例如 2/3")
    a = ap.parse_args(argv)
    # **孤儿清扫**（见 sweep_strays 的注释）：开头清掉上一轮漏的，退出时再清一次
    # 本轮的。用 atexit 而不是在 return 前手写——main() 有七八个 return 分支，
    # 漏掉一个就等于那条路径继续泄漏；而 SIGKILL 本来就不走 atexit，那一种由
    # **下一次运行的开头清扫**兜住（这正是它放在开头的原因）。
    if a.instrumented:
        STRAY_ROOTS.append(os.path.abspath(a.instrumented))
    sweep_strays("预检")
    atexit.register(lambda: sweep_strays("收尾"))

    # --only 支持逗号分隔多条（以前写成整串子串匹配，`--only=a,b` 静默筛空，
    # 跑完还报"每个被摘掉的机制都有网响应"——0 条变异也算全过，正是本工具
    # 立身要防的那种假绿）
    only = set(a.only.split(",")) if a.only else None
    muts = [m for m in MUTATIONS if only is None or m["name"] in only]
    if only is not None:
        missing = only - {m["name"] for m in muts}
        if missing:
            print(f"--only 里这些变异名不存在：{sorted(missing)}")
            return 2
    if a.list:
        for m in muts:
            print(f"{m['name']:22s} {m['claim']}")
        return 0

    # ---- 源码档：只跑插桩档覆盖不了的形状 ----
    # 模板表达得了的变异在插桩档里已经跑过（1 次构建 + 每条 ~1s）；源码档再
    # 逐条重建一次纯属重复——160 条 × 13.8s ≈ 37 分钟，把 10 分钟的 negctl
    # 顶回 50 分钟，于是 `test.sh negctl` 的 1800s 挂死探测直接把它砍成 HANG
    # （波 8 现场）。分工本来就是这样：**插桩档管能插的，源码档管插不了的，
    # 两档合起来才是全量**（AGENTS §2 补二）。
    # 三条边界：
    #   * `--only` 显式点名时**不跳过**（点名要看的就是源码变异本身，
    #     `negctl_instr_ab.py` 的两档对拍也靠它）；
    #   * 生成表不存在（没跑过生成器）时**不跳过**——宁可慢，不可少跑；
    #   * 跳过的条数必须报出来，否则"本档只跑了 38 条"会被读成"187 条都过了"。
    skipped_here = 0
    if not a.instrumented and only is None:
        try:
            covered = instrumented_ids()
        except OSError:
            covered = set()
        if covered:
            before = len(muts)
            muts = [m for m in muts if m["name"] not in covered]
            skipped_here = before - len(muts)
            print(f"源码档：跳过 {skipped_here} 条已由插桩档覆盖的变异"
                  f"（本档跑 {len(muts)} 条）")

    if a.chunk is not None:
        try:
            i_str, n_str = a.chunk.split("/")
            ci, cn = int(i_str), int(n_str)
        except ValueError:
            print(f"--chunk 形状必须是 I/N：{a.chunk}")
            return 2
        if cn <= 0 or ci < 1 or ci > cn:
            print(f"--chunk 越界：{a.chunk}")
            return 2
        total = len(muts)
        muts = muts[ci - 1::cn]
        print(f"源码档切片 {ci}/{cn}：{total} 条里跑 {len(muts)} 条")

    if not os.path.exists(os.path.join(ASAN, "vmdriver")):
        sys.exit(f"缺 asan 构建 {ASAN}（先 ./build.sh asan）")

    # **参考侧必须真的能跑**，否则语料探针会"因为起不来而失败"，于是挂在它
    # 上面的每个变异都看起来被抓到。现场教训：/tmp 被清之后跑了一轮，四个变异
    # 全绿，其实 matchdiff 连参考都没启动（本工具立身要防的正是这种假绿）。
    refdir = str(CFG.refdir())
    reflua = os.path.join(refdir, "refrun")
    if not os.path.exists(reflua):
        reflua = os.path.join(refdir, "src", "lua")
    probe = os.path.join(tempfile.gettempdir(), f"negctl_ref_{os.getpid()}.lua")
    with open(probe, "w") as fh:
        fh.write('print("ok")\n')
    rc, out = run([reflua, probe])
    os.unlink(probe)
    if rc != 0 or "ok" not in out:
        sys.exit(f"参考侧跑不起来（{reflua} 退出 {rc}）：{out.strip()[:200]}\n"
                 f"重建：bash tools/build_ref.sh && bash tools/fetch_tests.sh")

    # **按需构建的目标表必须核。** 它写错一个名字（或新增可执行目标后忘了补），
    # 后果不是慢就是假结论：ninja 报"unknown target" ⇒ 那条变异记成 build_fail
    # （假对照，判红，还算响）；更糟的是若哪天探针跑的 exe 不在这张表里而表又被
    # 放宽，就会跑上一轮变异留下的旧二进制，把"没抓到"写成结论。所以在预检里
    # 就要它全部存在（与"参考侧必须能跑"同一类：先确认工具自己站在地上）。
    ghost = [t for t in sorted(PROBE_TARGETS)
             if not os.path.exists(os.path.join(ASAN, t))]
    if ghost:
        sys.exit(f"PROBE_TARGETS 里这些目标在 {ASAN} 下不存在：{ghost}\n"
                 f"要么名字写错，要么 CMakeLists 里删了目标要跟着删表项；"
                 f"要么 asan 构建没建全（./build.sh asan）")

    # tool 探针（跑仓库里的 Python 判据工具）自己声明它要跑哪些可执行文件。
    # 这张表写错一个名字，`targets_for` 就会让 ninja 报 unknown target ⇒ 那条
    # 变异记成 build_fail（假对照）。预检拦下，别烧掉一次重建。
    for p in CFG.get("negctl.probes"):
        if p["kind"] != "tool":
            continue
        bad = [t for t in p.get("targets", []) if t not in PROBE_TARGETS]
        if bad:
            sys.exit(f"探针 {p['name']} 的 targets {bad} 不在 PROBE_TARGETS 里"
                     f"⇒ 按需构建会猜错（宁可回落全量，不可跑旧二进制）")

    # **开工前给所有会被改写的文件拍一张权威快照，并检查有没有上一轮的残留。**
    # 第六批现场：某条变异没还原，下一条把"带着上一条变异"的内容当成原始文件存
    # 下来，还原链一路传染，最后工具绿着退出、树里却留着一条被摘掉的机制
    # （V121 挂、mathdiff 4 处差异，差点就这么提交了）。所以：还原只认这张快照。
    if a.instrumented:
        # 插桩档**不 patch 源码**，"变异没还原"这个风险类别对它不存在；而插桩后的
        # 源码**合法地**带着 `NEGCTL-INSTR` 标记（且变异支里保留 `// NEGCTL:` 尾
        # 注释），残留预检会把整套插桩误判成"上一轮没还原干净"而拒绝开工。
        # 它真正的风险是**二进制与源码不同步**（拿旧插桩构建下结论），所以换成
        # 那条判据——比原来更强，不是更松。
        print("插桩档：跳过 NEGCTL 残留预检（本档不改源码），改查构建是否最新")
        r = subprocess.run(["ninja", "-C", a.instrumented, "-n"],
                           capture_output=True, text=True)
        stale = [l for l in (r.stdout or "").splitlines()
                 if l.strip() and "no work to do" not in l
                 and not l.startswith("ninja:")]
        if stale:
            print(f"插桩构建不是最新的（{len(stale)} 个目标待建）：\n  "
                  + "\n  ".join(stale[:5]))
            print("⇒ 拿它下结论等于用旧二进制。先 ninja -C "
                  f"{a.instrumented}")
            return 2
        print("  ✓ 插桩构建与源码同步")
        snapshot = {}
    else:
        snapshot = {}
        for m in muts:
            for rel, _, _ in patches_of(m):
                if rel not in snapshot:
                    snapshot[rel] = open(os.path.join(ROOT, rel),
                                         encoding="utf-8").read()
        residue = [rel for rel, text in snapshot.items() if "NEGCTL" in text]
        if residue:
            sys.exit(f"开工前这些文件里就有 NEGCTL 标记（上一轮没还原干净）："
                     f"{residue}\n先手工复原再跑，否则这一轮的结论建立在变异的源码上")

    if a.static_negctl:
        return _static_negctl()

    if a.static:
        # 探针注册表来自 testconfig，`probes()` 只要一个目录字符串拼命令，
        # **不需要文件真的存在**（那是行为预检的事），所以这里不写任何探针。
        rc, hint = static_preflight({n for n, _, _ in probes("static")},
                                    instrumented=bool(a.instrumented))
        if hint:
            print(hint)
        if rc == 0:
            print(f"静态预检：{len(MUTATIONS)} 条变异的锚点与探针名全部有效")
        return rc

    tmp = tempfile.mkdtemp(prefix="negctl.")
    for name, src in (("bar3.lua", BAR3), ("bar4.lua", BAR4),
                      ("bar5.lua", BAR5), ("load1.lua", LOAD1),
                      ("clo1.lua", CLO1), ("wrap1.lua", WRAP1),
                      ("sib.lua", sib_proto_src()),
                      ("table_scratch.lua", TABLE_SCRATCH),
                      ("move_overflow.lua", MOVE_OVERFLOW),
                      ("tm_slot.lua", TM_SLOT),
                      ("concat_chain.lua", CONCAT_CHAIN),
                      ("tail_return_fill.lua", TAIL_RETURN_FILL),
                      ("close_return_results.lua", CLOSE_RETURN_RESULTS),
                      ("err_names.lua", ERR_NAMES),
                      ("io_absent.lua", IO_ABSENT),
                      ("global_close.lua", GLOBAL_CLOSE),
                      ("upval_unwind.lua", UPVAL_UNWIND),
                      ("upval_unlink.lua", UPVAL_UNLINK),
                      ("longstr_dedup.lua", LONGSTR_DEDUP),
                      ("pairs_yield.lua", PAIRS_YIELD),
                      ("tm_yield.lua", TM_YIELD),
                      ("finalizer_step.lua", FINALIZER_STEP),
                      ("gc_name.lua", GC_NAME),
                      ("dead_traceback.lua", DEAD_TRACEBACK),
                      ("error_level.lua", ERROR_LEVEL),
                      ("err_top.lua", ERR_TOP),
                      ("xpcall_yield.lua", XPCALL_YIELD),
                      ("close_all.lua", CLOSE_ALL),
                      ("close_twice.lua", CLOSE_TWICE),
                      ("close_self.lua", CLOSE_SELF),
                      ("gc_count.lua", GC_COUNT),
                      ("msgh_trace.lua", MSGH_TRACE),
                      ("err_chain.lua", ERR_CHAIN),
                      ("errerr.lua", ERRERR),
                      ("close_errfunc.lua", CLOSE_ERRFUNC),
                      ("resume_cap.lua", RESUME_CAP),
                      ("ci_chain.lua", CI_CHAIN),
                      ("load_upvals.lua", LOAD_UPVALS),
                      ("close_upval.lua", CLOSE_UPVAL),
                      ("tbc_nil_tm.lua", TBC_NIL_TM),
                      ("wrap_close.lua", WRAP_CLOSE),
                      ("cstack_count.lua", CSTACK_COUNT)):
        open(os.path.join(tmp, name), "w").write(src)

    # **变异里写的探针名必须真的存在。** 写错一个字母 ⇒ `wanted` 匹配不到任何
    # 探针 ⇒ 零条探针跑完，汇总照样打"全部探针响应 ✓"。这是三天里第三类"零工作
    # 量也算通过"的假绿（前两类：`--only` 筛出空集、参考资产被 /tmp 清掉后探针
    # 起不来）。本工具的全部价值在于"没有检查会白过"，所以它自己要先被检查。
    all_probes = {name for name, _, _ in probes(tmp)}
    rc, used_hint = static_preflight(all_probes, instrumented=bool(a.instrumented))
    if rc:
        return rc

    results, touched = {}, {}
    # build_fail：变异编不过（不是"抓到了"）；partial：某条探针漏了但别的抓到了
    build_fail, partial = {}, []
    # flaky_mut：判为"漏"但复跑不一致的变异。**不能记盲区**——那会把一个
    # 不存在的问题写进台账，比漏一条盲区严重得多。
    flaky_mut = {}
    # 插桩档：能运行期激活的变异名（来自生成的 id 表），以及本档跑不了的
    instr_ids, not_instr = set(), []
    # **插桩档的构建目录必须在预检之前切过来**（波 8 现场）：预检是
    # `probes(tmp)` 拼出来就直接跑的，而 `probes` 用的是全局 `ASAN`。此前
    # `set_asan(a.instrumented)` 写在预检**后面**，于是预检跑的是默认
    # `build-asan/`——那一份在上一次 `test.sh negctl` 的源码档之后**留着最后
    # 一条变异的产物**（实测 gc_tests 在 check_invariant 里 SEGV、vm_tests
    # 355/356、lex_tests 27/28）⇒ 5 个探针被误判成"干净构建上就在响"，
    # 整档直接退出 1。**工具的次序错了，报出来的却是"探针坏了"。**
    if a.instrumented:
        set_asan(a.instrumented)
        drv = os.path.join(ASAN, "vmdriver")
        if not os.path.exists(drv):
            print(f"插桩档缺 {drv}（先 cmake … -DCMAKE_CXX_FLAGS=-DLUACPP_NEGCTL"
                  f" && ninja）")
            return 2
        # 探针必须**真的跑在插桩构建上**：LUACPP_BUILD 是 nets 找 vmdriver 的入口，
        # 不覆盖它就会拿干净的 build-asan/ 去跑，`LUACPP_MUT` 无人读取 ⇒
        # 所有变异都表现为"没生效" ⇒ 183 条全判盲区（响，但响的是错的因）。
        os.environ["LUACPP_BUILD"] = ASAN
        instr_ids = instrumented_ids()
        print(f"=== 插桩档：{len(instr_ids)} 条变异可运行期激活 "
              f"（构建 {ASAN}）===")

    # **预检：干净构建上每个窄探针都必须安静。** 少了这一步，一条"无论如何都
    # 失败"的探针会让挂在它上面的每个变异都看起来被抓到——那正是本工具立身的
    # 理由（不可能失败的检查比没有检查更糟），却也正是它自己最容易犯的错。
    # 语料类探针（corpus-*）跑一遍太贵，预检跳过；窄探针一个不落。
    import time as _time
    _t_pf = _time.time()
    blind0 = 0
    flaky0 = []
    if a.skip_preflight:
        print("\n=== 预检：跳过（由父进程统一跑过一次）===")
    else:
        print("\n=== 预检：干净构建上探针必须全部安静 ===")

        def once(nm, cd):
            if cd[0] == "caps":
                return run_caps(os.path.join(ASAN, "vmdriver"), cd[1],
                                cd[2] if len(cd) > 2 else None)
            return run(cd, env=probe_env(nm), timeout=PROBE_TIMEOUT)

        for name, cmd, _ in probes(tmp):
            # 语料类（cmd is None 的、以及 corpus-*/gen-corpus）跑一遍太贵，预检跳过
            if cmd is None or name.startswith("corpus-") or name == "gen-corpus":
                continue
            rc, out = once(name, cmd)
            if rc == 0:
                print(f"  ✓  {name}")
                continue
            # **失败必须复跑。** 预检的结论是"这条探针坏了"，而它会直接终止整档
            # ——一个抖动的预检与一个真坏的预检，在"整档红"上完全一样，但处置
            # 完全不同（前者要查并发/内存，后者要修探针）。复跑只在失败时发生，
            # happy path 零成本。这与变异判定那条"判漏就复跑"是同一条规矩
            # （AGENTS §5：不可复现绝不记成结论）。
            rc2, out2 = once(name, cmd)
            if rc2 == 0:
                print(f"  ⚠  {name}：首跑失败、复跑通过 ⇒ **不可复现**")
                print("     首跑输出尾部: " + out.strip()[-400:].replace("\n", " / "))
                flaky0.append(name)
                blind0 += 1
                continue
            # **打全量，不打 140 字符。** 预检失败会终止整档，是这套工具里最
            # 需要"当场就能看出是哪个断言"的一处；截断的代价是事后只能看到
            # "vm_tests 367/368"而不知道是哪一条（现场：2026-11-02 查一次
            # 插桩档预检抖动，日志里根本没有失败用例名）。
            print(f"  ✗ 探针自己就在响  {name}（退出 {rc2}）")
            print("     ---- 完整输出（尾部 4000 字节）----")
            for line in out2.strip()[-4000:].splitlines():
                print("     " + line)
            blind0 += 1
        print(f"（预检耗时 {_time.time() - _t_pf:.1f}s）")
    if blind0:
        # 措辞必须分开：**"探针坏了"与"探针会抖"是两种病，处置不同**。
        # 前者要改用例，后者要查并发/内存/构建是否最新（历史上这个签名出现过
        # 一次，根因是预检跑在了错误的构建上——见上面 set_asan 的注释）。
        if flaky0:
            print(f"预检不可复现：{flaky0} —— 首跑失败、复跑通过。"
                  f"**不要**据此改探针：先查这一档跑在哪份构建上、机器当时多忙。")
        if blind0 != len(flaky0):
            print(f"{blind0 - len(flaky0)} 个探针在干净构建上稳定失败——"
                  f"先修探针，再谈负对照")
        return 1
    if a.preflight_only:
        return 1 if blind0 else 0
    _t_run = _time.time()

    try:
        for m in muts:
            _t_m = _time.time()
            plist = patches_of(m)
            rels = [rel for rel, _, _ in plist]
            # `wanted` 必须在**建之前**算：它同时决定"建哪些目标"。
            wanted = set(m.get("probes", [])) | set(m.get("blind", []))
            if not wanted:
                # 登记为 uncatchable 的变异（没有任何探针可挂）：不 apply、不建、不跑。
                # 这与旧行为**逐字等价**——旧版建完也一条探针都不跑，而汇总里
                # `if m.get("uncatchable")` 排在 build_fail 检查之前，连"它编不过"
                # 都是吞掉的。锚点失配另有预检兜底（对所有变异核，含这一类）。
                print(f"\n=== 变异 {m['name']}：整条已登记压不到，不建不跑")
                results[m["name"]] = {}
                continue
            tgts = None if a.full_build else targets_for(wanted, tmp)
            print(f"\n=== 变异 {m['name']}：{m['claim']}"
                  + ("" if a.instrumented else
                     (f"\n  只建：{' '.join(tgts)}" if tgts
                      else "\n  建全部（探针认不全）")))
            try:
                if a.instrumented:
                    # **插桩档：不改源码、不重建**，只把要激活的变异名塞进环境。
                    # 没插桩的变异必须**点名**，绝不能混进"跑过了"里——那正是
                    # §5 记的"零工作量也算通过"。它们留给源码变异通道单独跑。
                    if m["name"] not in instr_ids:
                        not_instr.append(m["name"])
                        print("  · 未插桩 ⇒ 本档跳过（留给源码变异通道）")
                        continue
                    os.environ["LUACPP_MUT"] = m["name"]
                else:
                    apply_mut(m, ROOT)
                    r = subprocess.run(["ninja", "-C", ASAN, f"-j{a.jobs}"]
                                       + (tgts or []),
                                       capture_output=True, text=True,
                                       timeout=int(CFG.get("negctl.build_timeout_s",
                                                           3600)))
                    if r.returncode != 0:
                        errs = [l for l in r.stdout.split("\n") if "error:" in l]
                        print("  重建失败：\n" + "\n".join(errs)[:800])
                        # **绝不能记成"抓到"**。旧版记的是 {"build": "FAIL"}，而汇总
                        # 里 `missed = [k for k, v in r.items() if not v]` 见它值为真
                        # ⇒ missed 为空 ⇒ 打印"全部探针响应 ✓"。一条**编不过**的变异
                        # 根本没产出可运行的程序，任何探针都不可能响——它是假对照，
                        # 与本工具立身要防的"不可能失败的检查"同类，而且更隐蔽。
                        build_fail[m["name"]] = (errs[0][:160] if errs
                                                 else "（无 error 行）")
                        results[m["name"]] = None
                        continue
                touched[m["name"]] = rels

                def one_pass(label: str) -> dict:
                    caught = {}
                    for name, cmd, _ in probes(tmp):
                        if name not in wanted:
                            continue
                        if cmd is None:
                            p = CFG.probe(name)
                            net = p["net"] + ".py"
                            seeds = p.get("seeds", a.seeds)
                            per = p.get("per", a.per)
                            env = probe_env(name)
                            if p.get("vmflags"):
                                env["VMFLAGS"] = " ".join(p["vmflags"])
                            env.update(p.get("env", {}))
                            cmd = [sys.executable, os.path.join(HERE, net),
                                   f"--seeds={seeds}", f"--per={per}"]
                            rc, out = run(cmd, env=env, timeout=PROBE_TIMEOUT)
                        elif cmd[0] == "caps":
                            rc, out = run_caps(
                                os.path.join(ASAN, "vmdriver"), cmd[1],
                                cmd[2] if len(cmd) > 2 else None)
                        else:
                            # tool 类探针（跑仓库里的 Python 判据工具）由 probe_env
                            # 指到 asan 树；其余探针的 cmd 本身就是 build-asan 里的
                            # 可执行文件，env 为 None（继承当前环境）。
                            rc, out = run(cmd, env=probe_env(name),
                                          timeout=PROBE_TIMEOUT)
                        want = ("blind" not in m
                                or name not in m.get("blind", []))
                        # miss_why：报名"这张探针本来就抓不到这个机制"（附原因）。
                        # 报名要写清为什么，且**它响的时候照样打印**（只是不算盲区）
                        # ——悄悄少一条判据与悄悄多一条判据一样糟（AGENTS §1.3）。
                        why = m.get("miss_why", {}).get(name) or \
                              ("**整条变异已登记为压不到**：" + m["uncatchable"]
                               if "uncatchable" in m else None)
                        ok = (rc != 0) == want or bool(why and rc == 0)
                        caught[name] = ok
                        tag = ("抓到" if rc != 0 else "漏了") if want else \
                              ("如期变瞎" if rc == 0 else "不该还响!")
                        if why and rc == 0:
                            tag = "如期漏（已报名）：" + why
                        print(f"  {'✓' if ok else '✗ 盲区':4s} {name}：{tag}"
                              f"（退出 {rc}）{label}")
                        if not ok:
                            print("     输出尾部: "
                                  + out.strip()[-160:].replace("\n", " / "))
                    return caught

                caught = one_pass("")
                # **判为"漏"的必须复跑一遍。** 盲区是这套工具最重的结论——它说
                # "这条机制没有任何网会响"。而它可能只是**不可复现**：长跑里的
                # 构建状态、机器负载、上一轮的残留都可能让它翻脸。把 flaky 记成
                # 盲区，比漏一条盲区严重得多：前者会让人去"补探针"或"登记
                # uncatchable"，把一个不存在的问题写进台账。
                # 现场：111 条的 A/B 里 `load-sheb-keeps-newline` 两条探针全漏，
                # 单独跑、11 条切片跑都是全抓到。原因至今没定位，所以先让工具
                # 自己抓得住，而不是再猜第四个假设。
                hard = [n for n, v in caught.items() if not v]
                if hard:
                    print(f"  · {len(hard)} 条判为漏 ⇒ 复跑核可复现性")
                    again = one_pass("（复跑）")
                    flaky = [n for n in hard if again.get(n) != caught.get(n)]
                    if flaky:
                        flaky_mut[m["name"]] = flaky
                        print(f"  !! 不可复现：{flaky}"
                              " ⇒ 不记盲区，本轮判红（结论不可信，请重跑并查因）")
                results[m["name"]] = caught
            finally:
                if a.instrumented:
                    # 插桩档没碰过源码，也没什么可还原的；**必须清掉
                    # LUACPP_MUT**，否则下一条变异继承上一条的激活态——那等于
                    # 两条变异同时生效，而"谁抓住"就不再对应任何登记过的机制。
                    os.environ.pop("LUACPP_MUT", None)
                else:
                    for rel in rels:  # 认权威快照，不认"我以为的原始内容"
                        open(os.path.join(ROOT, rel), "w",
                             encoding="utf-8").write(snapshot[rel])
                # 每条变异的耗时打在日志里：分片并行的**负载均衡**只能靠这个看
                # （实测有一次一个分片 402s、另两个 45s，全被一条拖住）。
                _dt_m = _time.time() - _t_m
                print(f"  · 本条耗时 {_dt_m:.1f}s"
                      + ("  ← 异常慢，查它" if _dt_m > 60 else ""))
                # 这里**不再重建**（原来每条变异收尾都全量建一次）。按需建之后，
                # 下一条变异会自己把它要的目标建出来，而 ninja 按 mtime 判定：
                # 还原写回文件 ⇒ 时间戳变 ⇒ 依赖它的目标必然重编，不会拿旧二进制。
                # 收尾统一建一次全量（见下面的 finally），树的可执行文件才回到干净态。
    except KeyboardInterrupt:
        print("\n中断——正在恢复源码…")
        os.environ.pop("LUACPP_MUT", None)
        for rel, text in snapshot.items():
            open(os.path.join(ROOT, rel), "w", encoding="utf-8").write(text)
        raise
    finally:
        # 插桩档全程没改过源码、也没重建过任何东西 ⇒ 不需要收尾补全量。
        # 少这一层不是省事：它让"插桩档不碰工作树"成为**可验证的**性质
        # （跑完 `git status --porcelain src/` 必须为空）。
        if not a.instrumented:
            # 本轮只建了探针要用的目标 ⇒ 离开循环时必须把整棵树补全，否则下一个
            # 用 build-asan/ 的人（包括 memcap.py、手工复现）会看到上一轮变异留下的
            # 旧可执行文件。走 finally 是为了中断时也补。失败只打印不抛：它不该
            # 掩盖本轮的盲区结论（那比一棵没建干净的树更值得看）。
            rb = subprocess.run(["ninja", "-C", ASAN, f"-j{a.jobs}"],
                                capture_output=True,
                                timeout=int(CFG.get("negctl.build_timeout_s",
                                                    3600)))
            if rb.returncode != 0:
                print("!! 收尾的全量重建失败（build-asan/ 可能还留着变异的产物）：\n"
                      + (rb.stdout or b"").decode(errors="replace")[-600:])

    # **收尾自查**：跑完必须一个字节都不差。本工具的全部价值是"没有检查会白过"，
    # 所以它自己改过的东西没还原干净时，绝不能报"全部有网响应"。
    dirty = [rel for rel, text in snapshot.items()
             if open(os.path.join(ROOT, rel), encoding="utf-8").read() != text]
    if dirty:
        for rel in dirty:
            open(os.path.join(ROOT, rel), "w",
                 encoding="utf-8").write(snapshot[rel])
        print(f"!! 收尾发现这些文件没还原干净（已强制复原）：{dirty}\n"
              f"   本轮结论不可信：请重跑，并查为什么 finally 没写回去")
        return 3

    if flaky_mut:
        print(f"\n!! {len(flaky_mut)} 条变异的判定**不可复现**：")
        for k, v in sorted(flaky_mut.items()):
            print(f"   {k:38s} {v}")
        print("   ⇒ 本轮结论不可信。这些既不算盲区也不算通过，先查因。")
    print(f"（本轮变异执行耗时 {_time.time() - _t_run:.1f}s）")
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
            # 三种"没有结果"，必须分开报：
            #   * 整条登记为压不到（probes 为空，压根不跑）；
            #   * **本档没插桩**（模板表达不了）——它由源码通道负责，不是盲区；
            #   * 构建失败/中断（真出事）。
            # 把第二种混进第三种，本档就会**永远红**（43 条 × 每条算一处盲区），
            # 而它其实是正常的分工；把第三种混进第二种，就等于把"没跑"伪装成
            # "跑过且认了"（那是更糟的方向）。
            if m.get("uncatchable"):
                print(f"  {m['name']:22s} 整条已登记压不到（不跑）："
                      f"{m['uncatchable']}")
            elif m["name"] in not_instr:
                print(f"  {m['name']:22s} 本档未插桩 ⇒ 跳过（源码通道负责）")
            else:
                print(f"  {m['name']:22s} 未跑成（构建失败/中断？）")
                blind += 1
            continue
        if m["name"] in build_fail:
            blind += 1
            print(f"  {m['name']:22s} 变异编不过 ⇒ **假对照**（没有任何程序可跑，"
                  f"探针不可能响）：{build_fail[m['name']]}")
            continue
        if m["name"] in flaky_mut:
            # 复跑不一致 ⇒ 既不是盲区也不是通过。**绝不能记盲区**：那会让人去
            # "补探针"或"登记 uncatchable"，把一个不存在的问题写进台账。
            blind += 1
            print(f"  {m['name']:22s} **判定不可复现**（复跑结果不同）⇒ 不记盲区，"
                  f"本轮判红：{flaky_mut[m['name']]}")
            continue
        missed = [k for k, v in r.items() if not v]
        if missed and len(missed) == len(r):
            blind += 1
            print(f"  {m['name']:22s} **无人抓到**（{len(r)} 条探针全漏）")
        elif missed:
            # 另一条探针抓到了 ⇒ 不算盲区；但漏的那条是**弱检查**，值得单独列出来
            partial.append((m["name"], missed))
            print(f"  {m['name']:22s} 部分漏：{' '.join(missed)} 没抓到"
                  f"（其余探针抓到了 ⇒ 不是盲区，但那条探针弱）")
        else:
            print(f"  {m['name']:22s} 全部探针响应 ✓")
    print("==========================================")
    if not_instr:
        # **未插桩的变异必须点名**（否则"本档跳过了 43 条"这件事会被读成
        # "它们都通过了"）——但它们**不是盲区**：模板表达不了的形状由源码通道
        # 跑，两档结论合起来才是全量。所以这里只点名、不计数、不判红。
        # 判红的是 `blind`（构建失败 / 无人抓到 / 判定不可复现）。
        print(f"!! {len(not_instr)} 条变异本档**未插桩**（模板表达不了，"
              f"由源码通道负责）：")
        print(f"   {sorted(not_instr)[:10]}{' …' if len(not_instr) > 10 else ''}")
    if a.emit_verdicts:
        # 给父进程/A/B 门的机器可读出口。**必须在 `partial` 打印之前写**，
        # 否则中途任何 print 异常会让判定丢失，父进程只能看到"子进程没交卷"。
        with open(a.emit_verdicts, "w", encoding="utf-8") as fh:
            json.dump({"results": results, "build_fail": build_fail,
                       "partial": partial, "blind": blind,
                       "flaky": {k: v for k, v in flaky_mut.items()},
                       "not_instrumented": sorted(not_instr),
                       "instrumented": bool(a.instrumented),
                       "uncatchable": sorted(m["name"] for m in muts
                                             if m.get("uncatchable"))},
                      fh, ensure_ascii=False, sort_keys=True)
    if partial:
        print(f"{len(partial)} 条变异有**弱探针**（别的网抓到了，这条没抓到）：")
        for name, missed in partial:
            print(f"  {name:22s} 漏：{' '.join(missed)}")
        print("⇒ 不算盲区，但那条探针该收紧（否则它给的是假信心）")
    if blind:
        print(f"{blind} 处盲区：这些机制被摘掉后**没有任何网**会响")
        return 1
    extra = (f"（本档另跳过 {skipped_here} 条已由插桩档覆盖的变异）"
             if skipped_here else "")
    print("每个被摘掉的机制都有网响应" + extra)
    return 0


if __name__ == "__main__":
    sys.exit(main())
