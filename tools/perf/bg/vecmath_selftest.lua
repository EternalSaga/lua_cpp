-- vecmath 的自测：vec3/vec4/mat4 的库语义判据。
--
-- **两条装配路径都跑这一份**：`luacpp`（产品入口，`run_state` 里装）与
-- `vecmath_bench`（宿主自己装）。只测 bench 会把"标准 CLI 里没有 vec3"
-- 整个放过去——bench 自己装一份，对那条失效天生失明；negctl 的
-- `cli-skips-vecmath` 钉的就是这一格。
--
-- 用法: ./build/luacpp tools/perf/bg/vecmath_selftest.lua
--       ./build/vecmath_bench tools/perf/bg/vecmath_selftest.lua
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

-- 3b. 融合动词：一次跨界做多个 glm 操作（不是惰性求值）
eq("length_sq", v3.length_sq(v3.new(3, 4, 0)), 25)
local nz = v3.normalize_or_zero(v3.new(0, 0, 0))
eq("normalize_or_zero 零向量", nz.x + nz.y + nz.z, 0)
near("normalize_or_zero 长度",
     v3.length(v3.normalize_or_zero(v3.new(3, 4, 0))), 1.0, 1e-5)
local rf = v3.reflect(v3.new(1, -1, 0), v3.new(0, 1, 0))
eq("reflect.x", rf.x, 1) eq("reflect.y", rf.y, 1)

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
local l4 = vec4.lerp(vec4.new(0, 0, 0, 0), vec4.new(2, 4, 6, 8), 0.5)
eq("Vec4 lerp 和", l4.x + l4.y + l4.z + l4.w, 10)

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
local tp = mat4.transform_point(m1, v3.new(1, 2, 3))
eq("transform_point 单位阵", tp.x + tp.y + tp.z, 6)
local mt = mat4.from_cols(
  vec4.new(1, 0, 0, 0), vec4.new(0, 1, 0, 0),
  vec4.new(0, 0, 1, 0), vec4.new(10, 20, 30, 1))
local pt = mat4.transform_point(mt, v3.new(1, 2, 3))
eq("transform_point 平移.x", pt.x, 11)
eq("transform_point 平移.y", pt.y, 22)
eq("transform_point 平移.z", pt.z, 33)
local td = mat4.transform_dir(mt, v3.new(1, 2, 3))
eq("transform_dir 不吃平移.x", td.x, 1)
eq("transform_dir 不吃平移.y", td.y, 2)
eq("transform_dir 不吃平移.z", td.z, 3)

print("vecmath_selftest: 全过")
