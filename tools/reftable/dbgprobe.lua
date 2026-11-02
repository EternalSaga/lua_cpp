-- debug 内省面的对拍探针。
--
-- **两侧跑同一份源码**：方言把"变量索引/上值索引"翻到 0-based（DIALECT §3），
-- 所以这里用 `IDX` 表示索引基，跑参考侧时 sed 成 1、跑本侧时是 0。这一处
-- sed 就是 M8 转换器要做的机械平移的样本。
-- 其余刻意保持**索引无关**的写法：不用 select(i,...)、不用 t[#t+1]、
-- 不用 s:sub(a,b)（都跟着基变），要取子串一律用 :match。
local IDX = 0 -- 本侧方言；参考侧 sed 成 1

-- 把变长实参按位置拼成 "a|b|c"（不用 select(i,...)，那个跟着基变）
local function L(...)
  local n = select('#', ...)
  local a, b, c, d, e, f, g, h, i, j, k, l, m, o = ...
  local out = ""
  local function add(x)
    if #out > 0 then out = out .. "|" end
    out = out .. tostring(x)
  end
  if n >= 1 then add(a) end
  if n >= 2 then add(b) end
  if n >= 3 then add(c) end
  if n >= 4 then add(d) end
  if n >= 5 then add(e) end
  if n >= 6 then add(f) end
  if n >= 7 then add(g) end
  if n >= 8 then add(h) end
  if n >= 9 then add(i) end
  if n >= 10 then add(j) end
  if n >= 11 then add(k) end
  if n >= 12 then add(l) end
  if n >= 13 then add(m) end
  if n >= 14 then add(o) end
  return "#" .. n .. "\t[" .. out .. "]"
end
local function show(tag, ...) print(tag .. "\t" .. L(...)) end
local function e(f)
  local ok, a = pcall(f)
  return ok and ("OK|" .. tostring(a)) or ("ERR|" .. tostring(a))
end
-- 只取第一个返回值（避免多返回值摊进后面的参数）
local function one(...) local a = ... return a end

-- ===== getregistry =====
show("reg-type", type(debug.getregistry()))
show("reg-same", debug.getregistry() == debug.getregistry())
show("reg-loaded", debug.getregistry()._LOADED == package.loaded)

-- ===== getmetatable / setmetatable =====
show("mt-str", type(debug.getmetatable("")))
show("mt-num", tostring(debug.getmetatable(1)))
show("mt-nil", e(function() return debug.getmetatable() end))
do
  local blocked = setmetatable({}, {__metatable = "LOCK"})
  show("lua-gmt", e(function() return getmetatable(blocked) end))
  show("dbg-gmt", type(debug.getmetatable(blocked)))
  local mt2 = {__index = function() return 7 end}
  show("dbg-smt-ret", debug.setmetatable(blocked, mt2) == blocked)
  show("after-smt", blocked.anything)
  show("dbg-gmt2", debug.getmetatable(blocked) == mt2)
  show("smt-nil", type(debug.setmetatable(blocked, nil)))
  show("smt-bad", e(function() return debug.setmetatable({}, 5) end))
  show("smt-bad2", e(function() return debug.setmetatable({}, "x") end))
  show("smt-noarg", e(function() return debug.setmetatable({}) end))
  -- 类型元表（G->mt[type]）：数字与字符串各试一次，**存回原值**
  local strmt = debug.getmetatable("")
  debug.setmetatable(1, {__tostring = function() return "NUM" end})
  show("num-tostring", tostring(1))
  show("num-concat", "" .. 1)
  debug.setmetatable(1, nil)
  show("num-after", tostring(1))
  debug.setmetatable("", {__tostring = function() return "STR" end})
  show("str-tostring", tostring("a"))
  debug.setmetatable("", strmt)
  show("str-after", tostring("a"))
  show("str-index-back", ("a"):upper())
end

-- ===== getinfo：函数形态 =====
local function named(a, b, ...) end
do
  local i = debug.getinfo(named, "SnulftL")
  show("gi-named", i.source, i.short_src, "what=" .. i.what,
       "linedefined=" .. i.linedefined,
       "lastlinedefined=" .. i.lastlinedefined, i.nups, i.nparams, i.isvararg,
       i.istailcall, i.extraargs, i.namewhat, i.name, type(i.activelines))
  show("gi-named-f", type(i.func), i.func == named)
  local cnt = 0
  for _ in pairs(i.activelines) do cnt = cnt + 1 end
  show("gi-named-L-n", cnt)
  local c = debug.getinfo(print, "SunlfLt")
  show("gi-C", c.source, c.short_src, "what=" .. c.what,
       "linedefined=" .. c.linedefined,
       "lastlinedefined=" .. c.lastlinedefined, c.nups, c.nparams, c.isvararg,
       "currentline=" .. c.currentline,
       type(c.activelines), c.namewhat, c.istailcall)
  show("gi-lightc-nups", debug.getinfo(type, "u").nups)
  show("gi-vararg", debug.getinfo(named, "u").isvararg,
       debug.getinfo(function(a) return a end, "u").isvararg)
  local slf = debug.getinfo(1, "Snl")
  show("gi-self", slf.what, slf.namewhat, slf.name, slf.short_src,
       slf.currentline > 0)
  show("gi-oob", debug.getinfo(99), select('#', debug.getinfo(99)))
  show("gi-bad-opt", e(function() return debug.getinfo(1, "Q") end))
  show("gi-gt", e(function() return debug.getinfo(1, ">f") end))
  show("gi-gt2", e(function() return debug.getinfo(named, ">S") end))
  show("gi-empty-opt", e(function() return debug.getinfo(1, "") end))
  show("gi-noargs", e(function() return debug.getinfo() end))
  show("gi-bad-level", e(function() return debug.getinfo({}) end))
  show("gi-num-str", e(function() return debug.getinfo("1", "S").what end))
  show("gi-fn-as-level", type(debug.getinfo(named, "S")))
  show("gi-neg-level", debug.getinfo(-1))
  local m = debug.getinfo(1, "S")
  show("gi-main", "what=" .. m.what, "linedefined=" .. m.linedefined,
       "lastlinedefined=" .. m.lastlinedefined, m.source)
  -- 名字：从调用者的字节码推（local/field/method/global 四种形状）
  local function lvl1() return debug.getinfo(1, "n") end
  local r = lvl1()
  show("gi-name-local", r.name, r.namewhat)
  local T = {}
  function T.m() return debug.getinfo(1, "n") end
  local r2 = T.m()
  show("gi-name-field", r2.name, r2.namewhat)
  local r3 = T:m()
  show("gi-name-method", r3.name, r3.namewhat)
  show("gi-name-global", (function()
    local q = debug.getinfo(2, "n")
    return q.name, q.namewhat
  end)())
  -- 尾调用帧：不给名字，且 istailcall 为真
  local function tailer() return debug.getinfo(1, "ntlS") end
  local function caller() return tailer() end
  local rt = caller()
  show("gi-tail", rt.istailcall, rt.namewhat, rt.name, rt.what)
  local function nontail()
    local x = tailer()
    return x
  end
  local rn = nontail()
  show("gi-nontail", rn.istailcall, rn.namewhat, rn.name)
  -- __call：extraargs（参考的 CIST_CCMT）
  local callable = setmetatable({}, {__call = function(_, ...)
    return debug.getinfo(2, "nt")
  end})
  local rc = callable()
  show("gi-call", rc.name, rc.namewhat, rc.extraargs)
end

-- ===== getlocal / setlocal =====
do
  local function f(a, b)
    local c = 1
    local d = {x = a}
    local acc = ""
    for n = IDX, IDX + 5 do
      local nm = debug.getlocal(1, n)
      acc = acc .. "," .. tostring(nm)
    end
    return acc
  end
  show("loc-names", f(10, 20))
  local function g(...)
    local acc = ""
    for n = -1, -3, -1 do acc = acc .. "," .. tostring(debug.getlocal(1, n)) end
    return acc
  end
  show("loc-vararg", g(7, 8, 9))
  local function h(a)
    local n = debug.setlocal(1, IDX, 42)
    return n, a
  end
  show("setlocal", h(1))
  local function h2(a) return debug.setlocal(1, IDX + 90, 42) end
  show("setlocal-oob", h2(1))
  show("getlocal-fn", debug.getlocal(f, IDX), debug.getlocal(f, IDX + 1),
       debug.getlocal(f, IDX + 2), debug.getlocal(f, IDX + 90))
  local nmC, vC = debug.getlocal(0, IDX)
  show("getlocal-C", nmC, type(vC))
  show("getlocal-bad", e(function() return debug.getlocal(99, IDX) end))
  show("setlocal-noval", e(function() return debug.setlocal(1, IDX) end))
  -- 值真的读得到（不只是名字）
  local function vals(a, b)
    local acc = ""
    for n = IDX, IDX + 1 do
      local nm, v = debug.getlocal(1, n)
      acc = acc .. nm .. "=" .. tostring(v) .. ";"
    end
    return acc
  end
  show("loc-vals", vals("x", "y"))
end

-- ===== 上值 =====
do
  local up = 1
  local function cl() return up end
  show("uv-name", one(debug.getupvalue(cl, IDX)))
  local _, uv1 = debug.getupvalue(cl, IDX)
  show("uv-value", uv1)
  show("uv-set", debug.setupvalue(cl, IDX, 99), up)
  show("uv-after", cl())
  show("uv-oob", select('#', debug.getupvalue(cl, IDX + 90)))
  show("uv-set-oob", select('#', debug.setupvalue(cl, IDX + 90, 1)))
  show("uv-C", select('#', debug.getupvalue(print, IDX)))
  local co = function() end
  show("uv-none", select('#', debug.getupvalue(co, IDX)))
  show("upid-nil", debug.upvalueid(print, IDX), select('#', debug.upvalueid(print, IDX)))
  show("upid-type", type(debug.upvalueid(cl, IDX)))
  local up2 = 2
  local function cl2() return up2 end
  show("upid-diff", debug.upvalueid(cl, IDX) == debug.upvalueid(cl2, IDX))
  debug.upvaluejoin(cl, IDX, cl2, IDX)
  show("join-share", cl(), cl2())
  up2 = 5
  show("join-share2", cl(), cl2())
  show("upid-same", debug.upvalueid(cl, IDX) == debug.upvalueid(cl2, IDX))
  show("join-bad", e(function() return debug.upvaluejoin(cl, IDX + 90, cl2, IDX) end))
  show("join-C", e(function() return debug.upvaluejoin(print, IDX, cl2, IDX) end))
  show("join-C2", e(function() return debug.upvaluejoin(cl, IDX, print, IDX) end))
  -- **负数上值索引**：两侧都判"无效"（参考 cast_uint(n)-1u 的比较、本侧 n<1），
  -- 所以方言**不平移**负数。DIALECT §3 那两行的后半句钉在这里。
  local negn = select('#', debug.getupvalue(cl, -1))
  local negs = select('#', debug.setupvalue(cl, -1, 1))
  show("uv-neg-index", negn, negs, tostring(debug.upvalueid(cl, -1)))
  show("uv-bad-arg", e(function() return debug.getupvalue(5, IDX) end))
  show("uv-bad-n", e(function() return debug.getupvalue(cl, "x") end))
  show("setuv-noval", e(function() return debug.setupvalue() end))
  -- 两个上值的闭包：顺序与名字
  local p1, p2 = 1, 2
  local function two() return p1 + p2 end
  show("uv-nups", debug.getinfo(cl, "u").nups, debug.getinfo(two, "u").nups,
       debug.getinfo(print, "u").nups)
  -- 上值名与值：**每个调用单独取**（多返回值当尾参会摊开，L() 的 #n 就没法比）
  local t0n, t0v = debug.getupvalue(two, IDX)
  local t1n, t1v = debug.getupvalue(two, IDX + 1)
  local t2n, t2v = debug.getupvalue(two, IDX + 2)
  show("uv-two", t0n, t0v, t1n, t1v, t2n, t2v)
  local cn, cv = debug.getupvalue(cl, IDX)
  show("uv-cl", cn, cv)
end

-- ===== traceback =====
do
  local function deep3() return debug.traceback("MSG", 0) end
  local function deep2() return deep3() end
  local function deep1() return deep2() end
  local tb = deep1()
  print("tb<")
  for line in (tb .. "\n"):gmatch("([^\n]*)\n") do print("  |" .. line) end
  print("tb>")
  show("tb-nonstring", type(debug.traceback({})), debug.traceback({}) ~= nil)
  show("tb-bool", type(debug.traceback(true)))
  show("tb-num", debug.traceback(1/3, 0):match("^[^\n]*"))
  show("tb-nil", debug.traceback(nil, 0):match("^[%w :]+"))
  show("tb-as-handler", e(function()
    return xpcall(function() error("boom") end, debug.traceback)
  end))
  -- **不是尾递归**：`return rec(n-1)` 会复用帧，栈深永远只有几层，
  -- "(skipping N levels)" 那条折叠分支压根进不去
  local function rec(n)
    if n == 0 then return debug.traceback("DEEP", 0) end
    local r = rec(n - 1)
    return r
  end
  local long = rec(40)
  show("tb-skip", long:match("%(skipping %d+ levels%)"))
  local nlines = 0
  for _ in long:gmatch("\n") do nlines = nlines + 1 end
  show("tb-lines", nlines)
  show("tb-tail", (function()
    local function t() return debug.traceback("T", 0) end
    local function c2() return t() end
    local s = c2()
    return s:find("tail calls") ~= nil
  end)())
  -- **第 0 行的帧**（这一格钉 lauxlib addinfo 的判据）。参考写的是
  -- `if (ar.currentline <= 0)` 判"没有行信息"，而它 1-based ⇒ 行 0 永不出现，
  -- 那个测试同时兼着两件事。本方言行号 0-based、哨兵是 -1（DIALECT §3），
  -- 于是第 0 行是**真行**，`<= 0` 会把 `TB0LINE:0: in local 'g'` 打成
  -- `TB0LINE: in local 'g'`（整个 `:0` 没了）。
  -- chunk 名用 `TB0LINE` 这个标记：dbgdiff 两侧都把它归一成 CHUNK，
  -- 于是 `CHUNK:0` 走既有的 +1 映射（**不新增映射规则**，映射仍是四条）。
  show("tb-line0", (function()
    -- 刻意**不用尾调用**：`return g()` 会把 main chunk 的帧换成
    -- `in function <...:N>`，那个 `<...:N>` 形态不在映射的四条里，
    -- 网会报一条假差集。用 `local r = g()` 让帧落在 `in local 'g'` 上，
    -- 打印出来的就只有 `TB0LINE:<行号>` 一种形态，走既有的 CHUNK: +1。
    local src = "local function g() error('L0') end\nlocal r = g()\nreturn r"
    local f = assert(load(src, "=TB0LINE"))
    local ok, tb = xpcall(f, debug.traceback)
    -- 捕获**连 chunk 名一起**（`TB0LINE:0`，不是光 `0`）：dbgdiff 的行号映射
    -- 认的是 `CHUNK:<n>` 这个形态，只打数字的话映射找不到锚点，两侧就都按字面
    -- 比 ⇒ 报一条假差集（实测踩过）。
    return tostring(ok) .. "|" .. tostring(tb:match("(TB0LINE:%-?%d+): in local"))
  end)())
  -- 默认 level：自己是 L1 ⇒ 从 1 数起，所以**不含** traceback 自己的 C 帧
  local dflt = debug.traceback("D")
  show("tb-default", dflt:match("^D\nstack traceback:") ~= nil,
       dflt:find("%[C%]") ~= nil)
end

-- ===== 协程线程参数 =====
do
  local co = coroutine.create(function(a, b)
    local c = a + b
    coroutine.yield("in-co")
    return c
  end)
  coroutine.resume(co, 3, 4)
  show("co-getinfo", debug.getinfo(co, 1, "Snl").what,
       debug.getinfo(co, 1, "Snl").namewhat, debug.getinfo(co, 2))
  show("co-getlocal", one(debug.getlocal(co, 1, IDX)),
       one(debug.getlocal(co, 1, IDX + 1)), one(debug.getlocal(co, 1, IDX + 2)))
  local nm, v = debug.getlocal(co, 1, IDX)
  show("co-getlocal-val", nm, v)
  show("co-setlocal", debug.setlocal(co, 1, IDX, 100),
       one(debug.getlocal(co, 1, IDX)))
  local nm2, v2 = debug.getlocal(co, 1, IDX)
  show("co-setlocal-check", nm2, v2)
  show("co-traceback", (debug.traceback(co, "M", 0):gsub("\n", "/")))
  show("co-traceback0", (debug.traceback(co, "M"):gsub("\n", "/")))
  show("co-getinfo-oob", debug.getinfo(co, 99))
  show("co-getlocal-oob", e(function() return debug.getlocal(co, 99, IDX) end))
  coroutine.resume(co)
  show("co-dead", debug.getinfo(co, 1, "S") == nil, coroutine.status(co))
  show("main-is-thread", type(debug.getinfo(coroutine.running(), 1, "S")))
end

-- ===== uservalue =====
show("uv-get", debug.getuservalue(1), select('#', debug.getuservalue(1)))
show("uv-set", e(function() return debug.setuservalue(1, {}) end))
show("uv-set-badn", e(function() return debug.setuservalue(1, {}, "x") end))
show("uv-get-badn", e(function() return debug.getuservalue(1, "x") end))

-- ===== 钩子（波 2c）=====
-- 每一段都盯着一条机制：事件序列（五类）、行号口径（trace_exec 前移 pc）、
-- 变参推迟到 VARARGPREP、计数与重置、ftransfer/ntransfer（含 C 帧结果落点）、
-- 钩子里报错后 allowhook 的还原、钩子不许重入、_HOOKKEY 的弱键自指形状、
-- 钩子里 yield 的文案、报错名走 "hook"/"?"。
do
  local ev = ""
  local function rec(event, line)
    ev = ev .. event .. " currentline=" .. tostring(line) .. " "
  end
  local function off() debug.sethook() end

  -- 1. line 钩子：换行才发、回跳也发（oldpc 的两条判据）
  debug.sethook(function (a, b) rec(a, b) end, "l")
  local x = 0
  for i = 1, 3 do x = x + 1 end
  off()
  show("hk-line-loop", ev)

  -- 2. call/return：Lua 函数与 C 函数；开头那对是 sethook 自己那次 C 调用
  --    返回时发的（参考同形，别当噪声删）
  ev = ""
  local function f2(a, b) return a + b end
  local function f3(a) return f2(a, 1) end
  debug.sethook(function (a, b) rec(a, b) end, "cr")
  f3(1)
  math.sin(1)
  off()
  show("hk-cr", ev)

  -- 3. tail call：被尾调用的 Lua 帧给 "tail call"，C 目标给 "call"
  ev = ""
  local function g2(n) if n == 0 then return 0 else return g2(n - 1) end end
  local function g3(n) if n == 0 then return math.sin(n) else return g3(n - 1) end end
  debug.sethook(function (a, b) rec(a, b) end, "crt")
  g2(2)
  g3(1)
  off()
  show("hk-tail", ev)

  -- 4. 变参函数：CALL 钩子推迟到 VARARGPREP。判据是**顺序**——call 必须排在
  --    被调函数体的第一条 line 之前（本侧第一版反了，就是这条抓出来的）
  ev = ""
  local function h4(...) return select('#', ...) end
  debug.sethook(function (a, b) rec(a, b) end, "cl")
  h4(1, 2, 3)
  off()
  show("hk-vararg", ev)

  -- 5. 钩子里 getinfo(2,"l") 看到的行号（pc 口径：trace_exec 前移一位、
  --    hook_call 的 ++/--）
  ev = ""
  debug.sethook(function (a)
    if a == "line" or a == "call" then
      ev = ev .. " " .. a .. " currentline=" .. tostring(debug.getinfo(2, "l").currentline)
    end
  end, "lc")
  local y = 1
  y = y + 1
  off()
  show("hk-pc", ev)

  -- 5b. 行钩子 + 函数调用返回：rethook 给调用者设 oldpc 的判据。
  --     `noop(); p = p + 1` 在同一行 ⇒ 返回后的那条指令**不该**再发一次 line
  --     事件（参考 rethook 的 oldpc 那半句在 `if (hookmask & MASKRET)` 之外，
  --     与 return 钩子开关无关）。摘掉它，oldpc 会留着"被调函数里"的旧值 ⇒
  --     多一次 line 事件。
  ev = ""
  local function noop() end
  debug.sethook(function (a, b) rec(a, b) end, "l")
  local p = 1
  noop(); p = p + 1
  noop()
  p = p + 1
  debug.sethook()
  show("hk-line-call", ev)

  -- 6. count 钩子：cap 决定密度；cap 大于总指令数 ⇒ 一次都不发
  for _, cap in ipairs({1, 4, 100, 4000}) do
    local c = 0
    debug.sethook(function () c = c + 1 end, "", cap)
    for i = 1, 100 do end
    off()
    show("hk-count", cap, c)
  end

  -- 7. gethook 的三返回值与掩码串（count 不占字符；认不出的字母静默无效）
  do
    local function hk() end
    debug.sethook(hk, "lcr", 7)
    local a, b, c = debug.gethook()
    show("hg-3", a == hk, b, c, select('#', debug.gethook()))
    debug.sethook(hk, "", 4)
    local _, b2, c2 = debug.gethook()
    show("hg-countonly", b2, c2)
    debug.sethook(hk, "x")
    local b3 = select(2, debug.gethook())
    show("hg-badmask", tostring(b3))
    debug.sethook()
    local d1, d2, d3 = debug.gethook()
    show("hg-off", tostring(d1), tostring(d2), tostring(d3), select('#', debug.gethook()))
    debug.sethook(hk, "", 2^24 - 1)
    local _, _, c4 = debug.gethook()
    show("hg-count-upper", c4)
    debug.sethook()
    show("hg-nilarg", select('#', debug.gethook(nil)))
  end

  -- 8. 参数检查的**判序**（先 mask 串后函数类型）与 count 缺席取 0
  show("hg-arg-num", e(function() debug.sethook(5) end))
  show("hg-arg-tbl", e(function() debug.sethook({}, 5) end))
  show("hg-arg-badcount", e(function() debug.sethook(print, "l", "x") end))
  show("hg-arg-floatcount", e(function() debug.sethook(print, "l", 1.5) end))
  show("hg-arg-nomask", e(function() debug.sethook(print) end))
  show("hg-arg-none", e(function() debug.sethook() end))
  show("hg-arg-badco", e(function() debug.sethook({}, print, "l") end))
  show("hg-arg-nummask", e(function() debug.sethook(print, 5) end))

  -- 9. ftransfer/ntransfer，并把值真读出来（C 帧结果落点的判据：本侧 CFn
  --    契约把结果写回 base，钩子边界上按参考的落点重摆，所以 getlocal 读到的
  --    必须还是那串结果）
  do
    local rep = ""
    local on = false
    local function hk(event)
      if not on then return end
      local ar = debug.getinfo(2, "ruS")
      local vals = ""
      for i = ar.ftransfer, ar.ftransfer + ar.ntransfer - 1 do
        local nm, v = debug.getlocal(2, i)
        vals = vals .. (vals == "" and "" or ",") .. tostring(nm) .. "=" .. tostring(v)
      end
      rep = rep .. event .. " ftransfer=" .. ar.ftransfer .. " ntransfer=" ..
            ar.ntransfer .. " [" .. vals .. "] "
    end
    debug.sethook(hk, "cr")
    on = true; math.sin(3); on = false
    show("tf-sin", rep)
    rep = ""
    on = true; table.concat({"a", "b"}, "x"); on = false
    show("tf-concat", rep)
    rep = ""
    local function foo(a, ...) return ... end
    on = true; foo(7, 8, 9); on = false
    show("tf-vararg", rep)
    rep = ""
    on = true; (function (...) return ... end)(1, 2, 3); on = false
    show("tf-vararg2", rep)
    rep = ""
    on = true; (function () end)(); on = false
    show("tf-zero", rep)
    rep = ""
    on = true; math.max(1, 2, 3); on = false
    show("tf-max", rep)
    off()
  end

  -- 10. 别的线程当目标
  do
    ev = ""
    local co = coroutine.create(function (a)
      debug.sethook(function (p, q) rec(p, q) end, "c")
      local z = a + 1
      debug.sethook()
      return z
    end)
    local ok, v = coroutine.resume(co, 1)
    show("ht-co", ok, v, ev)
    local g1, g2x, g3x = debug.gethook()
    show("ht-main-off", tostring(g1), tostring(g2x), tostring(g3x))
    local h1, h2, h3 = debug.gethook(co)
    show("ht-co-hook", tostring(h1), tostring(h2), tostring(h3))
  end

  -- 11. 钩子里报错被 pcall 吃掉之后，钩子必须还活着（allowhook 的还原）
  do
    local n = 0
    debug.sethook(function (p)
      n = n + 1
      if n > 1 then debug.sethook(); error("boom") end
    end, "l")
    local ok, msg = pcall(function () local q = 1; q = q + 1 end)
    show("he-caught", ok, tostring(msg):match("boom") ~= nil, n)
    debug.sethook()
    n = 0
    debug.sethook(function () n = n + 1 end, "l")
    local z = 1
    z = z + 1
    debug.sethook()
    show("he-alive", n > 0)
  end

  -- 12. 钩子里再调 Lua 函数：钩子不许重入（allowhook）。装不上的话这里是
  --     无限递归 ⇒ 直接炸栈，不是"数字不一样"
  do
    local n = 0
    local function helper() n = n + 1; return n end
    debug.sethook(function () helper(); helper() end, "l")
    local q = 1
    q = q + 1
    debug.sethook()
    show("hn-reentry", n)
  end

  -- 13. 钩子里关钩子（settraps/trap 的即时性）
  do
    local n = 0
    debug.sethook(function () n = n + 1; if n == 2 then debug.sethook() end end, "l")
    local a = 1
    a = a + 1
    a = a + 1
    debug.sethook()
    show("hn-self-off", n)
  end

  -- 14. RET 钩子在 __close **之后**（参考 moveresults 的 CIST_TBC 分支）
  do
    local order = ""
    local function closable()
      return setmetatable({}, {__close = function () order = order .. "close " end})
    end
    local function withclose()
      local c <close> = closable()
      return 5
    end
    debug.sethook(function (p) if p == "return" then order = order .. "ret " end end, "r")
    local v = withclose()
    debug.sethook()
    show("hc-order", order, v)
  end

  -- 15. 钩子函数是 C 函数且报参数错：报错名走 "hook"/"?"（参考的
  --     CIST_HOOKED 分支）。摘掉那条分支，这里就会从调用点推出 "pcall" 之类
  --     的名字。用**协程**隔离：钩子是线程局的，协程被这次报错打死就把它一起
  --     带走了，主线程不受影响（否则"关掉钩子"那一句自己又先触发一次事件）。
  do
    local co = coroutine.create(function ()
      debug.sethook(math.sin, "l")
      local v = 1
      v = v + 1
      return v
    end)
    local ok, msg = coroutine.resume(co)
    show("hn-errname", ok, tostring(msg):match("bad argument.*"))
    show("hn-errname-status", coroutine.status(co))
    local g1 = select(1, debug.gethook())
    show("hn-main-hook", tostring(g1))
  end

  -- 16. traceback 在钩子里（hooked 帧与钩子函数自己的帧怎么进栈轨迹）
  do
    local tb = ""
    debug.sethook(function (p)
      if p == "call" and tb == "" then tb = debug.traceback("M", 2) end
    end, "c")
    local function inner() end
    inner()
    debug.sethook()
    show("htb", (tb:gsub("\n", "/")))
  end

  -- 17. _HOOKKEY 的形状：弱键 + 元表就是自己（官方 db.lua 钉着），
  --     装钩子建条目、关钩子清条目。
  do
    local hk = debug.getregistry()._HOOKKEY
    local mt = debug.getmetatable(hk)
    show("hookkey", type(hk), type(mt), tostring(mt.__mode), mt == hk)
    local me = coroutine.running()
    debug.sethook(function () end, "l")
    show("hookkey-entry", hk[me] ~= nil)
    debug.sethook()
    show("hookkey-cleared", hk[me] == nil)
  end

  -- 18. **钩子里 yield 不成立**：参考的 hookf 用 lua_call（= luaD_callnoyield）
  --     调钩子函数 ⇒ 报"跨 C 边界"，且**没有位置前缀**（luaG_runerror 只在
  --     isLua(ci) 时加前缀，而此刻 ci 是 coroutine.yield 自己的 C 帧）。
  --     同一条判据的姊妹分支（"outside a coroutine"）此前修过，这条是漏改的源头。
  --     正因为不可 yield，参考那套 CIST_HOOKYIELD 簿记在本侧没有对应程序。
  do
    local co = coroutine.create(function ()
      debug.sethook(function (p)
        if p == "line" then return coroutine.yield() end
      end, "l")
      local v = 1
      return v
    end)
    local ok, msg = coroutine.resume(co)
    show("hy-yield", ok, tostring(msg), coroutine.status(co))
    local co2 = coroutine.create(function ()
      local r = "never"
      debug.sethook(function () r = tostring(coroutine.isyieldable()) end, "l")
      local v = 1
      debug.sethook()
      return r
    end)
    local ok2, v2 = coroutine.resume(co2)
    show("hy-isyieldable", ok2, v2)
  end

  -- 19. 钩子里报错的**位置前缀**：error() 走 luaL_where(level)，它取的是钩子
  --     函数自己的帧（不是被钩住那一帧）——与上面那条对照，两者机制不同。
  do
    local co = coroutine.create(function ()
      debug.sethook(function (p)
        if p == "call" then error("from hook") end
      end, "c")
      local function inner() end
      inner()
    end)
    local ok, msg = coroutine.resume(co)
    show("he-prefix", ok, tostring(msg):match("from hook") ~= nil,
         tostring(msg):match("^.-:") ~= nil)
  end
end

-- ===== chunkname 的渲染与三条截断分支（luaO_chunkid，波 3 才进得了网）=====
-- 波 2c 之前这一族**跑不到**：本网的 chunkname 只有驱动的 `@vm`（本侧）与临时文件
-- 路径（参考侧），两边都短，全部走"不截断"那一支（实测：把 45 改成 46 一格都不
-- 翻脸）。当时它只由 lex_tests 的 L8 钉着，而 L8 是**直接链 liblua.a** 的实测器。
-- 波 3 有了 load，就能从 Lua 侧造出任意 source ⇒ 三条截断分支（`=` 取前 59、
-- `@` 取后 56 冠 "..."、字符串包 [string "…"] 并保 45 字符）现在进网。
-- 边界格（45/46、59/60、56/57）是**照 lex_tests L8d 的来源写的**：那条断言曾把
-- 46 当期望值而参考其实是 45，所以这里两侧都点名生成，不靠推。
do
  local function vis(s) return (s:gsub("%c", "?")) end
  local function src_of(name)
    local f = assert(load("return 1", name))
    return vis(debug.getinfo(f, "S").short_src)
  end
  local long = string.rep("L", 80)
  show("cs-plain", src_of("plain"))
  show("cs-eq", src_of("=eq"))
  show("cs-at", src_of("@at.m1"))
  show("cs-bracket", src_of("[bracket]"))
  show("cs-eqparen", src_of("=(x)"))
  show("cs-bare-at", src_of("@"))
  show("cs-bare-eq", src_of("="))
  show("cs-str-long", src_of(long))                -- [string "…"] 保 45
  show("cs-eq-long", src_of("=" .. long))          -- = 取前 59
  show("cs-at-long", src_of("@" .. long))          -- @ 取后 56 冠 "..."
  show("cs-str-45", src_of(string.rep("E", 45)))
  show("cs-str-46", src_of(string.rep("E", 46)))
  show("cs-eq-59", src_of("=" .. string.rep("F", 59)))
  show("cs-eq-60", src_of("=" .. string.rep("F", 60)))
  show("cs-at-56", src_of("@" .. string.rep("G", 56)))
  show("cs-at-57", src_of("@" .. string.rep("G", 57)))
  show("cs-nl", src_of("a\nb"))
  show("cs-z", src_of("a\0b"))
  -- source 本身（**不**截断）：前缀 @/= 保留，字符串源就是源
  local f = assert(load("return 1", "@some/path.m1"))
  show("cs-source-at", vis(debug.getinfo(f, "S").source))
  local g = assert(load("return 1", string.rep("H", 70)))
  show("cs-source-long", vis(debug.getinfo(g, "S").source))
  local h = assert(load("return 1", "=(stdin)"))
  show("cs-source-eqparen", vis(debug.getinfo(h, "S").source))
end

-- ===== require "debug" =====
show("require-debug", require("debug") == debug)
show("loaded-debug", package.loaded.debug == debug)
print("DONE")
