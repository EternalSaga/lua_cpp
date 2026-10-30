-- vmdiff 参考侧 runner：读 .lua 文件，跑，按 tostring 规范打印返回值。
-- chunkname 固定 "@vm" 以匹配 vmdriver；--strict 前缀剥离（参考无方言）。
local path = assert(...)
local f = assert(io.open(path, "rb"))
local src = f:read("a")
f:close()
if src:sub(1, 9) == "--strict\n" then src = src:sub(10) end
-- 本侧 vmdriver 注册的 C 函数在参考侧的等价物（语义对齐）
setmt = setmetatable
create, resume, yield = coroutine.create, coroutine.resume, coroutine.yield
status, isyieldable = coroutine.status, coroutine.isyieldable
running, wrap = coroutine.running, coroutine.wrap
close = coroutine.close
local chunk, cerr = load(src, "@vm")
if not chunk then
  io.write("COMPILE\t", tostring(cerr), "\n")
  return
end
local res = table.pack(pcall(chunk))
if res[1] then
  for i = 2, res.n do io.write("OK\t", tostring(res[i]), "\n") end
else
  io.write("ERR\t", tostring(res[2]), "\n")
end
