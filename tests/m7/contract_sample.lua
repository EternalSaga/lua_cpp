-- 外部样例脚本（M7 验收项之一）。**只用**契约清单里的 extern、四个原始值与表。
--
-- 它有两个身份：
--   1. 跑起来对：`./build/ffi_host --run tests/m7/contract_sample.lua`
--      —— 这是"外部脚本在窄接口下够用"的证据（宿主面只有 `embed::State`）。
--   2. 静态可验：`tools/fficontract.py` 拿注册表清单扫它，签名一改这里当场报。
--
-- 刻意**不**用 io/os/debug/string 之类的标准库：外部脚本档给的是白名单库
-- （ADR-0008 档位节），这里先按最窄的那一档写。
--
-- 本方言是彻底的 0-based：`{...}` 的第一个元素在 `[0]`，`#t` 是 0-based 边界。
-- 这个脚本刻意不依赖那些形状（位置相关的写法留给差分网去钉），免得把"清单
-- 校验器"和"方言平移"两件事混在一起。

-- ---- 强类型标量：不是"约定成俗的整数" ----
-- 7 必须先经 make_entity 变成 entity；直接把 7 传给 entity_value 是**契约违反**
-- （运行期报 bad argument，静态由 fficontract 拦下——下面"反例"一节验的就是它）。
local e = make_entity(7)
assert(entity_value(e) == 7, "entity_value")
assert(same_entity(e, make_entity(7)) == true, "same_entity")
assert(entity_value(next_entity(e)) == 8, "next_entity")

-- 两个标量类型底层值相同、类型不同：只有类型身份能挡住互相误用
local g = make_tag(7)
assert(tag_value(g) == 7, "tag_value")

-- ---- 借用：只在本次宿主调用之内有效（契约 A）----
local t = transform_of(e)
local x = pos_x(t)
set_pos_x(t, x + 1.0)
assert(pos_x(transform_of(e)) == x + 1.0, "set_pos_x 要原地改宿主对象")
-- 对照组：**没声明** invalidates_borrows 的函数不许作废借用。
-- 少了这一格，"每次 extern 返回都推 epoch"也能让下面的过期断言通过——假对照。
noop_touch()
assert(pos_x(t) == x + 1.0, "noop_touch 不该作废借用")

-- ---- 聚合体：按值进出 ----
local a = make_vec3(1.0, 2.0, 3.0)
assert(vec3_len2(a) == 14.0, "vec3_len2")
assert(vec3_len2(vec3_scale(a, 2.0)) == 56.0, "vec3_scale")

-- ---- 字段访问：偏移来自成员指针，只有名字是手抄的 ----
local b = body_of(make_entity(0))
b.hp = 3.5
assert(b.hp == 3.5, "Body.hp")
assert(b.pos.x == 0.0, "Body.pos.x（宿主刚分配，应为零值）")
assert(b.alive == false, "Body.alive")
assert(b:hp_plus(0.5) == 4.0, "Body:hp_plus")

-- ---- 声明可失败：失败是 (nil, code)，不是错误 ----
local got, code = maybe(0)
assert(got == nil and code ~= nil, "maybe(0) 要给 (nil, code)")
assert(maybe(3) == 6, "maybe(3) 成功")
assert(err_code(err_at(1)) == 1, "错误码是值，能传回宿主")
-- 成功/失败的 arity 不一样（1 个 vs 2 个）：`or` 只取第一个值，失败走默认
assert((maybe(0) or -1) == -1, "失败时第一个值是 nil")

-- ---- 契约 B：声明了 invalidates_borrows 的函数当场作废借用 ----
compact_pool(e)
local ok = pcall(function () return pos_x(t) end)
assert(not ok, "过期借用必须报错")

-- ---- 原始值 ----
assert(add(2, 3) == 5)
assert(scale(4, 2.5) == 10.0)
assert(slen("hello") == 5)
assert(greet("world") == "world")
assert(flip(true) == false)
assert(is_positive(1) == true)
assert(poke(1) == nil)

-- ---- 成员函数 + VM 拥有对象：契约清单里有 Widget.inc/get/close ----
local before_destroyed = widget_destroyed()
local w = widget(5)
assert(w:get() == 5, "Widget:get")
w:inc()
assert(w:get() == 6, "Widget:inc")
w:close()
assert(widget_destroyed() == before_destroyed + 1, "Widget:close 要真的析构")
local closed_ok = pcall(function () return w:get() end)
assert(not closed_ok, "close 之后方法必须报错")

-- ---- 宿主上下文：脚本看不到它 ----
-- 这一行的价值在**离线**：契约清单里的 arity 若把宿主上下文算进去（=1），
-- 这里 0 个实参会被 fficontract 当场抓到。脚本侧面永远不该出现"上下文"。
assert(bump_a() >= 1, "bump_a: 上下文 extern 的脚本签名不含上下文")

print("contract_sample ok")
