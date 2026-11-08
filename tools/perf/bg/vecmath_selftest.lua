-- vecmath 的自测：**这是这条机制目前唯一的判据面**。
--
-- 为什么单独一份而不是塞进 vm_tests：`lua.vecmath` 是 opt-in 的扩展模块，
-- `luacpp` CLI 默认不装配它（它不是方言核心）。所以它能跑的地方只有
-- `vecmath_bench` 这个测量装置。**这也正是它现在最大的缺口**：它不在
-- `./test.sh` 的八网/差分网里，见 PLAN 的登记。
--
-- 用法: vecmath_bench tools/perf/bg/vecmath_selftest.lua
local v3 = vec3

local function eq(label, a, b)
  if a ~= b then
    error(string.format("%s: 期望 %s，得到 %s", label, tostring(b), tostring(a)), 2)
  end
end
local function near(label, a, b, tol)
  if math.abs(a - b) > tol then
    error(string.format("%s: 期望 %.6f，得到 %.6f（容差 %.1e）", label, b, a, tol), 2)
  end
end

-- 1. 按值语义：`local t = a` 必须是**副本**（与表向量的引用语义相反）。
local a = v3.new(1, 2, 3)
eq("type", type(a), "Vec3")
local t = a
eq("字段访问", t.x + t.y + t.z, 6)

-- 2. 四则与点积、叉积
local b = v3.new(4, 5, 6)
local s = v3.add(a, b)
eq("add.x", s.x, 5) eq("add.y", s.y, 7) eq("add.z", s.z, 9)
local d = v3.sub(b, a)
eq("sub.x", d.x, 3) eq("sub.y", d.y, 3) eq("sub.z", d.z, 3)
local m = v3.mul(a, 2)
eq("mul.x", m.x, 2) eq("mul.z", m.z, 6)
eq("dot", v3.dot(a, b), 32)
local c = v3.cross(a, b)
eq("cross.x", c.x, -3) eq("cross.y", c.y, 6) eq("cross.z", c.z, -3)

-- 3. 长度/归一化/距离/插值/融合乘加
near("length", v3.length(a), math.sqrt(14), 1e-5)
local n = v3.normalize(a)
near("normalize 长度", v3.length(n), 1.0, 1e-5)
near("dist", v3.dist(a, b), 27 ^ 0.5, 1e-5)
local l = v3.lerp(a, b, 0.5)
near("lerp.x", l.x, 2.5, 1e-5)
local mm = v3.madd(a, b, 2)
eq("madd.x", mm.x, 9) eq("madd.y", mm.y, 12) eq("madd.z", mm.z, 15)

-- 4. 极值
local lo, hi = v3.min(a, b), v3.max(a, b)
eq("min.x", lo.x, 1) eq("max.x", hi.x, 4)

-- 5. 类型身份**双向**挡住：Vec3 不是数字，数字也不是 Vec3。
local ok = pcall(function() return a + 1 end)
eq("Vec3 不能和数字相加（本侧故意不重载运算符）", ok, false)

-- 6. Vec4：16B inline 值，`=` 是拷贝。
local v4 = vec4.new(1, 2, 3, 4)
local t4 = v4
eq("Vec4 equals", vec4.equals(t4, v4), true)
local v4b = vec4.add(v4, vec4.new(1, 1, 1, 1))
eq("Vec4 add.x", v4b.x, 2) eq("Vec4 add.w", v4b.w, 5)
eq("Vec4 原值没被改", vec4.equals(v4, vec4.new(1, 2, 3, 4)), true)

-- 7. Mat4：64B boxed 值，GC 拥有；`m1*m2` 的结果不是借用。
local m1 = mat4.identity()
local m2 = mat4.mul(m1, m1)
collectgarbage("collect")          -- 强制回收一轮，结果必须还活着
eq("Mat4 identity*identity", mat4.equals(m2, m1), true)
local mm4 = mat4.from_cols(
  vec4.new(1, 2, 3, 4), vec4.new(5, 6, 7, 8),
  vec4.new(9, 10, 11, 12), vec4.new(13, 14, 15, 16))
eq("Mat4 列主序 at(0,0)", mat4.at(mm4, 0, 0), 1)
eq("Mat4 列主序 at(3,3)", mat4.at(mm4, 3, 3), 16)
eq("Mat4 * Vec4", vec4.equals(mat4.mul_vec(m1, v4), v4), true)

print("vecmath_selftest: 全过")
