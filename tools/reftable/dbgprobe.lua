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

-- ===== require "debug" =====
show("require-debug", require("debug") == debug)
show("loaded-debug", package.loaded.debug == debug)
print("DONE")
