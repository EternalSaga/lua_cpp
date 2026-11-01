#!/usr/bin/env python3
"""iogen — io 库差分语料（第十八张网 iodiff 的用例侧，M6 第八批）。

**两侧同一批用例、只差 `SEL0`**（0-based / 1-based 的 `select` 与表下标）。
io 库的位置参数只有 `f:seek` 的偏移（那是**数据**，不平移），所以没有
"位置实参映射"要做；但**表下标仍要 SEL0**——结果收集用的 `{pcall(...)}`
在方言里从 0 开始，写死 1 会跳掉第一个值。

四条"不比随机/不比机器"的纪律：
  * 临时文件名由 `os.tmpname()` 生成，**从不打印名字**；
  * `tostring(file)` 的地址交给 iodiff 的 norm 掩成 ADDR；
  * 错误消息里的 errno 文本两侧同源（strerror），逐字节比；
  * 文件内容只用确定的字节（含 `\0` 与 `\255`），不读宿主文件。

覆盖的规格（每一条都对应 liolib.c 的一段）：
  * 句柄的四个可观察面：`type`="userdata"、`io.type` 三态、`__name`="FILE*"、
    `__tostring` 的 "file (closed)"；
  * `io.open` 的 mode 校验（`[rwa]%+?b*`）与失败三元组 (nil,msg,errno)；
  * `g_write` 的数字/串混写、失败时**第四个返回值是已写字节数**；
  * `g_read` 的格式族（`n l L a`、数字计数、`*` 前缀）、多返回值的失败语义
    （前面的保留、失败那个变 nil）、`ferror` 换成 fileresult；
  * `read_number` 的 200 字节窗口（超长数字必须失败且只吃掉前缀）；
  * `seek` 的三个基准与 `setvbuf`/`flush`；
  * `io.lines` 的迭代器（含自动关文件的 toclose 分支与"file is already closed"）；
  * 默认输入/输出的 registry 槽与"标准文件关不掉"；
  * `__close`（`local f <close>`）与 `__gc`（`debug.setmetatable` 换成自定义
    `__gc` 后 collectgarbage 必须跑到它——这是 udata 三条机制的产品入口判据）。
"""
import argparse

SEP = "\x01"

PRELUDE = r"""
local SEP = "\1"
local SEL0 = @@SEL0@@

local function tag(v)
  local tv = type(v)
  if tv == "string" then return "h" .. SEP .. v .. SEP
  elseif tv == "number" then
    if math.type(v) == "integer" then
      return "i" .. SEP .. tostring(v) .. SEP
    end
    return "d" .. SEP .. tostring(v) .. SEP
  elseif tv == "boolean" then return "b" .. SEP .. tostring(v) .. SEP
  elseif v == nil then return "n" .. SEP .. SEP
  else return "t" .. SEP .. tv .. SEP end
end

local function show(...)
  local out, n = "", select("#", ...)
  for i = SEL0, SEL0 + n - 1 do out = out .. tag(select(i, ...)) end
  return out
end

local function err(m) return "X" .. SEP .. tostring(m) .. SEP end

local function emit(ok, ...)
  if not ok then return err((...)) end
  return "R" .. SEP .. show(...)
end

local function run_one(c)
  if c.e then return emit(pcall(c.e)) end
  if c.n == 0 then return emit(pcall(c.f)) end
  if c.n == 1 then return emit(pcall(c.f, c.a1)) end
  if c.n == 2 then return emit(pcall(c.f, c.a1, c.a2)) end
  return emit(pcall(c.f, c.a1, c.a2, c.a3))
end

-- 临时文件工具：名字从不进输出。
local function mk(content, mode)
  local name = os.tmpname()
  local f = assert(io.open(name, mode or "wb"))
  if content ~= nil then assert(f:write(content)) end
  assert(f:close())
  return name
end
local function slurp(name)
  local f = assert(io.open(name, "rb"))
  local s = f:read("a")
  assert(f:close())
  return s
end
local function rm(name) os.remove(name) end
"""


