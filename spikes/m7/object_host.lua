-- object_host 的脚本侧判据：Widget（借用 + 成员函数）与 Mat4（boxed 值）。
local w = widget()
assert(type(w) == "Widget", type(w))
assert(w.count == 0)
w:inc()
w:inc()
assert(w:get() == 2)
assert(w.count == 2)
w.count = 5
assert(w:get() == 5)
assert(w:add(3) == 8)
assert(w:get() == 8)

-- 方法表返回的是**未绑定** C 函数；`w:get()` 只是 `w.get(w)` 的糖。
local f = w.get
assert(f(w) == 8)
assert(getmetatable(w).__index ~= nil)

-- Vec4：16B inline 值，`=` 是拷贝。
local v = vec4_new(1, 2, 3, 4)
local t = v
assert(vec4_equals(t, v))
local v2 = vec4_add(v, vec4_new(1, 1, 1, 1))
assert(vec4_equals(v2, vec4_new(2, 3, 4, 5)))
assert(vec4_equals(v, vec4_new(1, 2, 3, 4)))   -- v 没被改

-- Mat4：64B，boxed 值，GC 拥有。`m1*m2` 的结果不是借用。
local m = mat4_identity()
local m2 = mat4_mul(m, m)
w:inc()                     -- 穿插一次宿主调用：boxed 不受 epoch 影响
collectgarbage("collect")   -- m2 被强制回收一轮之后必须还活着
assert(mat4_equals(m2, m))
assert(type(m2) == "Mat4", type(m2))
assert(string.find(tostring(m2), "Mat4:", 0, true), tostring(m2))
assert(w:get() == 9)        -- 方法表也必须活过同一轮 GC

-- boxed 的 `==` 是身份（同一个 box），`equals` 才是内容。
local alias = m2
assert(alias == m2)
assert(not (m2 == m))       -- 两个分别算出来的相同矩阵是两个值

-- boxed 值不能当表键（与聚合体同一条）。
local okk = pcall(function() local t = {}; t[m2] = 1 end)
assert(not okk)

-- boxed 值作为表的**值**也要被 GC 标根（不是只有栈槽一条路）。
local box = { m = m2 }
m2 = nil
collectgarbage("collect")
assert(mat4_equals(box.m, m))

-- 宿主字段里的 boxed 值：读出来是**拷贝**，写进去是 64B 拷贝。
w.matrix = mat4_identity()
local mw = w.matrix
assert(mat4_equals(mw, mat4_identity()))
w.matrix = mat4_mul(mat4_identity(), mat4_identity())
assert(mat4_equals(w.matrix, mat4_identity()))

-- 列主序：at(col, row)
local mm = mat4_from_cols(
  vec4_new(1, 2, 3, 4),
  vec4_new(5, 6, 7, 8),
  vec4_new(9, 10, 11, 12),
  vec4_new(13, 14, 15, 16))
assert(mat4_at(mm, 0, 0) == 1)
assert(mat4_at(mm, 0, 1) == 2)
assert(mat4_at(mm, 3, 3) == 16)

local p = mat4_mul_vec(mat4_identity(), v)
assert(vec4_equals(p, v))

-- 连续乘法：每一步的结果都可以再当参数，不会消失。
local chain = mat4_mul(mat4_mul(mm, mm), mm)
collectgarbage("collect")
assert(mat4_equals(chain, mat4_mul(mat4_mul(mm, mm), mm)))

-- boxed 值不可变：没有字段写入口。
local ok = pcall(function() m[0] = v end)
assert(not ok)

-- VM 拥有的对象：close / <close> / __gc 三条生命周期路径。
local before = destroyed()
local o = owned_widget(5)
assert(type(o) == "OwnedWidget", type(o))
assert(tostring(o) == "OwnedWidget(owned)", tostring(o))
assert(o:get() == 5)
o:inc()
assert(o:get() == 6)
o:close()
assert(destroyed() == before + 1)
local closed_ok = pcall(function() return o:get() end)
assert(not closed_ok)              -- close 之后方法必须报错，不能 UAF
o:close()                          -- 幂等
assert(destroyed() == before + 1)

do local r <close> = owned_widget(7); assert(r:get() == 7) end
assert(destroyed() == before + 2)

do local q = owned_widget(9); assert(q:get() == 9) end
collectgarbage("collect")
assert(destroyed() == before + 3)

-- C++/Lua 共主：close 只释放 Lua 那份；C++ 还持有则对象继续活。
local sbefore = shared_destroyed()
local sw = shared_widget(5)
assert(type(sw) == "SharedWidget", type(sw))
assert(tostring(sw) == "SharedWidget(shared)", tostring(sw))
assert(sw:get() == 5)
keep_shared(sw)
sw:close()
assert(shared_destroyed() == sbefore)     -- C++ 那一份还在
local sok = pcall(function() return sw:get() end)
assert(not sok)
release_keep()
collectgarbage("collect")
assert(shared_destroyed() == sbefore + 1)

-- 活着的 shared 句柄必须被 GC 标根（不是只有 close 路径）。
local live = shared_widget(11)
collectgarbage("collect")
collectgarbage("collect")
assert(live:get() == 11)

-- 不 close 的 shared 句柄：GC 释放 Lua 那一份。
do local q = shared_widget(7); assert(q:get() == 7) end
collectgarbage("collect")
assert(shared_destroyed() == sbefore + 2)

-- <close> 走 __close：释放 Lua 那一份。
do local r <close> = shared_widget(9); assert(r:get() == 9) end
assert(shared_destroyed() == sbefore + 3)

print("object_host: OK")