def cases() -> list[str]:
    out = []
    A = out.append

    # ---- 句柄的身份面 ----
    A("{e=function() return type(io.stdin), io.type(io.stdin) end}")
    A("{e=function() return io.type(io.stdout), io.type(io.stderr) end}")
    A("{e=function() return io.type(8), io.type({}), io.type(nil) end}")
    A('{e=function() return getmetatable(io.stdin).__name end}')
    A("{e=function() local f=assert(io.tmpfile()) "
      'local t=tostring(f):sub(SEL0, SEL0+4) == "file " '
      "local a=f:close() return t, a, tostring(f), io.type(f) end}")
    A("{e=function() local f=assert(io.tmpfile()) "
      "return pcall(f.close, f), pcall(f.close, f) end}")
    A("{e=function() return pcall(io.stdin.close) end}")
    A("{e=function() return io.close(io.stdin) end}")
    A("{e=function() local a,b = io.close(io.stdin) "
      "return a,b,io.type(io.stdin),tostring(io.stdin):sub(SEL0,SEL0+3) end}")
    A("{e=function() return io.close(io.stdout) end}")
    A("{e=function() return io.close(io.stderr) end}")

    # ---- open 的 mode 校验 / 失败三元组 ----
    A("{e=function() local n=os.tmpname() "
      "local r={} "
      "for k,v in pairs({rw='rw', rbp='rb+', rbk='r+bk', empty='', plus='+', "
      "b='b', ok1='r+b', ok2='r+', ok3='rb', ok4='w+b'}) do "
      "  local f,e,c = io.open(n, v) "
      "  if f then f:close(); f = 'open' else f = 'fail' end "
      "  r[k] = f .. ':' .. type(e) .. ':' .. type(c) "
      "end "
      "os.remove(n) "
      "return r.rw, r.rbp, r.rbk, r.empty, r.plus, r.b, "
      "r.ok1, r.ok2, r.ok3, r.ok4 end}")
    A('{f=io.open, n=1, a1="/nonexistent_m6_io_x"}')
    A('{f=io.open, n=2, a1="/nonexistent_m6_io_x", a2="r"}')

    # ---- 写：数字/串混写、默认输出句柄、失败三四元组 ----
    A("{e=function() local n=mk('', 'wb') local f=assert(io.open(n,'ab')) "
      "local a,b,c,d = f:write('x', 3450, '', -7, '\\0\\255') "
      "local size = f:seek('end') f:close() "
      "return type(a), size, slurp(n):byte(SEL0, SEL0+5) end}")
    A("{e=function() local n=mk('abc') local f=assert(io.open(n,'rb')) "
      "local a,b,c,d = f:write('whatever') "
      "local ok=f:close() return a,b,c,d,type(c),ok end}")
    A("{e=function() local n=mk('abc') local f=assert(io.open(n,'wb')) "
      "local a=f:write('') local b=f:seek('end') f:close() "
      "return a==f, a~=nil, b end}")

    # ---- 读：格式族与多返回值 ----
    A("{e=function() local n=mk('a line\\nanother line\\n1234\\n3.45\\n"
      "one\\ntwo\\nthree\\n') local f=assert(io.open(n,'rb')) "
      "local l1,l2,n1,n2,dummy = f:read('l','L','n','n') "
      "local l3 = f:read('l') local ok=f:close() "
      "return l1,l2,n1,n2,dummy,l3,ok end}")
    A("{e=function() local n=mk('a line\\nanother line\\n1234\\n3.45\\n"
      "one\\ntwo\\nthree\\n') local f=assert(io.open(n,'rb')) "
      "local l1,l2,n1,n2,c,l3,l4,dummy = "
      "f:read(7,'l','n','n',1,'l','l') "
      "f:close() return l1,l2,n1,n2,c,l3,l4,dummy end}")
    A("{e=function() local n=mk('a line\\nanother line\\n') "
      "local f=assert(io.open(n,'rb')) "
      "local l1,n1,n2,dummy = f:read('l','n','n','l') f:close() "
      "return l1,n1,n2,dummy end}")
    A("{e=function() local n=mk('') local f=assert(io.open(n,'rb')) "
      "local a,b,c = f:read(0), f:read(0), f:read('a') f:close() "
      "return a,b,c end}")
    A("{e=function() local n=mk('abc') local f=assert(io.open(n,'rb')) "
      "local a,b,c,d = f:read(), f:read(0), f:read(1), f:read(30000) "
      "f:close() return a,b,c,d end}")
    A("{e=function() local n=mk('\\xe4l\\0ou') "
      "local f=assert(io.open(n,'rb')) "
      "local a,b = f:read('a'), f:read('a') f:close() return a,b end}")
    A("{e=function() local n=mk('abc') local f=assert(io.open(n,'rb')) "
      "return pcall(f.read, f, 'x') end}")

    # ---- read_number 的前缀窗口与终止规则 ----
    A(r"""{e=function() local n=mk([[-
-12.3-	-0xffff+  .3|5.E-3X  +234e+13E 0xDEADBEEFDEADBEEFx
0x1.13Ap+3e
]]) local f=assert(io.open(n,'rb'))
      local r = {f:read('n'), f:read(1), f:read('n'), f:read(2),
                 f:read('n'), f:read(1), f:read('n'), f:read(1),
                 f:read('n'), f:read(1), f:read('n'), f:read(2),
                 f:read('n'), f:read(1)}
      f:close()
      return r[SEL0],r[SEL0+1],r[SEL0+2],r[SEL0+3],r[SEL0+4],r[SEL0+5],
             r[SEL0+6],r[SEL0+7],r[SEL0+8],r[SEL0+9],r[SEL0+10],
             r[SEL0+11],r[SEL0+12],r[SEL0+13] end}""")
    A("{e=function() local n=mk('.e+\\t0.e;\\t--;  0xX;\\n') "
      "local f=assert(io.open(n,'rb')) "
      "local a,b = f:read('n'), f:read(2) "
      "local c,d = f:read('n'), f:read(1) "
      "local e,f2 = f:read('n'), f:read(2) "
      "local g,h = f:read('n'), f:read(1) "
      "local i = f:read('n') f:close() "
      "return a,b,c,d,e,f2,g,h,i end}")
    A("{e=function() local s='1234' .. string.rep('0', 1000) "
      "local n=mk(s .. '\\n') local f=assert(io.open(n,'rb')) "
      "local a = f:read('n') local b = f:read('L') f:close() "
      "return a, b:match('^00*\\n$') ~= nil, #b end}")
    A("{e=function() local n=mk('   -0x.41p3  +5  .5z') "
      "local f=assert(io.open(n,'rb')) "
      "local a,b,c,d = f:read('n'),f:read('n'),f:read('n'),f:read(1) "
      "f:close() return a,b,c,d end}")

    # ---- seek / flush / setvbuf ----
    A("{e=function() local n=mk('0123456789') "
      "local f=assert(io.open(n,'r+b')) "
      "local a = f:seek() local b = f:seek('set', 3) "
      "local c = f:seek('cur', 2) local d = f:seek('end') "
      "local e = f:seek('set', 0) local ok = f:flush() f:close() "
      "return a,b,c,d,e,ok end}")
    A("{e=function() local n=mk('x') local f=assert(io.open(n,'rb')) "
      "local r = {pcall(f.seek, f, 'bogus')} f:close() "
      "return r[SEL0], r[SEL0+1] end}")
    A("{e=function() local n=mk('x') local f=assert(io.open(n,'rb')) "
      "local r = {pcall(f.seek, f, 'set', 1.5)} f:close() "
      "return r[SEL0], r[SEL0+1] end}")

    # ---- lines ----
    A("{e=function() local n=mk('aa\\nbb\\ncc\\n') "
      "local acc = '' "
      "for l in io.lines(n) do acc = acc .. '[' .. l .. ']' end "
      "return acc end}")
    A("{e=function() local n=mk('aa\\nbb\\n') local f=assert(io.open(n,'rb')) "
      "local it = f:lines() local a = it() local b = it() local c = it() "
      "f:close() return a,b,c end}")
    A("{e=function() local n=mk('aa\\nbb\\n') local f=assert(io.open(n,'rb')) "
      "local it = f:lines('L') local a = it() local b = it() "
      "f:close() return a,b end}")
    A("{e=function() local n=mk('a  b\\nc\\n') local f=assert(io.open(n,'rb')) "
      "local it = f:lines(1) local a = it() local b = it() local c = it() "
      "f:close() return a,b,c end}")
    A("{e=function() local n=mk('aa\\nbb\\n') local f=assert(io.open(n,'rb')) "
      "local it = f:lines() f:close() "
      "return pcall(it) end}")

    # ---- 默认输入/输出（registry 槽）与恢复 ----
    A("{e=function() local n=mk('xyz') local old=io.input() "
      "io.input(n) local a=io.read('a') local b=io.input()==old "
      "io.input(old) os.remove(n) return a,b end}")
    A("{e=function() local n=os.tmpname() local old=io.output() "
      "io.output(n) local a=io.write('hi') local b=io.output()==old "
      "io.output(old) local s=slurp(n) os.remove(n) "
      "return type(a), a~=nil, b, s end}")
    A("{e=function() local old=io.input() io.input(old) "
      "return io.input()==old end}")
    A("{e=function() local old=io.output() io.output(old) "
      "return io.output()==old end}")
    A("{e=function() local name='/nonexistent_m6_io_lines' "
      "return pcall(io.lines, name) end}")
    A("{e=function() local n=mk('q') local old=io.input() "
      "io.input(n) local it=io.lines() io.input(old) os.remove(n) "
      "return it() end}")

    # ---- __close 与 udata 元表/终结器 ----
    A("{e=function() local n=mk('zz') local F "
      "do local f <close> = assert(io.open(n,'rb')) F = f end "
      "os.remove(n) return tostring(F), io.type(F) end}")
    A("{e=function() local f=assert(io.tmpfile()) f:close() "
      "local seen = false "
      "debug.setmetatable(f, {__gc=function() seen = true end}) "
      "f = nil collectgarbage() collectgarbage() "
      "return seen end}")
    A("{e=function() local f=assert(io.tmpfile()) f:close() "
      "local seen = false "
      "debug.setmetatable(f, {__gc=function() seen = true end}) "
      "local g = f f = nil collectgarbage() local first = seen "
      "g = nil collectgarbage() collectgarbage() "
      "return first, seen end}")
    # 全量回收期间**只有句柄自己**引用着文件元表：really_mark 的 Udata 分支
    # 少标了元表，这一步之后 f:read 就会拿到已回收的表（判据是 asan/崩溃）。
    A("{e=function() local n=mk('abc') local f=assert(io.open(n,'rb')) "
      "collectgarbage() collectgarbage() "
      "local s=f:read(1) local t=io.type(f) f:close() os.remove(n) "
      "return s,t end}")
    A("{e=function() return debug.getuservalue(io.stdin) end}")
    A("{e=function() return pcall(debug.setuservalue, io.stdin, 42) end}")
    A("{e=function() return debug.getuservalue(42), debug.getuservalue({}) end}")

    # ---- 句柄类型错误的消息 ----
    A("{e=function() return pcall(function() return io.stdin:read() end) end}")
    A("{e=function() local n=mk('') local f=assert(io.open(n,'rb')) "
      "local r = {pcall(io.type, f)} f:close() "
      "return r[SEL0], r[SEL0+1] end}")

    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--side", default=None)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=0)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    sel0 = 0 if a.side != "ref" else 1
    prelude = PRELUDE.replace("@@SEL0@@", str(sel0))

    body = ",\n  ".join(cases())
    src = (prelude + "\nlocal CASES = {\n  " + body + "\n}\n"
           "\nlocal idx = 0\n"
           "for i = SEL0, SEL0 + #CASES - 1 do\n"
           "  local c = CASES[i]\n"
           "  idx = idx + 1\n"
           "  local ok, line = pcall(run_one, c)\n"
           "  print(tostring(idx) .. SEP .. (ok and line or err(line)))\n"
           "end\n")
    with open(a.out, "w", encoding="utf-8") as fh:
        fh.write(src)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
