// ffi_host —— M7 的**宿主侧验收程序**（不是引擎，不是 RGL）。
//
// 它扮演"嵌入本方言的游戏引擎"：装配解释器、按真实 C++ 签名注册几个 extern、
// 跑几段脚本，脚本自己用 assert 验语义。为什么先写宿主而不是先写库：FFI 的每一
// 条性质（类型检查、错误文案、返回值落点、零拷贝参数、异常边界）都只有在
// **宿主真实调用**的形状下才成立，内部单测很容易测到一半就自洽了。
//
// **本文件只许 `import lua.embed`**（ADR-0015 决策 11）。这条限制本身就是一条
// 判据：它编得过 = 窄接口够用；编不过 = 窄接口漏了东西。所以这里**不许**出现
// `state::VM`、`import lua.state`、`vm.cis()` 这类内部名字——机器检查在
// `tools/hostsurface.py`，它的负对照在同一个脚本里。
//
// 两个刻意留下的形状：
//   · 下面 `escaped` 那段 try/catch —— 它要**接住逃逸的宿主异常**，才能在摘掉
//     FFI 边界时按登记的道理报红（而不是 std::terminate）。
//   · 基准测试与"Raise 原样上抛"那一格不在这里：前者要拿 VM 直接搭回调桥，
//     后者要构造 `Raise`，都不是窄接口能（也不该）做的事。分别去 `ffi_bench`
//     与 `vm_tests`。
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

import lua.embed;

using namespace lua;
using ffi::Borrowed;

// ---- 宿主函数：签名就是契约，没有栈协议、没有伪索引 ----
static std::int64_t add(std::int64_t a, std::int64_t b) { return a + b; }
static double scale(double x, double k) { return x * k; }
static bool is_positive(double x) { return x > 0; }
static bool flip(bool b) { return !b; }
static std::int64_t slen(std::string_view s) {
  return static_cast<std::int64_t>(s.size());
}
// 返回参数本身的视图：验证"结果写回 base 之前实参已经被读完"这条顺序。
static std::string_view greet(std::string_view who) { return who; }
static void poke(std::int64_t) {}

// ---- 强类型标量：C++ 侧的真实类型，不是"约定成俗的整数" ----
// EnTT 的 entity 是 uint32_t 的别名；要 FFI "知道它是 entity"，引擎侧必须先有
// 这个强类型（ADR-0015 上下文 §4）。这一行就是那个代价。
enum class Entity : std::uint32_t {};
static Entity make_entity(std::int64_t v) {
  return static_cast<Entity>(static_cast<std::uint32_t>(v));
}
static std::int64_t entity_value(Entity e) {
  return static_cast<std::int64_t>(e);
}
static bool same_entity(Entity a, Entity b) { return a == b; }
static Entity next_entity(Entity e) {
  return static_cast<Entity>(static_cast<std::uint32_t>(e) + 1);
}
// 第二个标量类型：用来证明"类型身份"真的在比，而不是只看 tag。
// 没有它的话，摘掉 type_id 比较这个变异不会有任何可观察后果——两个类型
// 长得一样（都是 TEXTERN + 一个整数），只能靠**互相误用**来暴露。
enum class Tag : std::uint32_t {};
static Tag make_tag(std::int64_t v) {
  return static_cast<Tag>(static_cast<std::uint32_t>(v));
}
static std::int64_t tag_value(Tag t) { return static_cast<std::int64_t>(t); }

// ---- 聚合体（≤16B 平凡类型）：整块内联进 payload，按值进出、零分配 ----
struct Vec3 { float x, y, z; };
// ---- 借用句柄：对象由宿主拥有，脚本只是引用（ADR-0015 决策 4）----
struct Transform { float x, y, z; };
static std::vector<Transform> g_pool(64);
static Borrowed<Transform> transform_of(Entity e) {
  const auto i = static_cast<std::size_t>(static_cast<std::uint32_t>(e));
  return i < g_pool.size() ? Borrowed<Transform>{&g_pool[i]}
                           : Borrowed<Transform>{nullptr};
}
static double pos_x(Borrowed<Transform> t) {
  return t.p != nullptr ? static_cast<double>(t.p->x) : -1.0;
}
static void set_pos_x(Borrowed<Transform> t, double v) {
  if (t.p != nullptr) t.p->x = static_cast<float>(v);
}

// ---- 契约 B：会毁掉借用的宿主函数必须声明 invalidates_borrows ----
// 模拟 EnTT 稠密池的压缩：删掉一个实体，后面的组件**往前搬**。于是之前发出去
// 的指针还指向合法内存、里面还躺着一个看起来正常的 Transform——只是属于
// 另一个实体。不崩、值也像，所以它是静默错数据，不是崩溃。
static void compact_pool(Entity dead) {
  const auto i = static_cast<std::size_t>(static_cast<std::uint32_t>(dead));
  if (i < g_pool.size()) g_pool.erase(g_pool.begin() + i);
}
// 既毁对象、又返回一个新引用：验证"调用 → 推 epoch → 写返回值"这个顺序。
static Borrowed<Transform> rebind(Entity e) {
  const auto i = static_cast<std::size_t>(static_cast<std::uint32_t>(e));
  if (i < g_pool.size()) g_pool.erase(g_pool.begin());  // 整池前移
  const auto j = i == 0 ? std::size_t{0} : i - 1;
  g_pool[j].x = 42.f;
  return Borrowed<Transform>{&g_pool[j]};
}
// 对照组：**没声明** invalidating ⇒ 不推 epoch，借用继续有效。
// 没有这一条，"每次 extern 都推"也能让上面的报错断言通过——那是假对照。
static void noop_touch() {}

// ---- 字段访问：偏移来自成员指针，只有名字是手抄的 ----
struct Body {
  Vec3 pos;
  double hp;
  std::int64_t shots;
  bool alive;
  // 成员函数的契约样本：`b:hp_plus(0.5)` 由 fficontract 按接收者类型查。
  double hp_plus(double k) const { return hp + k; }
};

// VM 拥有的对象样本：ctor + 方法 + close。契约清单里要有
// `Widget.inc/get/close`，脚本侧 `w:inc()` 才有静态可查的签名。
static std::int64_t g_widget_destroyed = 0;
struct Widget : Object {
  std::int64_t n = 0;
  explicit Widget(std::int64_t v) : n(v) {}
  ~Widget() override { ++g_widget_destroyed; }
  void inc() { ++n; }
  std::int64_t get() const { return n; }
};
static ffi::Owned<Widget> widget_new(std::int64_t n) {
  return ffi::Owned<Widget>(new Widget(n));
}
static std::int64_t widget_destroyed() { return g_widget_destroyed; }
static std::vector<Body> g_bodies(8);
static Borrowed<Body> body_of(Entity e) {
  const auto i = static_cast<std::size_t>(static_cast<std::uint32_t>(e));
  return i < g_bodies.size() ? Borrowed<Body>{&g_bodies[i]}
                             : Borrowed<Body>{nullptr};
}

static Vec3 make_vec3(double x, double y, double z) {
  return Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
}
static double vec3_len2(Vec3 v) {
  return static_cast<double>(v.x * v.x + v.y * v.y + v.z * v.z);
}
static Vec3 vec3_scale(Vec3 v, double k) {
  return Vec3{v.x * static_cast<float>(k), v.y * static_cast<float>(k),
              v.z * static_cast<float>(k)};
}

static const char* kScript = R"LUA(
-- 严格全局（ADR-0011）：这个 chunk 要建一个**跨帧**的全局，必须显式声明。
-- 这正是 strict 下"有意为之的全局"该有的形状——和前几行的 `local` 一眼可分。
global saved

assert(add(2, 3) == 5)
assert(scale(4, 2.5) == 10.0)
assert(is_positive(1) == true)
assert(is_positive(-1) == false)
assert(slen("hello") == 5)
assert(greet("world") == "world")
assert(poke(1) == nil)

-- 实参个数是契约的一部分：少传必须报错，不能静默补 nil
local ok, err = pcall(add, 1)
assert(not ok)
assert(string.find(err, "bad argument count", 0, true), err)

-- 类型检查：消息里必须同时有"第几个参数"和"要什么、给的是什么"
local ok2, err2 = pcall(add, 1, "x")
assert(not ok2)
assert(string.find(err2, "bad argument #2", 0, true), err2)
assert(string.find(err2, "integer expected, got string", 0, true), err2)

-- 非整值浮点不能冒充整数（参考 luaL_checkinteger 的规则）
local ok3 = pcall(add, 1, 1.5)
assert(not ok3)

-- boolean 严格：不接 Lua 的假值惯例（0/"" 在 Lua 里是真值，这里必须报错）
-- 强类型标量：type()/tostring/相等/表键/错误文案五条一起验
local e = make_entity(7)
assert(type(e) == "entity", type(e))
assert(tostring(e) == "entity:7", tostring(e))
assert(entity_value(e) == 7)
assert(same_entity(e, make_entity(7)))
assert(e == make_entity(7))
assert(e ~= make_entity(8))
assert(next_entity(e) == make_entity(8))

-- 可以当表键（按值哈希 + 按值相等）
local seen = {}
seen[e] = "here"
assert(seen[make_entity(7)] == "here")
assert(seen[make_entity(8)] == nil)

-- 类型身份要真的挡住误用，而不是"能跑就行"
local oke, erre = pcall(entity_value, 7)
assert(not oke)
assert(string.find(erre, "entity expected, got number", 0, true), erre)
local okm, errm = pcall(add, e, 1)
assert(not okm)
assert(string.find(errm, "integer expected, got entity", 0, true), errm)

-- 两个外部类型的 payload 都是整数：只有 type_id 能区分它们
local okt, errt = pcall(tag_value, make_entity(7))
assert(not okt)
assert(string.find(errt, "tag expected, got entity", 0, true), errt)
assert(tag_value(make_tag(7)) == 7)

-- 借用句柄：C++ 拥有对象，脚本引用它
local t = transform_of(make_entity(3))
assert(type(t) == "Transform", type(t))
assert(tostring(t) == "Transform(borrowed)", tostring(t))
set_pos_x(t, 5)
assert(pos_x(t) == 5)
assert(t == transform_of(make_entity(3)))
assert(t ~= transform_of(make_entity(4)))
-- 同一帧内嵌套调用必须合法（`apply(world.transform(e))` 的形状）：
-- epoch 只在**回到宿主**时推进，不是每次 extern 返回都推进
assert(pos_x(transform_of(make_entity(3))) == 5)
local okc, errc = pcall(pos_x, 7)
assert(not okc)
assert(string.find(errc, "Transform expected, got number", 0, true), errc)

-- 借用不能当表键：键要活得比表达式久，借用按定义活不过本次宿主调用
local seen3 = {}
local okb, errb = pcall(function() seen3[t] = 1 end)
assert(not okb)
assert(string.find(errb, "table index is a borrowed 'Transform' value", 0, true), errb)
assert(seen3[t] == nil)

-- 存进全局，交给**下一个 chunk** 验"过期"（那才是真实的跨帧形状）
saved = t

-- 聚合体：按值进出、按值相等，但**不能当表键**（ADR-0015 决策 2）
local v = make_vec3(1, 2, 3)
assert(type(v) == "Vec3", type(v))
assert(vec3_len2(v) == 14)
assert(v == make_vec3(1, 2, 3))
assert(v ~= make_vec3(1, 2, 4))
local scaled = vec3_scale(v, 2)
assert(scaled == make_vec3(2, 4, 6))

local seen2 = {}
local okk, errk = pcall(function() seen2[v] = 1 end)
assert(not okk)
assert(string.find(errk, "table index is a 'Vec3' value", 0, true), errk)
assert(seen2[v] == nil)          -- 读不报错，只是取不到（与参考对表键一致）

-- 类型身份要双向挡住：Vec3 不是 entity，entity 也不是 Vec3
local okv, errv = pcall(entity_value, v)
assert(not okv)
assert(string.find(errv, "entity expected, got Vec3", 0, true), errv)
local okw, errw = pcall(vec3_len2, make_entity(1))
assert(not okw)
assert(string.find(errw, "Vec3 expected, got entity", 0, true), errw)

-- tostring 稳定、不含地址（字段访问那一刀之前只能打字节）
local sv = tostring(v)
assert(string.find(sv, "Vec3:", 0, true), sv)
assert(sv == tostring(make_vec3(1, 2, 3)), sv)

assert(flip(true) == false and flip(false) == true)
local ok4, err4 = pcall(flip, "yes")
assert(not ok4)
assert(string.find(err4, "boolean expected, got string", 0, true), err4)

print("ffi_host: ok")
)LUA";

// ---- 宿主异常（C++ → Lua 的方向，ADR-0015 决策 9）----
static std::int64_t boom(std::int64_t v) {
  if (v == 6) throw std::runtime_error("宿主内部炸了：细节只进 stderr");
  return v;
}
/// 声明了 invalidates_borrows 却抛异常：改了一半的池子比改完的更危险。
static std::int64_t boom_invalidating(std::int64_t v) {
  throw std::runtime_error("改了一半就抛");
}
/// 没声明 invalidates_borrows 却抛异常：**不能**让借用失效（对照组）。
static void noop_boom() { throw 42; }  // 顺带盖 catch(...) 那一支
// ---- 声明可失败：ffi::Result<T, E>（ADR-0015 决策 11 第 2 种失败）----
enum class Err : std::int32_t { none = 0, not_found = 1, pool_full = 2, bad_arg = 3 };
/// 与 Err **底层值相同、类型不同**的那一个：专门用来验"类型身份参与相等与表键"。
enum class Other : std::int32_t { none = 0, not_found = 1 };

using RInt = ffi::Result<std::int64_t, Err>;
using RVec = ffi::Result<Vec3, Err>;
using RBor = ffi::Result<Borrowed<Transform>, Err>;
using RVoid = ffi::Result<void, Err>;
using ROth = ffi::Result<std::int64_t, Other>;

static RInt maybe(std::int64_t v) {
  if (v == 0) return RInt::fail(Err::not_found);
  return RInt::ok(v * 2);
}
/// 两个**不同函数**返回同一个错误码：验"不是全局单槽"。
static RInt nf1() { return RInt::fail(Err::not_found); }
static RInt nf2() { return RInt::fail(Err::not_found); }
static RInt fail_with(std::int64_t c) { return RInt::fail(static_cast<Err>(c)); }
static ROth other_fail() { return ROth::fail(Other::not_found); }
static RVoid maybe_void(std::int64_t v) {
  if (v == 0) return RVoid::fail(Err::pool_full);
  return RVoid::ok();
}
static RVec vec3_try(std::int64_t k) {
  if (k < 0) return RVec::fail(Err::bad_arg);
  return RVec::ok(Vec3{1.f, 2.f, 3.f});
}
static RBor transform_try(Entity e) {
  const auto i = static_cast<std::size_t>(static_cast<std::uint32_t>(e));
  if (i >= g_pool.size()) return RBor::fail(Err::not_found);
  return RBor::ok(Borrowed<Transform>{&g_pool[i]});
}
/// 把错误码传回宿主：类型身份参与参数检查（别的枚举传进来必须报错）。
static std::int64_t err_code(Err e) { return static_cast<std::int64_t>(e); }
static std::int64_t other_code(Other o) { return static_cast<std::int64_t>(o); }
static Err err_at(std::int64_t i) { return static_cast<Err>(i); }
static Other other_at(std::int64_t i) { return static_cast<Other>(i); }

// 第六个 chunk：Result 的生命周期矩阵。
//
// **为什么测得这么密**（用户 2026-11-02 原话："到时候找点不同生命周期的玩法多
// 测测。不然光靠脑子想不通"）：错误码是一个**跨语言边界的值**，而且它的失败
// 路径 arity 和成功路径不一样（1 个 vs 2 个）。这类东西的坑全在"谁在什么时候
// 还看得见它"，那是想不出来的——只能把玩法列全了跑。
static const char* kResult = R"LUA(
-- 三个**跨 chunk** 的全局（第七个 chunk 要读它们）：严格模式必须显式声明。
global g_store, g_borrow, g_code
local ERR_NOT_FOUND, ERR_POOL_FULL, ERR_BAD_ARG = err_at(1), err_at(2), err_at(3)
local OTH_NOT_FOUND = other_at(1)

-- ===== A 组：错误码作为**值**的生命周期 =====
-- A1 基线
local v1, e1 = maybe(0)
assert(v1 == nil)
assert(e1 == ERR_NOT_FOUND, tostring(e1))
assert(type(e1) == "err", type(e1))

-- A2 丢掉错误码之后再失败一次：互不影响
local v2 = maybe(0)
assert(v2 == nil)
local _, e2 = maybe(0)
assert(e2 == ERR_NOT_FOUND)

-- A4 闭包捕获
local saved = function() return e1 end
assert(saved() == ERR_NOT_FOUND)

-- A5 **两个不同函数各失败一次，两个变量各自独立**。
--    这一条就是"为什么不用 last_error()"的判据：全局单槽的话 c1 会被 c2 覆盖，
--    而脚本看起来完全正常——它读的是"上一次失败"，不是"这一次"。
local _, c1 = nf1()
local _, c2 = fail_with(2)
assert(c1 == ERR_NOT_FOUND, "c1 被后面的失败覆盖了")
assert(c2 == ERR_POOL_FULL, "c2")
local _, c3 = nf2()
assert(c1 == c3 and c3 ~= c2)

-- A3 存进表（跨 chunk 读，见第七个 chunk）
g_store = {code = c1, bykey = {}}
g_store.bykey[c1] = "not_found"
g_store.bykey[ERR_POOL_FULL] = "pool_full"

-- A7 两轮全量回收之后 type() 仍对：类型身份住在 **VM 的注册表**里，
--    注册表不被标根就会被回收（extern-meta-not-rooted 的同族）。
collectgarbage("collect")
collectgarbage("collect")
assert(type(c1) == "err", type(c1))

-- ===== B 组：返回值个数（成功 1 个 / 失败 2 个）=====
assert(select('#', maybe(3)) == 1)
assert(select('#', maybe(0)) == 2)
local b1, b2, b3 = maybe(0)
assert(b1 == nil and b2 == ERR_NOT_FOUND and b3 == nil)
-- 尾调用展开所有返回值
local function tail() return maybe(0) end
local t1a, t1b, t1c = tail()
assert(t1a == nil and t1b == ERR_NOT_FOUND and t1c == nil)
-- table.pack：注意**本方言 0-based**，第一个返回值在 [0]
local pk = table.pack(maybe(0))
assert(pk.n == 2 and pk[0] == nil and pk[1] == ERR_NOT_FOUND)
local pk2 = table.pack(maybe(3))
assert(pk2.n == 1 and pk2[0] == 6)
-- `or` 只取第一个值 ⇒ 失败时走默认值（脚本最常见的写法）
assert(((maybe(0) or "d")) == "d")
assert(((maybe(3) or "d")) == 6)
-- B6 丢弃全部返回值之后一切照常
maybe(0); maybe(3)
assert(maybe(3) == 6)

-- **B5 两个方向都要测**。`Result<void,E>` 成功若返回 0 个值，"成功"在条件里
-- 就是 nil ⇒ 假，于是 `if not f() then` 在成功时也进分支——能潜伏几个月、
-- 评审也看不出来的那种 bug。只测"失败时不成立"这一半，那个错误实现也能过。
local function branch(x) if maybe_void(x) then return "yes" else return "no" end end
assert(branch(1) == "yes", "Result<void> 成功时被判成失败（返回了 0 个值）")
assert(branch(0) == "no")
assert(maybe_void(1) == true)
local _, ve = maybe_void(0)
assert(ve == ERR_POOL_FULL, tostring(ve))

-- ===== C 组：身份与比较（它是强类型标量，继承全部规则）=====
assert(c1 ~= c2)
assert(c1 == ERR_NOT_FOUND)
-- 不同类型、同底层值：**必须不等**（否则类型身份就是装饰）
local _, o1 = other_fail()
assert(type(o1) == "other", type(o1))
assert(o1 ~= c1, "不同类型同底层值竟然相等：类型身份没参与相等")
-- 外部值 vs 普通数字
assert(c1 ~= 1)
-- 表键：不同类型同值是**不同键**
local tk = {}
tk[c1] = "err"
tk[o1] = "other"
assert(tk[c1] == "err" and tk[o1] == "other")
-- 传回宿主：同类型过，别的枚举必须被参数检查拦下
assert(err_code(c1) == 1)
assert(other_code(o1) == 1)
local okw, errw = pcall(err_code, o1)
assert(not okw)
assert(string.find(errw, "err expected", 0, true), errw)
assert(string.find(errw, "other", 0, true), errw)

-- ===== D 组：与错误通道的交叉 =====
-- D1 声明可失败是**正常控制流**：pcall 必须成功，且把两个返回值一起带出来
local p0, p1, p2 = pcall(maybe, 0)
assert(p0 == true, "声明可失败的函数被 pcall 当成报错了")
assert(p1 == nil and p2 == ERR_NOT_FOUND)
assert(select('#', pcall(maybe, 0)) == 3)   -- true, nil, code
-- D2 错误码不是可关的值（它没有 __close，也不该有）。
-- **先跑对照组**：`<close>` 本身必须能用。否则"错误码不能被 close"这条断言
-- 可能只是"<close> 在这个构建里根本不工作"——一次全绿的断言里最危险的就是
-- 这种（它不会变红，所以没人怀疑它）。
local closed_ok = false
do
  local c <close> = setmetatable({}, {__close = function() closed_ok = true end})
end
assert(closed_ok, "对照组不成立：<close> 本身没跑，那 D2 是空判据")
local okc, errc = pcall(function() local x <close> = c1 return 1 end)
assert(not okc, "错误码竟然可以被 <close>")
-- 文案与参考逐字同（lfunc.c:133 `variable '%s' got a non-closable value`）。
-- 官方 locals.lua:548 那一段覆盖了普通值，但**外部值**这一格只有这里有
-- （参考没有外部类型，测不到）。
assert(string.find(errc, "'x' got a non-closable value", 0, true), errc)
-- D3 经 varargs 转一手：arity 必须保住（varargs 会把值物化进变参表，
--    是"错误码被复制走"的最常见路径）
local function pass(...) return ... end
local pv, pe, px = pass(maybe(0))
assert(pv == nil and pe == ERR_NOT_FOUND and px == nil)
local pv2 = pass(maybe(3))
assert(pv2 == 6)
-- D4 抛异常（未声明）与返回失败（声明过）是两条通道
local oka, erra = pcall(boom, 6)
assert(not oka and string.find(erra, "host function", 0, true), erra)
local okb, codeb = maybe(0)
assert(okb == nil and codeb == ERR_NOT_FOUND)

-- ===== E 组：Result 带借用 / 带聚合体 =====
-- 实测过：空借用在 Lua 侧**不是 nil**（它是个正常的借用值），所以
-- `v == nil` 严格等于"失败"，这里没有歧义——我原先担心有。
local bt = transform_try(make_entity(0))
assert(type(bt) == "Transform", type(bt))
local nb, nbe = transform_try(make_entity(99999))
assert(nb == nil and nbe == ERR_NOT_FOUND)
local vg = vec3_try(1)
assert(type(vg) == "Vec3", type(vg))
local nv, nve = vec3_try(-1)
assert(nv == nil and nve == ERR_BAD_ARG)

-- 留给第七个 chunk：跨宿主调用之后，错误码还在、借用必须已过期
g_borrow = bt
g_code = c1
print("ffi_host: Result lifetimes ok")
)LUA";

// 第七个 chunk：跨帧之后。单独一个 chunk 是因为"跨帧"这个形状在同一个 chunk
// 里造不出来——必须真的回宿主一次再进来。
static const char* kResultCross = R"LUA(
-- A6 的另一半：**错误码跨帧不失效，借用跨帧必须失效**。
-- 两者都是"宿主发出去的值"，但只有借用是引用（对象由宿主拥有）。
-- 哪天有人"顺手"给强类型标量也加上 epoch，这条会当场红。
assert(type(g_code) == "err", type(g_code))
local okb, errb = pcall(pos_x, g_borrow)
assert(not okb, "借用跨帧竟然还能用")
assert(string.find(errb, "stale", 0, true), errb)
-- 表里存的键跨帧也还在（GC 已经跑过好几轮了）
assert(g_store.bykey[g_store.code] == "not_found")
print("ffi_host: Result crosses frames")
)LUA";

static const char* kHostErr = R"LUA(
-- ① 宿主抛的 C++ 异常必须变成一条**Lua 错误**，pcall 接得住。
--    没有边界那道 catch 时它直接穿到宿主，而实测 VM 会留下脏帧却"还能跑"。
local ok, err = pcall(boom, 6)
assert(not ok, "宿主异常没被 pcall 接住")
assert(string.find(err, "error in host function 'boom'", 0, true), err)
-- ② 抛出点不许分配 ⇒ 消息是注册期 intern 的固定串，**没有**位置前缀
--    （拼前缀要分配，而异常源可能就是内存不足）。位置由消息处理函数补：
--    下面 xpcall + debug.traceback 那格验的就是"位置仍然拿得到"。
--    用**精确相等**：多一个前缀就不相等，而 string.find 会放过带前缀的版本。
assert(err == "error in host function 'boom'", err)
-- ②b 位置不是没有，而是换了拿法：消息处理函数跑在抛出之后，栈还在 ⇒
--     traceback 里有宿主函数那一级。
-- 位置赋值，不用 select(2,…)：本方言的 select 是 0-based，那个取的是第三个值
local okx, traced = xpcall(boom, debug.traceback, 6)
assert(not okx)
assert(string.find(traced, "error in host function", 0, true), traced)
assert(string.find(traced, "ffi_err", 0, true), traced)

-- ③ 非 std::exception（catch(...) 那一支）也要接住，且带上函数名
local ok2, err2 = pcall(noop_boom)
assert(not ok2 and string.find(err2, "error in host function 'noop_boom'", 0, true),
       err2)

-- ④（Raise 必须原样上抛，否则脚本自己的错误消息被吞）**挪进 vm_tests**：
--    它要构造 Raise，不是窄接口能做的事。编号留空位，与负对照
--    extern-raise-converted-as-host-error 的登记一一对应。

-- ⑤ 对照组：**没声明** invalidating 的函数抛异常，借用不能失效
local b1 = body_of(make_entity(2))
b1.hp = 55
local okn = pcall(noop_boom)
assert(not okn, "格⑤ noop_boom 竟然没抛")
-- **读要包在 pcall 里**：借用若失效，`b1.hp` 自己就抛了，assert 根本拿不到
-- 条件值，报出来的是裸的 "attempt to read a stale..."，看不出是哪格判红。
local ok5, v5 = pcall(function() return b1.hp end)
assert(ok5, "格⑤ 对照组失效：没声明 invalidating 的函数抛异常，借用竟然过期了")
assert(v5 == 55, v5)

-- ⑥ 声明了的：抛异常也算毁对象，epoch 必须推进
--    （"改了一半"之后借用还指向合法内存，里面是别人的组件）
local b2 = body_of(make_entity(3))
b2.hp = 66
local oki = pcall(boom_invalidating, 0)
assert(not oki)
local oks, errs = pcall(function() return b2.hp end)
assert(not oks, "格⑥ 改一半就抛之后借用竟然还能用")
-- **精确相等**，不是 find "stale borrow"：字段路径的文案带类型名
-- （"a stale 'Body' borrow"），与参数路径的 ("got a stale borrow") 不是一个串。
-- 上一版拿参数路径的子串去匹配字段路径，匹配不到 ⇒ assert 把 errs 当消息抛出，
-- 看起来像"借用读取的错误逃出了 pcall"，其实是断言自己红了。
-- 前缀 `ffi_err:45: ` 是**位置**：字段路径的 14 条错误以前传 skip=2，落到
-- CallInfo 的 C 帧上 ⇒ 整条消息没有位置前缀（`bad argument #N to 'f'` 一直是
-- 有的，说明这是漏了不是刻意）。改成 skip=1 之后才有。写进精确相等里，
-- 这样"位置又丢了"会当场红，而不是悄悄退回旧行为。
assert(errs == "ffi_err:45: attempt to read a stale 'Body' borrow", errs)

-- ⑦ 一轮全量回收：脏帧会让 GC 沿帧把**死栈槽**当根（槽被复用时还会标到
--    半写的 Value）。asan 构建下这一步顺带是 UAF 探测器。
collectgarbage("collect")
collectgarbage("collect")

-- ⑧ 之后一切正常
assert(boom(3) == 3)
print("ffi_host: host exceptions contained")
)LUA";

// 第四个 chunk：字段访问。
static const char* kFields = R"LUA(
-- 外部类型的元表是 C++ 侧的裸指针，GC 只靠 VM 的根钩子看得见它。
-- 不标根的话：这一轮全量回收把元表收掉，后面的 `b.hp` 就找不到 __index
-- （asan 构建下是直接 UAF 报告）。所以**先收一轮再用字段**。
collectgarbage("collect")
collectgarbage("collect")

local b = body_of(make_entity(1))
assert(type(b) == "Body", type(b))

b.hp = 100
b.shots = 7
b.alive = true
b.pos = make_vec3(1, 2, 3)
assert(b.hp == 100)
assert(b.shots == 7)
assert(b.alive == true)

-- 聚合体字段读出来是**副本**
local p = b.pos
assert(type(p) == "Vec3", type(p))
assert(p.x == 1 and p.y == 2 and p.z == 3)
assert(b.pos.x == 8 - 7)          -- 嵌套读

-- 按值副本不可写（C++ 同规：get_vec3().x = 5 也编译不过）
local ok, err = pcall(function() p.x = 9 end)
assert(not ok)
assert(string.find(err, "it is a copy", 0, true), err)
-- 改了副本不影响原对象
assert(b.pos.x == 1)

-- 未知字段 = nil（与表一致，不报错）
assert(b.missing == nil)
-- 未知字段不可写（写是改宿主对象，静默新增字段等于把布局事实丢掉）
local oku, erru = pcall(function() b.nope = 1 end)
assert(not oku)
assert(string.find(erru, "undeclared field", 0, true), erru)

-- 整体写回是合法的（换整个值，不是改副本）
b.pos = make_vec3(8, 8, 8)
assert(b.pos.x == 8 and b.pos.z == 8)

-- **空借用**：宿主用 `Borrowed<T>{nullptr}` 表达"这里没有对象"。它在 Lua 侧
-- **不是 nil**（实测事实，不是疏忽：`nb ~= nil` 为真、`type(nb)` 就是那个类型
-- 名），所以脚本没有任何理由预期 `.字段` 会崩。写这一段之前它是 **SIGSEGV**，
-- 259 条负对照一条都没照到——是**写 FFI 文档**时探出来的
-- （docs/FFI-方言手册.md §6.1）。
local nb = body_of(make_entity(999))
assert(nb ~= nil, "空借用竟然等于 nil")
assert(type(nb) == "Body", type(nb))
local okn, errn = pcall(function() return nb.hp end)
assert(not okn, "空借用读字段竟然成功了")
assert(errn == "ffi_fields:50: attempt to read field 'hp' of a null 'Body' borrow (the host returned no object)", errn)
local okw, errw = pcall(function() nb.hp = 1 end)
assert(not okw, "空借用写字段竟然成功了")
assert(errw == "ffi_fields:53: attempt to write field 'hp' of a null 'Body' borrow (the host returned no object)", errw)
-- 读**未知**字段不碰基址，所以空借用也照表的样子回 nil（不是漏检：写路径
-- 先查字段表再查基址，未知字段在查基址之前就拒绝了）
assert(nb.missing == nil)
-- 空借用**当参数**传给宿主函数是宿主的契约（它自己返回过 nullptr 就知道会有），
-- 不在这里拦。类型不符仍然是类型不符。
local okp, errp = pcall(function() return entity_value(nb) end)
assert(not okp)
assert(string.find(errp, "entity expected, got Body", 0, true), errp)

-- 字段类型不符：integer 字段不收非整值浮点
local okt, errt = pcall(function() b.shots = 1.5 end)
assert(not okt)
assert(string.find(errt, "integer expected for field 'shots'", 0, true), errt)
local okb, errb = pcall(function() b.alive = 1 end)
assert(not okb)
assert(string.find(errb, "boolean expected for field 'alive'", 0, true), errb)

-- 内联缓存：同一访问点反复读/写、嵌套字段，都必须走同一条语义路径。
-- 这里不判性能（会漂），只判"缓存命中之后行为不变"。
local ic_sum = 0
for _ = 1, 2000 do ic_sum = ic_sum + b.hp end
assert(ic_sum == 2000 * 100, ic_sum)
for _ = 1, 2000 do b.hp = 100 end
assert(b.hp == 100)
local ic_nested = 0
for _ = 1, 2000 do ic_nested = ic_nested + b.pos.x end
assert(ic_nested == 2000 * 8, ic_nested)

-- 被闭包捕获的 `b` 编译成 GETTABUP/SETTABUP，不是 GETFIELD/SETFIELD。
-- 两条 opcode 都要进快路径；只测顶层 local 会让"换到函数里就掉回慢路径"
-- 这条回归完全隐形（实测 12ns → 89ns）。
local function ic_read() return b.hp end
local function ic_write(v) b.hp = v end
local ic_captured = 0
for _ = 1, 2000 do ic_captured = ic_captured + ic_read() end
assert(ic_captured == 2000 * 100, ic_captured)
for _ = 1, 2000 do ic_write(100) end
assert(b.hp == 100)

-- 同一个访问点遇到两种外部类型：单态缓存必须能重新学习，不能把
-- 上一次的 type_id/偏移套到新类型上（那会读到错误的字段）。
local function ic_get_x(v) return v.x end
local v3 = make_vec3(7, 8, 9)
assert(ic_get_x(v3) == 7)
local tr = transform_of(make_entity(5))
set_pos_x(tr, 3.5)
assert(ic_get_x(tr) == 3.5)
assert(ic_get_x(v3) == 7)

-- 缓存不能绕过脚本改过的 __index：先让缓存命中，再把它换掉。
-- 这是快路径最重要的负语义——直接按偏移读会静默跳过脚本自己的函数。
local mt = getmetatable(b)
local orig_index, orig_newindex = mt.__index, mt.__newindex
mt.__index = function(_, k) return "custom:" .. k end
assert(b.hp == "custom:hp")
mt.__index = orig_index
assert(b.hp == 100)

-- 写快路径同样不能绕过 __newindex：自定义函数不写宿主对象。
local ic_seen = nil
mt.__newindex = function(_, k, v) ic_seen = k .. "=" .. tostring(v) end
b.hp = 7
assert(ic_seen == "hp=7", ic_seen)
assert(b.hp == 100, "custom __newindex still wrote the host object")
mt.__newindex = orig_newindex
b.hp = 55
assert(b.hp == 55)

-- 缓存命中之后，借用过期仍要抛原有文案（快路径不能把 epoch 检查省掉）。
local bic = body_of(make_entity(4))
bic.hp = 66
for _ = 1, 100 do local _ = bic.hp end
assert(not pcall(boom_invalidating, 0))
local okic, erric = pcall(function() return bic.hp end)
assert(not okic, "stale borrow still read after IC hit")
assert(string.find(erric, "stale 'Body' borrow", 0, true), erric)

print("ffi_host: field access ok")
)LUA";

// 第三个 chunk：契约 B。放在最后是因为它会搬动池子，前面的断言都依赖原索引。
static const char* kContractB = R"LUA(
local t5 = transform_of(make_entity(5))
set_pos_x(t5, 11)
assert(pos_x(t5) == 11)

-- 对照组：没声明 invalidating 的函数**不能**让借用失效。
-- 少了这一条，"每次 extern 返回都推 epoch"也能骗过下面所有断言。
noop_touch()
assert(pos_x(t5) == 11)

-- 声明了的：之前发出去的借用当场作废
compact_pool(make_entity(2))
local oki, erri = pcall(pos_x, t5)
assert(not oki)
assert(string.find(erri, "stale borrow", 0, true), erri)

-- 既毁对象又返回新引用的函数：返回的那个必须当场可用
-- （这条钉住顺序：调用 → 推 epoch → 写返回值。反过来写就立刻过期）
local fresh = rebind(make_entity(1))
assert(pos_x(fresh) == 42, pos_x(fresh))
print("ffi_host: contract B enforced")
)LUA";

static const char* kStaleScript = R"LUA(
-- `saved` 是上一帧存进全局的借用句柄。宿主已经返回过一次 ⇒ epoch 已推进 ⇒
-- 解引用必须报错。**不报错就是假对照**：值可能还是对的（池子还活着），
-- 但那是已释放/已复用的引用，下一次宿主改动池子就是 UAF。
assert(type(saved) == "Transform")
local ok, err = pcall(pos_x, saved)
assert(not ok, "stale borrow must fail, got " .. tostring(ok))
assert(string.find(err, "stale borrow", 0, true), err)
-- 重新取一份就又能用（同一帧内）
local fresh = transform_of(make_entity(3))
assert(pos_x(fresh) == 5)
print("ffi_host: stale borrow rejected")
)LUA";

static int run_chunk(embed::State& st, std::string_view src,
                     std::string_view name) {
  const auto r = st.run(src, name);
  if (!r.ok) {
    std::fprintf(stderr, "ffi_host: error: %s\n", r.message.c_str());
    return 1;
  }
  return 0;
}

// ============================================================
// 每帧指令预算（ADR-0008 档位节第三件硬隔离，M7 追加项 ③）
//
// 这一族**必须从宿主侧测**：预算是宿主给的，脚本没有 API 能碰它。所以判据
// 的形状是"宿主设预算 → 跑一段脚本 → 看 Outcome 的三个字段"，而不是 Lua 里
// 写断言。每格都配一句"摘掉哪个机制这一格会怎么错"，写在格子旁边。
// ============================================================
static int g_fail = 0;
/// 判据失败**立刻退出**。这不是偷懒，是为了避开一类特定的诊断灾难：
/// budget 族里 ②⑥ 两格在机制被摘掉之后是**故意跑不完**的（死循环不再被计数
/// ⇒ 永远转圈）。若 ① 已经报红还继续往下走，就会撞进那个死循环，探针最终由
/// 30s 超时收掉 —— 于是"便宜且精确的红"被换成"昂贵且含糊的 124"。
/// 实测：`budget-trap-not-armed` 与 `budget-count-stops-after-first-insn` 从
/// 44s/124 降到 12.4s/1。**而 `budget-cleanup-uncounted` 仍然挂死**（46s/124）：
/// 它前面每一格都过，只有 ⑥ 能抓，而 ⑥ 的表现就是跑不完 —— 那是诚实的代价，
/// 不是可以修的 bug。
static void expect(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "✓" : "✗", what);
  std::fflush(stdout);
  if (ok) return;
  g_fail++;
  std::fflush(stderr);
  std::exit(1);
}

// ============================================================
// 严格全局（ADR-0011）：**embedding 与 CLI 是同一档**
//
// 这条曾经是个洞：解析器早就有 strict（`Parser::Options`），CLI 打开了、
// embed 没开，于是 `external_acceptance.sh` 那行"四件隔离——… + 严格全局"
// 只是文案（实测 `foo = 1` 在 CLI 报错、在 embed 通过）。这里把 embed 补上，
// 并把"免声明名单从当前 globals 现量推导"这条也钉住。
// ============================================================
static void check_strict(embed::State& st) {
  // 用 run_values：成功格要读返回值；错误格读 outcome.message。
  auto run = [&](std::string_view src, const char* name) {
    return st.run_values(src, name);
  };

  // ⓪ 默认档：宿主不用做任何事就是严格
  expect(st.strict(), "strict: embed 默认严格（与 CLI 同一档）");

  // ① 未声明的**读**：游戏脚本里 99% 是笔误
  const auto r1 = run("return nosuch_name", "@strict_read");
  expect(!r1.outcome.ok && r1.outcome.message.find("not declared") != std::string::npos,
         "strict: 未声明全局的读被拒");

  // ② 未声明的**写**：静默建全局是游戏脚本最难查的一类错（拼错变量名，
  //    之后每帧读到一个 nil）
  const auto r2 = run("typo_global = 1", "@strict_write");
  expect(!r2.outcome.ok && r2.outcome.message.find("not declared") != std::string::npos,
         "strict: 未声明全局的写被拒");
  const auto r3 = run("return typo_global", "@strict_after");
  expect(!r3.outcome.ok, "strict: 被拒的写没有留下全局");

  // ③ 宿主注册的 extern / 标准库 / `_G` **天然免声明**：名单是从当前 globals
  //    推导的（不是另一份手写清单，所以不会过期）
  const auto r4 = run("return add(1, 2), type(print), type(_G)", "@strict_host");
  expect(r4.outcome.ok && r4.values.size() == 3 &&
             r4.values[0].as_int().value_or(-1) == 3 &&
             r4.values[1].as_string().value_or("") == "function" &&
             r4.values[2].as_string().value_or("") == "table",
         "strict: 宿主 extern / 标准库 / _G 免声明");

  // ④ `global` 声明照常（有意为之的全局）
  const auto r5 = run("global strict_g; strict_g = 7; return strict_g",
                      "@strict_global");
  expect(r5.outcome.ok && r5.values[0].as_int().value_or(-1) == 7,
         "strict: global 声明之后可写可读");

  // ⑤ 名单是**现量**的：上一个 chunk 用 `global` 建的全局，下一个 chunk 直接读
  //    （这就是"从实际装上的全局推导"的含义，与 CLI 同一口径）
  const auto r6 = run("return strict_g", "@strict_next");
  expect(r6.outcome.ok && r6.values[0].as_int().value_or(-1) == 7,
         "strict: 名单现量推导（上一 chunk 的 global 下一个可见）");

  // ⑥ 首行 pragma：非严格宿主上 `--!strict` 收紧
  st.set_strict(false);
  const auto r7 = run("--!strict\nreturn nosuch_name", "@pragma_strict");
  expect(!r7.outcome.ok && r7.outcome.message.find("not declared") != std::string::npos,
         "strict: --!strict 在非严格宿主上收紧");
  st.set_strict(true);

  // ⑦ `--!compat` **不能**放宽宿主策略（只能收紧，否则策略由被检查方决定）
  const auto r8 = run("--!compat\nreturn nosuch_name", "@pragma_compat");
  expect(!r8.outcome.ok && r8.outcome.message.find("not declared") != std::string::npos,
         "strict: --!compat 不能放宽宿主策略");
  // ⑧ pragma 是注释，不许移动错误行号：第二行报错，0-based 是 1
  expect(r8.outcome.message.find(":1:") != std::string::npos,
         "strict: pragma 不改变错误行号（第二行仍是 1）");

  // ⑨ 关掉严格 = 参考语义（兼容老脚本）。这一档**不是安全边界**，只是
  //    给"先跑起来再逐文件收紧"留的迁移路径。
  st.set_strict(false);
  const auto r9 = run("compat_only = 3; return compat_only", "@compat");
  expect(r9.outcome.ok && r9.values[0].as_int().value_or(-1) == 3,
         "strict 关：参考宽松语义（兼容老脚本）");

  // ⑩ 再打开：刚才建出来的全局已经在名单里（现量推导的另一个后果）。
  //    **这一格是刻意的**：名单不是"本 chunk 声明过什么"，而是"globals 里现在
  //    有什么"——与 `collect_global_names` 的注释一致。
  st.set_strict(true);
  const auto r10 = run("return compat_only", "@compat_after");
  expect(r10.outcome.ok && r10.values[0].as_int().value_or(-1) == 3,
         "strict 再开：名单从当前 globals 现量推导（切档后仍可见）");
}

// ============================================================
// 受控 Lua `import(id)`（阶段 3）
//
// 判据形状：
//   * 未设置 resolver 时全局不注册 `import`；
//   * 嵌套 import 时 resolver 拿到的是**直接发起方**的 chunkname/roles；
//   * 循环依赖报完整链并清栈；失败不缓存；
//   * 子模块同受 header_policy、严格全局、缓存根槽（GC 压力不丢）约束。
// ============================================================
static std::int64_t g_import_eval_count = 0;
static std::int64_t count_import_eval() { return ++g_import_eval_count; }

static void check_module_import() {
  embed::State st;
  st.Extern("import_eval", &count_import_eval);

  // ① 默认不可见：未设 resolver 时不注册 `import`
  const auto no_resolver = st.run_values("return import", "@imp_default");
  expect(!no_resolver.outcome.ok &&
             no_resolver.outcome.message.find("not declared") !=
                 std::string::npos,
         "import: 未设置 resolver 时严格模式报未声明全局");
  st.set_strict(false);
  const auto default_nil =
      st.run_values("return rawget(_G, 'import')", "@imp_default_nil");
  st.set_strict(true);
  expect(default_nil.outcome.ok && !default_nil.values.empty() &&
             default_nil.values[0].is_nil(),
         "import: 默认不注册全局（非严格下为 nil）");

  struct Rec {
    std::string requester;
    std::vector<std::string> roles;
    std::string id;
  };
  std::vector<Rec> records;
  bool fail_flaky = true;

  st.set_header_policy([](std::string_view chunk,
                          const lua::header::Header& hdr)
                           -> std::optional<std::string> {
    // 只约束模块 chunk（模拟宿主"模块必须声明角色"的目录白名单策略）。
    if (chunk.starts_with("@mod_") && hdr.roles.empty())
      return std::string("module must declare --!role");
    return std::nullopt;
  });

  embed::ModuleResolver resolver =
      [&](const embed::ImportRequest& req)
      -> std::expected<embed::ModuleResolution, std::string> {
    records.push_back({std::string(req.requester_chunk),
                       std::vector<std::string>(req.requester_roles.begin(),
                                                req.requester_roles.end()),
                       std::string(req.module_id)});
    const std::string id(req.module_id);
    if (id == "denied")
      return std::unexpected(
          std::string("role 'app' may not import 'denied'"));
    if (id == "math")
      return embed::ResolvedLuaModule{
          "mod.math", "@mod_math", "--!role lib\nreturn import_eval()"};
    if (id == "a")
      return embed::ResolvedLuaModule{
          "mod.a", "@mod_a", "--!role app\nreturn import('b')"};
    if (id == "b")
      return embed::ResolvedLuaModule{
          "mod.b", "@mod_b", "--!role lib\nreturn import('c') + 1"};
    if (id == "c")
      return embed::ResolvedLuaModule{"mod.c", "@mod_c",
                                      "--!role leaf\nreturn 40"};
    if (id == "cyc_a")
      return embed::ResolvedLuaModule{
          "mod.cyc_a", "@mod_cyc_a", "--!role app\nreturn import('cyc_b')"};
    if (id == "cyc_b")
      return embed::ResolvedLuaModule{
          "mod.cyc_b", "@mod_cyc_b", "--!role app\nreturn import('cyc_a')"};
    if (id == "after_cycle")
      return embed::ResolvedLuaModule{
          "mod.after_cycle", "@mod_after_cycle", "--!role app\nreturn 99"};
    if (id == "badhdr")
      return embed::ResolvedLuaModule{"mod.badhdr", "@mod_badhdr",
                                      "--!rloe x\nreturn 1"};
    if (id == "noro")
      return embed::ResolvedLuaModule{
          "mod.noro", "@mod_noro",
          "global noro_ran; noro_ran = 1\nreturn 1"};
    if (id == "leak")
      return embed::ResolvedLuaModule{"mod.leak", "@mod_leak",
                                      "--!role app\nleaked_global = 1\nreturn 1"};
    if (id == "flaky") {
      const bool fail = fail_flaky;
      fail_flaky = false;
      return embed::ResolvedLuaModule{
          "mod.flaky", "@mod_flaky",
          fail ? "--!role app\nerror('first failure')"
               : "--!role app\nreturn 77"};
    }
    if (id == "tbl")
      return embed::ResolvedLuaModule{
          "mod.tbl", "@mod_tbl",
          "--!role app\nreturn { answer = 42, eval = import_eval() }"};
    if (id == "voidmod")
      return embed::ResolvedLuaModule{
          "mod.voidmod", "@mod_voidmod", "--!role app\nimport_eval()"};
    return std::unexpected(std::string("unknown module '") + id + "'");
  };
  st.set_module_resolver(resolver);

  // ② 正常导入 + 多处导入只求值一次（计数器验证）
  g_import_eval_count = 0;
  records.clear();
  const auto once = st.run_values(
      "--!role app\nlocal a = import('math')\nlocal b = import('math')\n"
      "local c = import('math')\nreturn a, b, c",
      "@imp_once");
  expect(once.outcome.ok && once.values.size() == 3 &&
             once.values[0].as_int().value_or(-1) == 1 &&
             once.values[1].as_int().value_or(-1) == 1 &&
             once.values[2].as_int().value_or(-1) == 1 &&
             g_import_eval_count == 1,
         "import: 多处导入同一 canonical_id 只求值一次");
  expect(!records.empty() && records[0].requester == "@imp_once" &&
             records[0].roles == std::vector<std::string>{"app"} &&
             records[0].id == "math",
         "import: resolver 收到发起方 chunk 与 roles");

  // ③ 多层 A -> B -> C：每层看到直接发起方的 chunk / roles
  records.clear();
  const auto nested = st.run_values(
      "--!role app\nreturn import('a')", "@imp_nested");
  expect(nested.outcome.ok && nested.values[0].as_int().value_or(-1) == 41,
         "import: 嵌套 A -> B -> C 返回 41");
  expect(records.size() == 3 && records[0].id == "a" &&
             records[0].requester == "@imp_nested" &&
             records[0].roles == std::vector<std::string>{"app"} &&
             records[1].id == "b" && records[1].requester == "@mod_a" &&
             records[1].roles == std::vector<std::string>{"app"} &&
             records[2].id == "c" && records[2].requester == "@mod_b" &&
             records[2].roles == std::vector<std::string>{"lib"},
         "import: 嵌套时 requester_chunk/roles 逐层准确传递");

  // ④ resolver 拒绝可由 pcall 捕获且原因可见
  const auto denied = st.run_values(
      "--!role app\nlocal ok, msg = pcall(import, 'denied')\nreturn ok, msg",
      "@imp_denied");
  expect(denied.outcome.ok && denied.values.size() == 2 &&
             denied.values[0].as_bool().value_or(true) == false &&
             denied.values[1].as_string().value_or("").find(
                 "role 'app' may not import 'denied'") != std::string::npos,
         "import: resolver 拒绝经 pcall 捕获且保留原因");

  // ⑤ 循环依赖报完整链，且退栈干净、失败不缓存
  const auto cycle = st.run_values(
      "--!role app\nlocal ok, msg = pcall(import, 'cyc_a')\nreturn ok, msg",
      "@imp_cycle");
  expect(cycle.outcome.ok && cycle.values.size() == 2 &&
             cycle.values[0].as_bool().value_or(true) == false &&
             cycle.values[1].as_string().value_or("").find(
                 "import cycle: mod.cyc_a -> mod.cyc_b -> mod.cyc_a") !=
                 std::string::npos,
         "import: 间接循环依赖报完整链");
  const auto after_cycle = st.run_values(
      "--!role app\nreturn import('after_cycle')", "@imp_after_cycle");
  expect(after_cycle.outcome.ok &&
             after_cycle.values[0].as_int().value_or(-1) == 99,
         "import: 循环失败后退栈干净，后续导入可继续");

  records.clear();
  const auto flaky = st.run_values(
      "--!role app\nlocal ok, msg = pcall(import, 'flaky')\n"
      "local v = import('flaky')\nreturn ok, msg, v",
      "@imp_flaky");
  expect(flaky.outcome.ok && flaky.values.size() == 3 &&
             flaky.values[0].as_bool().value_or(true) == false &&
             flaky.values[1].as_string().value_or("").find("first failure") !=
                 std::string::npos &&
             flaky.values[2].as_int().value_or(-1) == 77 &&
             records.size() == 2,
         "import: 运行期失败不写缓存（第二次可重新导入）");

  // ⑥ 子模块走 header_policy / 严格全局（与 run_impl 同一口径）
  const auto noro = st.run_values(
      "--!role app\nlocal ok, msg = pcall(import, 'noro')\n"
      "return ok, msg, rawget(_G, 'noro_ran') == nil",
      "@imp_noro");
  expect(noro.outcome.ok && noro.values.size() == 3 &&
             noro.values[0].as_bool().value_or(true) == false &&
             noro.values[1].as_string().value_or("").find(
                 "module must declare --!role") != std::string::npos &&
             noro.values[2].as_bool().value_or(false) == true,
         "import: 子模块缺角色被 header_policy 拒绝且一行未执行");

  const auto badhdr = st.run_values(
      "--!role app\nlocal ok, msg = pcall(import, 'badhdr')\nreturn ok, msg",
      "@imp_badhdr");
  expect(badhdr.outcome.ok && badhdr.values.size() == 2 &&
             badhdr.values[0].as_bool().value_or(true) == false &&
             badhdr.values[1].as_string().value_or("").find("--!rloe") !=
                 std::string::npos,
         "import: 子模块坏文件头在 AST 解析前拒绝");

  const auto leak = st.run_values(
      "--!role app\nlocal ok, msg = pcall(import, 'leak')\n"
      "return ok, msg, rawget(_G, 'leaked_global') == nil",
      "@imp_leak");
  expect(leak.outcome.ok && leak.values.size() == 3 &&
             leak.values[0].as_bool().value_or(true) == false &&
             leak.values[1].as_string().value_or("").find("not declared") !=
                 std::string::npos &&
             leak.values[2].as_bool().value_or(false) == true,
         "import: 子模块严格模式拦截隐式全局写入");

  // ⑦ 缓存值由宿主根槽锚定：GC 压力下不丢；无返回值缓存 true
  g_import_eval_count = 0;
  const auto gc_cache = st.run_values(
      "--!role app\nlocal eval\ndo local a = import('tbl') eval = a.eval end\n"
      "for i = 1, 20 do collectgarbage('collect') end\n"
      "local b = import('tbl')\nreturn eval, b.answer, b.eval",
      "@imp_gc_cache");
  expect(gc_cache.outcome.ok && gc_cache.values.size() == 3 &&
             gc_cache.values[0].as_int().value_or(-1) == 1 &&
             gc_cache.values[1].as_int().value_or(-1) == 42 &&
             gc_cache.values[2].as_int().value_or(-1) == 1 &&
             g_import_eval_count == 1,
         "import: 缓存表在 GC 压力下不丢且不重复求值");

  g_import_eval_count = 0;
  const auto voidmod = st.run_values(
      "--!role app\nlocal a = import('voidmod')\n"
      "local b = import('voidmod')\nreturn a, b",
      "@imp_voidmod");
  expect(voidmod.outcome.ok && voidmod.values.size() == 2 &&
             voidmod.values[0].as_bool().value_or(false) == true &&
             voidmod.values[1].as_bool().value_or(false) == true &&
             g_import_eval_count == 1,
         "import: 模块无返回值时缓存 true 且只求值一次");

  // ⑧ 实参约束：只接受单个非空字符串
  const auto args = st.run_values(
      "--!role app\nlocal a = {pcall(import, '')}\n"
      "local b = {pcall(import, 5)}\nlocal c = {pcall(import)}\n"
      "local d = {pcall(import, 'math', 'x')}\n"
      "return not a[0] and not b[0] and not c[0] and not d[0]",
      "@imp_args");
  expect(args.outcome.ok && args.values[0].as_bool().value_or(false),
         "import: 非字符串/空串/参数个数错直接报 Lua 错误");

  // ⑨ 清除 resolver 后恢复默认不可见
  st.set_module_resolver(embed::ModuleResolver{});
  st.set_header_policy(embed::HeaderPolicy{});
  const auto cleared =
      st.run_values("return rawget(_G, 'import')", "@imp_cleared");
  expect(cleared.outcome.ok && !cleared.values.empty() &&
             cleared.values[0].is_nil(),
         "import: 清除 resolver 后全局移除");
}

// ============================================================
// 阶段 4：受控 native shared library 加载（显式 opt-in）
//
// 判据形状：
//   · 默认关闭时 resolver 返回 ResolvedNativeModule 直接拒绝（绝不 dlopen）；
//   · 显式开启后 import 成功、导出函数只挂在 exports 表（不污染 _G）、
//     插件注册的 OwnedType 可构造/调用方法/关闭；
//   · 重复 import 命中缓存，不重复调用插件 init；
//   · ABI 版本错 / 符号缺失 / 库不存在 / init 返回 false 都干净报错；
//   · 插件 OwnedType 对象活到 State 析构，__gc 时插件 .so 必须仍加载
//     （ASan 构型下析构序错误会直接 UAF/崩溃）。
// ============================================================
#ifdef LUACPP_HAVE_TEST_NATIVE_MOD
static std::string native_plugin_path() {
  std::error_code ec;
  const std::filesystem::path exe =
      std::filesystem::canonical("/proc/self/exe", ec);
  if (!ec)
    return (exe.parent_path() / "libtest_native_mod.so").string();
  return "libtest_native_mod.so";
}

static void check_native_import() {
  const std::string plugin = native_plugin_path();
  embed::State st;

  embed::ModuleResolver resolver =
      [&](const embed::ImportRequest& req)
      -> std::expected<embed::ModuleResolution, std::string> {
    const std::string id(req.module_id);
    if (id == "native_ok")
      return embed::ResolvedNativeModule{"native.ok", plugin,
                                         "luacpp_module_init"};
    if (id == "native_bad_abi")
      return embed::ResolvedNativeModule{"native.bad_abi", plugin,
                                         "luacpp_module_init_bad_abi"};
    if (id == "native_fail")
      return embed::ResolvedNativeModule{"native.fail", plugin,
                                         "luacpp_module_init_fail"};
    if (id == "native_missing_symbol")
      return embed::ResolvedNativeModule{"native.missing_symbol", plugin,
                                         "luacpp_module_init_missing"};
    if (id == "native_missing_lib")
      return embed::ResolvedNativeModule{"native.missing_lib",
                                         plugin + ".does_not_exist",
                                         "luacpp_module_init"};
    return std::unexpected(std::string("unknown module '") + id + "'");
  };
  st.set_module_resolver(resolver);

  // ① 默认关闭：即使 resolver 给出 ResolvedNativeModule 也必须拒绝。
  const auto off = st.run_values(
      "local ok, err = pcall(import, 'native_ok')\nreturn ok, err",
      "@native_off");
  expect(off.outcome.ok && off.values.size() == 2 &&
             off.values[0].as_bool().value_or(true) == false &&
             off.values[1].as_string().value_or("").find("disabled") !=
                 std::string::npos,
         "native: 默认关闭时返回 ResolvedNativeModule 被拒");

  st.set_native_import_enabled(true);

  // ② 正常导入：导出函数只进 exports 表、OwnedType 可构造/调方法/close。
  const auto okmod = st.run_values(R"LUA(
local m = import('native_ok')
local p = m.mul(6, 7)
local o = m.new_box(10)
local tn = type(o)
o:add(5)
local v = o:get()
o:close()
local leaked = rawget(_G, 'mul') == nil and rawget(_G, 'new_box') == nil
return p, v, tn, leaked, m.init_count()
)LUA", "@native_ok");
  expect(okmod.outcome.ok && okmod.values.size() == 5 &&
             okmod.values[0].as_int().value_or(-1) == 42 &&
             okmod.values[1].as_int().value_or(-1) == 15 &&
             okmod.values[2].as_string().value_or("") == "NativeBox" &&
             okmod.values[3].as_bool().value_or(false) == true &&
             okmod.values[4].as_int().value_or(-1) == 1,
         "native: 显式开启后可 import、函数挂 exports 表、OwnedType 可用");

  // ③ 重复 import 走缓存，不重复调用 init。
  const auto again = st.run_values(
      "local a = import('native_ok')\nlocal b = import('native_ok')\n"
      "return a.init_count(), a == b, a.mul(3, 4)",
      "@native_again");
  expect(again.outcome.ok && again.values.size() == 3 &&
             again.values[0].as_int().value_or(-1) == 1 &&
             again.values[1].as_bool().value_or(false) == true &&
             again.values[2].as_int().value_or(-1) == 12,
         "native: 重复 import 命中缓存，不重复调用 init");

  // ④ 失败路径：ABI 错配 / 符号缺失 / 库不存在 / init 返回 false 均干净报错。
  auto pcall_import = [&](const char* id, const char* chunk) {
    return st.run_values(
        std::string("local ok, err = pcall(import, '") + id +
            "')\nreturn ok, err",
        chunk);
  };
  const auto bad_abi = pcall_import("native_bad_abi", "@native_bad_abi");
  expect(bad_abi.outcome.ok && bad_abi.values.size() == 2 &&
             bad_abi.values[0].as_bool().value_or(true) == false &&
             bad_abi.values[1].as_string().value_or("").find("ABI mismatch") !=
                 std::string::npos,
         "native: ABI 版本不匹配在调用 init 前干净拒绝");

  const auto missing_sym =
      pcall_import("native_missing_symbol", "@native_missing_sym");
  expect(missing_sym.outcome.ok && missing_sym.values.size() == 2 &&
             missing_sym.values[0].as_bool().value_or(true) == false &&
             missing_sym.values[1].as_string().value_or("").find(
                 "missing entry symbol") != std::string::npos,
         "native: 入口符号缺失干净报错");

  const auto missing_lib =
      pcall_import("native_missing_lib", "@native_missing_lib");
  expect(missing_lib.outcome.ok && missing_lib.values.size() == 2 &&
             missing_lib.values[0].as_bool().value_or(true) == false &&
             missing_lib.values[1].as_string().value_or("").find(
                 "cannot load native module") != std::string::npos,
         "native: .so 不存在干净报错");

  const auto init_fail = pcall_import("native_fail", "@native_fail");
  expect(init_fail.outcome.ok && init_fail.values.size() == 2 &&
             init_fail.values[0].as_bool().value_or(true) == false &&
             init_fail.values[1].as_string().value_or("").find(
                 "refused to initialize") != std::string::npos,
         "native: init 返回 false 时把 err_out 带回脚本错误");

  // 失败之后同一 State 仍可正常用缓存导入。
  const auto after_fail = st.run_values(
      "return import('native_ok').mul(2, 9)", "@native_after_fail");
  expect(after_fail.outcome.ok && after_fail.values.size() == 1 &&
             after_fail.values[0].as_int().value_or(-1) == 18,
         "native: 失败路径不破坏缓存与 VM 状态");

  // 关闭开关后即使模块已缓存也拒绝。
  st.set_native_import_enabled(false);
  const auto off_again = pcall_import("native_ok", "@native_off_again");
  expect(off_again.outcome.ok && off_again.values.size() == 2 &&
             off_again.values[0].as_bool().value_or(true) == false &&
             off_again.values[1].as_string().value_or("").find("disabled") !=
                 std::string::npos,
         "native: 关闭开关后 ResolvedNativeModule 再次被拒");
  st.set_native_import_enabled(true);

  // ⑤ ASan 析构序验收：插件 OwnedType 对象活到 State 析构，由 __gc 回收；
  //    此时 native_libs_ 必须仍持有 .so（声明顺序保证最后 dlclose）。
  {
    embed::State life;
    life.set_module_resolver(
        [&](const embed::ImportRequest& req)
        -> std::expected<embed::ModuleResolution, std::string> {
          if (req.module_id == "native_ok")
            return embed::ResolvedNativeModule{"native.life", plugin,
                                               "luacpp_module_init"};
          return std::unexpected(std::string("unknown module"));
        });
    life.set_native_import_enabled(true);
    const auto r = life.run_values(R"LUA(
global keep_native_obj
local m = import('native_ok')
keep_native_obj = m.new_box(123)
return keep_native_obj:get()
)LUA", "@native_life");
    expect(r.outcome.ok && r.values.size() == 1 &&
               r.values[0].as_int().value_or(-1) == 123,
           "native: 析构序验收对象创建成功（State 析构时由 __gc 回收）");
  }
}
#endif  // LUACPP_HAVE_TEST_NATIVE_MOD

// ============================================================
// 文件头校验策略（`--!` 指令由 lua.header 统一解析）
//
// 判据形状：坏头必须在 AST 解析前拒绝；策略放行时能看见完整 Header；策略
// 拒绝时原因进 Outcome 且正文一行都没执行。
// ============================================================
static void check_header_policy(embed::State& st) {
  int calls = 0;
  std::string seen_chunk;
  lua::header::StrictDirective seen_strict = lua::header::StrictDirective::Unspecified;
  std::vector<std::string> seen_roles;
  st.set_header_policy([&](std::string_view chunk,
                           const lua::header::Header& hdr)
                           -> std::optional<std::string> {
    ++calls;
    seen_chunk = std::string(chunk);
    seen_strict = hdr.strict;
    seen_roles = hdr.roles;
    return std::nullopt;
  });

  // ① 头语法错误先于 AST 解析：正文里故意再放一个语法错误，消息必须指向头
  const auto bad = st.run_values("--!rloe sidecar\nreturn (", "@hdr_bad");
  expect(!bad.outcome.ok &&
             bad.outcome.message.find("--!rloe") != std::string::npos &&
             bad.outcome.message.find(":0:") != std::string::npos && calls == 0,
         "header: 未知指令在 AST 解析前拒绝（0-based 行号、策略不调用）");

  // ② 放行：策略看到 chunkname 与完整 Header（strict + roles 原序）
  const auto ok = st.run_values(
      "--!strict\n--!role sidecar asset\nreturn 7", "@hdr_ok");
  expect(ok.outcome.ok && ok.values.size() == 1 &&
             ok.values[0].as_int().value_or(-1) == 7 && calls == 1 &&
             seen_chunk == "@hdr_ok" &&
             seen_strict == lua::header::StrictDirective::Strict &&
             seen_roles == std::vector<std::string>{"sidecar", "asset"},
         "header: 策略放行且收到 chunkname 与完整 Header");

  // ③ 拒绝：原因原样进 Outcome.message，正文一行都不执行（global 不得留下）
  std::string denied_chunk;
  st.set_header_policy([&](std::string_view chunk,
                           const lua::header::Header& hdr)
                           -> std::optional<std::string> {
    denied_chunk = std::string(chunk);
    if (hdr.roles.empty() || hdr.roles[0] != "sidecar")
      return std::string("missing role 'sidecar'");
    return std::nullopt;
  });
  const auto denied = st.run_values(
      "--!role data\nglobal header_ran; header_ran = 1; return 1",
      "@hdr_denied");
  expect(!denied.outcome.ok &&
             denied.outcome.message == "missing role 'sidecar'" &&
             denied_chunk == "@hdr_denied",
         "header: 策略拒绝原因原样进 Outcome.message");
  const auto after_denied = st.run_values("return header_ran",
                                          "@hdr_after_denied");
  expect(!after_denied.outcome.ok,
         "header: 被拒 chunk 一行都没执行（global 未留下）");

  // ④ 清除策略后恢复默认全放行
  st.set_header_policy(embed::HeaderPolicy{});
  const auto cleared = st.run_values("--!role anything\nreturn 3",
                                     "@hdr_cleared");
  expect(cleared.outcome.ok && cleared.values[0].as_int().value_or(-1) == 3,
         "header: 传空策略恢复默认全放行");
}

// ============================================================
// 宿主回调句柄（LuaFunction / State::call）与 extern 上下文
//
// 这一族的判据面是"宿主**在帧与帧之间**持有并调用一个 Lua 函数"：
// 它不是 run() 的另一种写法，缺了它 RGL 只能每帧拼 `on_frame()` 的源码，
// 于是每次调用都重新走 lexer/parser/AST/Proto，而且拿不到类型化实参。
//
// 每一格都标了"摘掉哪个机制这一格会怎么错"（负对照见 testconfig.toml）。
// ============================================================
static embed::State* g_reenter_state = nullptr;
static embed::LuaFunction g_reenter_fn;
static std::string g_reenter_msg;

/// 从 extern 里回调宿主入口。**必须**拿到 not-reentrant，而且外层调用要正常
/// 返回（允许它变成未定义行为不算判据）。
static std::int64_t try_reenter() {
  if (g_reenter_state == nullptr) return -1;
  const auto r = g_reenter_state->call(g_reenter_fn);
  g_reenter_msg = r.outcome.message;
  return r.outcome.ok ? 1 : 0;
}
static std::string_view reenter_msg() { return g_reenter_msg; }

/// extern 上下文：**同一个工函数、两个对象**。脚本永远看不到它。
struct Counter {
  std::int64_t n = 0;
};
static std::int64_t bump(Counter& c) { return ++c.n; }
static std::int64_t bump_by(Counter& c, std::int64_t by) {
  c.n += by;
  return c.n;
}
static std::int64_t read_counter(Counter& c) { return c.n; }
static Counter g_counter_a;
static Counter g_counter_b;

static const char* kCallHandles = R"LUA(
-- 装载期定义一个闭包：`n` 是 upvalue，三次调用必须是同一个闭包（计数器递增）。
local n = 0
local function on_frame(frame, dt)
  n = n + 1
  return n, frame, dt
end
-- 四类实参：类型与值都回到宿主侧断言，免得把方言的 `type()` 文案钉死。
local function check_types(b, i, d, s)
  return type(b) == "boolean" and b == true
     and type(i) == "number" and i == 9
     and type(d) == "number" and d == 1.5
     and type(s) == "string" and s == "hi"
end
local function ret0() end
local function ret1() return 42 end
local function ret3() return 1, "two", true end
local function boom() error("call_boom") end
local function id(x) return x end
local function reenter_probe() return try_reenter(), reenter_msg() end
return on_frame, check_types, ret0, ret1, ret3, boom, id, reenter_probe
)LUA";

static const char* kContextScript = R"LUA(
-- 两个 extern 共享 a，b 必须是另一个对象（独立性不是"两边都没坏"就能证明的）。
assert(bump_a() == 1, "bump_a 第一次")
assert(bump_a_by(4) == 5, "共享 context：bump_a_by 看到 bump_a 的 5")
assert(read_a() == 5, "read_a 也是同一个 context")
assert(bump_b() == 1, "bump_b 是另一个 context")
assert(read_b() == 1, "bump_b 的 context 不受 a 影响")
assert(read_a() == 5, "b 的操作不许串到 a")
)LUA";

/// 在 JSON 清单里找某个 extern 的片段，用来断言 arity / has_context。
static std::string contract_entry(const std::string& json,
                                  std::string_view name) {
  const std::string needle = "\"name\":\"" + std::string(name) + "\"";
  const auto at = json.find(needle);
  if (at == std::string::npos) return {};
  const auto end = json.find('}', at);
  return json.substr(at, end == std::string::npos ? std::string::npos
                                                  : end - at);
}

static void check_call(embed::State& st) {
  // ---- ① 装载期取句柄（一次），之后不再跑任何源码 ----
  auto h = st.run_values(kCallHandles, "@call_handles");
  expect(h.outcome.ok && h.values.size() == 8,
         "call: 装载期取到 8 个函数句柄");
  embed::LuaFunction onFrame = *h.values[0].as_function();
  embed::LuaFunction checkTypes = *h.values[1].as_function();
  expect(onFrame.valid(), "call: LuaFunction::valid() 对活着的句柄为真");

  // ---- ② 三个返回值 + 类型化实参 ----
  auto c1 = st.call(onFrame, std::int64_t(7), 0.5);
  expect(c1.outcome.ok && c1.values.size() == 3,
         "call: 两个类型化实参、三个返回值");
  expect(c1.values[0].as_int().value_or(-1) == 1,
         "call: upvalue 计数器第一次是 1（同一个闭包，不是重新 load）");
  expect(c1.values[1].as_int().value_or(-1) == 7, "call: int64 实参原样到达脚本");
  expect(c1.values[2].as_number().value_or(-1.0) == 0.5, "call: double 实参原样到达脚本");
  auto c2 = st.call(onFrame, std::int64_t(8), 0.25);
  expect(c2.values[0].as_int().value_or(-1) == 2, "call: 第二次调用 upvalue 递增（同一闭包）");

  // ---- ③ 句柄的根：collectgarbage 之后仍然有效 ----
  // **这一格是 `host-roots-not-marked` 变异的判据**：不标根 ⇒ 闭包被回收，
  // 下一次调用读已释放内存（asan 档必响，常规档可能只是崩/乱）。
  expect(st.run("collectgarbage('collect')", "@call_gc").ok,
         "call: 显式全量回收");
  auto c3 = st.call(onFrame, std::int64_t(9), 1.0);
  expect(c3.outcome.ok && c3.values[0].as_int().value_or(-1) == 3,
         "call: collectgarbage 之后句柄仍可调用（LuaFunction 被根住）");

  // ---- ④ 四类实参 ----
  auto t = st.call(checkTypes, true, std::int64_t(9), 1.5, "hi");
  expect(t.outcome.ok && t.values.size() == 1 && t.values[0].as_bool().value_or(false),
         "call: bool/int64/double/string 四类实参");

  // ---- ⑤ 返回值个数 0 / 1 / 多 ----
  auto r0 = st.call(*h.values[2].as_function());
  expect(r0.outcome.ok && r0.values.empty(),
         "call: 0 个返回值 ⇒ values 为空");
  auto r1 = st.call(*h.values[3].as_function());
  expect(r1.outcome.ok && r1.values.size() == 1 && r1.values[0].as_int().value_or(-1) == 42,
         "call: 1 个返回值");
  auto r3 = st.call(*h.values[4].as_function());
  expect(r3.outcome.ok && r3.values.size() == 3 &&
             r3.values[0].as_int().value_or(-1) == 1 &&
             r3.values[1].as_string().value_or("") == "two" &&
             r3.values[2].as_bool().value_or(false),
         "call: 多返回值按位置进 values（0-based）");

  // ---- ⑥ 错误：值通道 + 带位置；下一次照常 ----
  auto e = st.call(*h.values[5].as_function());
  expect(!e.outcome.ok && e.values.empty(),
         "call: error() 进 Outcome（值通道，不抛 C++ 异常）");
  // chunk 名带 `@` 时消息里会去掉那个前缀（`luaO_chunkid` 的 `@name` 形态），
  // 所以这里只钉"有源文件名 + 行号"，不钉前缀。
  expect(e.outcome.message.find("call_handles:") != std::string::npos,
         "call: 错误消息带函数源码位置");
  auto again = st.call(*h.values[3].as_function());
  expect(again.outcome.ok && again.values[0].as_int().value_or(-1) == 42,
         "call: 出错之后下一次调用照常");
  const auto quiet = st.idle();
  expect(quiet.frames == 0 && quiet.top == 0,
         "call: 出错之后回到静止态（frames=0 / top=0）");

  // ---- ⑦ 重入：从 extern 里调 call 必须被拒，外层仍正常返回 ----
  g_reenter_state = &st;
  g_reenter_fn = onFrame;
  auto rp = st.call(*h.values[7].as_function());
  expect(rp.outcome.ok && rp.values.size() == 2,
         "call: 从 extern 里调 call，外层调用正常返回");
  expect(rp.values[0].as_int().value_or(-1) == 0, "call: 重入被拒绝（不是悄悄成功）");
  expect(rp.values[1].as_string().value_or("") ==
             "State::call is not reentrant",
         "call: 重入错误消息点名 State::call");
  g_reenter_state = nullptr;

  // ---- ⑧ 同源：跨 State 的句柄/实参都是值通道错误 ----
  {
    embed::State other;
    auto ro = other.run_values("return function(x) return x end", "@other_state");
    expect(ro.outcome.ok && !ro.values.empty(),
           "call: 同一线程第二台 State 也能取句柄");
    embed::LuaFunction otherFn = *ro.values[0].as_function();
    auto bad = st.call(otherFn);
    expect(!bad.outcome.ok &&
               bad.outcome.message.find("different State") != std::string::npos,
           "call: 跨 State 的句柄是值通道错误（不是 abort）");
    auto id = *h.values[6].as_function();
    auto badArg = st.call(id, otherFn);
    expect(!badArg.outcome.ok &&
               badArg.outcome.message.find("CallArg") != std::string::npos,
           "call: 跨 State 的实参也是值通道错误");
  }

  // ---- ⑨ 生命周期：State 析构后句柄失效，调用不读悬垂 ----
  // **这一格必须是 asan 档的判据**：句柄只持有根槽的索引，State 一走，
  // 根槽跟着 VM 一起没了。判据是"消息点名 State 已销毁 + 不崩"。
  //
  // State 放在堆上再 delete（不是栈上的块作用域）：摘掉存活检查之后，
  // 读的是**已释放的堆块**——asan 有页可报，而且报的是 heap-use-after-free
  // 这个确定的种类。放在栈上时同一个 bug 可能只是读到还没被覆盖的旧字节，
  // 那会让探针看起来"过了"（git:AGENTS.md §4.2：值比对对 UAF 天生失明）。
  embed::LuaFunction stale;
  {
    auto* dying = new embed::State;
    auto rd = dying->run_values("return function() return 1 end", "@dying");
    stale = *rd.values[0].as_function();
    expect(stale.valid(), "call: 句柄在所属 State 活着时有效");
    delete dying;
  }
  expect(!stale.valid(), "call: State 析构后 LuaFunction::valid() == false");
  auto dead = st.call(stale);
  expect(!dead.outcome.ok &&
             dead.outcome.message.find("destroyed") != std::string::npos,
         "call: 对着已销毁 State 的句柄调用是值通道错误（asan 档不许有 UAF）");

  // ---- ⑩ extern 上下文：共享 / 独立 ----
  expect(run_chunk(st, kContextScript, "@context") == 0,
         "extern context: 共享 context 的两个 extern 看到同一对象");
  expect(g_counter_a.n == 5 && g_counter_b.n == 1,
         "extern context: 脚本看到的计数与宿主侧对象一致");

  // ---- ⑪ 契约清单：上下文不进脚本可见面 ----
  const std::string contract = st.dump_contract();
  const std::string entry = contract_entry(contract, "bump_a");
  expect(!entry.empty(), "extern context: 契约清单里有 bump_a");
  expect(entry.find("\"arity\":0") != std::string::npos,
         "extern context: 清单的 arity 不含上下文");
  expect(entry.find("\"has_context\":true") != std::string::npos,
         "extern context: 清单标记 has_context（脚本面与宿主面可区分）");
  const std::string plain = contract_entry(contract, "add");
  expect(plain.find("\"has_context\":false") != std::string::npos,
         "extern context: 无上下文的 extern 仍是 has_context=false");
}
/// ⑤ 的记账：`__close` 里调它，宿主数次数。**为什么不让脚本自己写全局**：
/// 读 VM 内部槽要把 `embed` 的窄接口打穿，而这份测试的存在理由之一就是
/// "宿主只用窄接口也能验到一切"。
static int g_close_count = 0;
/// `run_with` 那一格实际烧掉的指令数（0 = 计数没跑）。
static std::int64_t g_budget_used = 0;
static void note_close() { g_close_count++; }
static embed::Outcome run_with(embed::State& st, std::int64_t budget,
                               std::string_view src, const char* name) {
  st.set_budget(budget);
  const auto r = st.run(src, name);
  // **在关掉之前把消耗量抄走**：`budget_used()` 在预算关着时返回 0。
  // 这个数是"计数到底有没有在跑"的唯一直接证据——"预算没生效"在输出上与
  // "预算很大"完全一样，只判"有没有超限"永远分不开这两者。
  g_budget_used = st.budget_used();
  st.set_budget(-1);  // 关掉：别让后面别的 chunk 继承这一格的预算
  return r;
}

static void check_budget(embed::State& st) {
  // ⓪ **对照格：普通错误与语法错误也不许漏栈槽**。没有这一格，⑪ 红了分不清
  //    是"预算路径漏"还是"宿主入口本来就漏"（后者是既有 bug，与本刀无关）。
  {
    st.set_budget(-1);
    const embed::Idle q0 = st.idle();
    const auto a = st.run("local x = 1", "@bud_base");
    const embed::Idle q1 = st.idle();
    const auto b = st.run("error('boom')", "@bud_err");
    const embed::Idle q2 = st.idle();
    const auto c = st.run("((((", "@bud_syntax");
    const embed::Idle q3 = st.idle();
    (void) a; (void) b;
    expect(q1.top == q0.top && q2.top == q0.top && q3.top == q0.top,
           "⓪ 对照：成功/普通错误/语法错误都不漏栈槽");
    // 语法错误的**消息**必须带 chunk 名（`SyntaxError::message` 的完整渲染），
    // 不能只回 `body`：宿主拿不到位置就无法把错误归因到哪份配置/脚本。
    // chunkid 渲染会去掉 `@`（`@bud_syntax` → `bud_syntax`），所以查名字本体。
    expect(c.message.find("bud_syntax") != std::string::npos,
           "⓪ 对照：语法错误消息带 chunk 名");
  }
  // ① 预算够 ⇒ 正常跑完。**缺这一格，"预算一设就报错"的实现也能让后面全绿**。
  //    同时**钉住消耗量的量级**：这是"计数到底有没有在跑"的唯一直接证据。
  //    实测这份脚本 **206 条**（`for i = 1, 100 do s = s + i end`，100 次循环）。
  //    下界 50、上界 100000：变异"每帧只数到 1 条"落在 1~2，与 206 差两个数量级，
  //    而正确实现离两端都远 ⇒ 不会因为加了几条指令就脆断。
  //    （第一版把下界写成 300，是**按"100 次循环 × 每次若干条"推的**，实测 206
  //    当场判红 —— 又一次印证 git:AGENTS.md §8"期望值必须量，不能推"。）
  //    为什么必须有下界：`trace_exec` 里那个"只剩 call/ret 钩子就关 trap"的
  //    参考优化，若不同_guard 预算，会让每帧只数到 1 条 —— 表现是"预算永远
  //    用不完"，与"预算设得很大"在输出上**一模一样**。
  {
    const auto r = run_with(st, 1000000, "local s = 0 for i = 1, 100 do s = s + i end",
                            "@bud_ok");
    expect(r.ok && !r.over_budget && g_budget_used > 50 && g_budget_used < 100000,
           "① 预算够：正常跑完，且计数在跑（实测 206 条，判 50..100000）");
  }
  // ② 死循环 + 小预算 ⇒ 停。这是本机制存在的理由。
  {
    const auto r = run_with(st, 2000, "while true do end", "@bud_loop");
    expect(!r.ok && r.over_budget && r.finalizers_ran,
           "② 死循环：停下且标成 over_budget（不是脚本 bug）");
  }
  // ③ **pcall 接不住**。这条是整套设计里唯一"看起来可以省"的部分，而它省掉
  //    之后 `while true do pcall(f) end` 会变成**每次只执行一条指令的永久挂死**
  //    ——比不限预算更糟，因为它看起来像活着。
  //
  // **判据为什么是三样一起、而不是只看 over_budget**：第一次 trip 之后预算会
  // 重新充满（清理也要计费），所以就算 pcall 把错误吞掉，脚本跑一阵还会再撞、
  // 最后走 BudgetAbort 结束，`over_budget` 照样为真。只判它，这一格**两侧都绿**
  // ——一条不可能失败的检查（git:AGENTS.md §1.3）。真正分得开的是这两条：
  //   · `finalizers_ran` 必须仍为 true（= 第一次 trip 就穿出去了，不是清理烧完）
  //   · `note_close` 一次都不许被调到（= 控制流从没越过那个 pcall）
  {
    g_close_count = 0;
    const auto r = run_with(st, 2000,
        "pcall(function () while true do end end)\n"
        "note_close()",
        "@bud_pcall");
    expect(!r.ok && r.over_budget && r.finalizers_ran && g_close_count == 0,
           "③ pcall 接不住预算错误（控制流没越过它）");
  }
  // ④ **coroutine.resume 也接不住**。协程是这条逃逸最自然的入口：
  //    `coroutine.resume(loop_co)`。与 ③ 是两个不同的投递点，各自漏各自的
  //    （漏 ③ 时 ④ 照样绿，反之亦然）。判据同 ③。
  {
    g_close_count = 0;
    const auto r = run_with(st, 2000,
        "local co = coroutine.create(function () while true do end end)\n"
        "coroutine.resume(co)\n"
        "note_close()",
        "@bud_co");
    expect(!r.ok && r.over_budget && r.finalizers_ran && g_close_count == 0,
           "④ coroutine.resume 接不住（控制流没越过它）");
  }
  // ⑤ `<close>` 要跑。引擎在帧中间不能看见半关的状态——这是"超限 Raise 落在哪"
  //    这个问题为什么选普通错误展开（而不是像 yield 那样原样上抛）的全部理由。
  //    验法：`__close` 里调一个宿主 extern 记账。**不用读全局**：读 VM 内部槽
  //    要把 embed 的窄接口打穿，而这个测试的存在理由之一就是"宿主只用窄接口"。
  {
    g_close_count = 0;
    const auto r = run_with(st, 2000,
        "local x <close> = setmetatable({}, {__close = function () note_close() end})\n"
        "while true do end",
        "@bud_close");
    expect(!r.ok && r.over_budget && r.finalizers_ran && g_close_count == 1,
           "⑤ 超限时 <close> 照常跑（宿主侧数到一次）");
  }
  // ⑥ **清理自己也烧完 ⇒ 放弃剩下的 finalizer 并明说**。这条防的是"把清理
  //    写成免费指令"：`__close` 里一个死循环，要防的挂死只是换了个地方发生。
  {
    const auto r = run_with(st, 2000,
        "local x <close> = setmetatable({}, {__close = function () while true do end end})\n"
        "while true do end",
        "@bud_close_loop");
    expect(!r.ok && r.over_budget && !r.finalizers_ran,
           "⑥ 死循环的 __close：放弃清理并回报 finalizers_ran=false");
    // 摘掉"清理也计费"（展开期停止计数）之后，这一格会**挂死**而不是报错。
    // 所以它的判据不是"红"，是"不返回"——跑 negctl 时靠超时探针抓。
  }
  // ⑦ 预算是 per-VM：协程不能把它乘 N 倍。形状：先烧掉大半，再进协程接着烧，
  //    若预算是 per-thread，协程会拿到一份全新的。
  {
    const auto r = run_with(st, 4000,
        "local burn = function (n) local k = 0 while k < n do k = k + 1 end end\n"
        "burn(300)\n"
        "local co = coroutine.create(function () burn(300) end)\n"
        "coroutine.resume(co)\n"
        "burn(300)\n"
        "while true do end",
        "@bud_shared");
    expect(!r.ok && r.over_budget, "⑦ 协程不重置预算（per-VM）");
  }
  // ⑧ **debug.sethook 改不动预算**。这是"为什么不挂在计数钩子上"的判据：
  //    钩子会重置 hookcount，而预算是另一个字段。宿主面开着 debug 库，
    //    所以这一格真的能打到那条路。
  {
    const auto r = run_with(st, 2000,
        "debug.sethook(function () end, 'c', 1000000)\n"
        "while true do end",
        "@bud_sethook");
    expect(!r.ok && r.over_budget, "⑧ debug.sethook 清不掉预算");
  }
  // ⑨ 按帧 replenish：上一帧耗尽之后，宿主重新发预算，这一帧要能正常跑。
  //    `budget_tripped` 若漏到下一帧，第一格投递点就会把正常执行判成超限。
  {
    run_with(st, 500, "while true do end", "@bud_frame1");
    const auto r = run_with(st, 1000000, "local x = 1 + 1", "@bud_frame2");
    expect(r.ok && !r.over_budget, "⑨ 下一帧重新发预算之后能正常跑");
  }
  // ⑩ 预算关掉（引擎档默认）⇒ 长循环照跑。这条钉住"零成本"那一侧：
  //    没开预算时逐指令路径上不许有任何新行为。
  {
    st.set_budget(-1);
    const auto r = st.run("local k = 0 while k < 2000000 do k = k + 1 end",
                          "@bud_off");
    expect(r.ok, "⑩ 预算关着：长循环照跑");
  }
  // ⑫ **msgh 也不许跑**。`raise_budget` 走的是 `raise_plain` 那一族（不跑
  //    msgh），这一格就是那条选择的判据：msgh 是脚本给的函数
  //    （`xpcall(f, msgh)` 的第二个实参），而 trip 之后计数还在继续（清理也要
  //    计费），跑它就是**在配额之外再送它一段可无限的指令**。
  //    判据用"note_close 一次都不许被调"，比"有没有挂死"便宜得多。
  {
    g_close_count = 0;
    const auto r = run_with(st, 2000,
        "xpcall(function () while true do end end,\n"
        "       function () note_close() return 'x' end)",
        "@bud_msgh");
    expect(!r.ok && r.over_budget && g_close_count == 0,
           "⑫ 预算错误不跑脚本给的 msgh");
  }
  // ⑬ **被 yield 打断过的 xpcall，续延那条投递路也接不住**。
  //    这是 `c_xpcall_finish` 里那一格的判据：inline 路（③ 的同族）与续延路
  //    是两处代码，只补一处时另一处照样漏——而"漏"的表现是脚本越过预算继续跑。
  //    形状：xpcall 的保护范围里先 yield 出去（本帧的 C++ 栈就此解退），
  //    第二次 resume 之后才烧穿预算 ⇒ 错误只能由 CI 上的续延收尾。
  {
    g_close_count = 0;
    const auto r = run_with(st, 4000,
        "local co = coroutine.create(function ()\n"
        "  xpcall(function () coroutine.yield(1) while true do end end,\n"
        "         function (e) return e end)\n"
        "  note_close()\n"
        "end)\n"
        "coroutine.resume(co)\n"
        "coroutine.resume(co)\n"
        "note_close()",
        "@bud_xpcall_yield");
    expect(!r.ok && r.over_budget && g_close_count == 0,
           "⑬ yield 过期的 xpcall 续延也接不住");
  }
  // ⑪ 汇总用的静止态检查在 main 里（需要 before 快照）。
}

// ============================================================
// 逐库可裁剪的装配（ADR-0008 档位节第 2 条）
//
// 判据的形状是**两半都要**：
//   * 允许的必须**能用**，不只是"存在"——`assert(io ~= nil)` 用一张空表就能骗过；
//   * 禁止的必须不在。
// 只做后半，一个"什么都不开"的空 VM 也能全绿；只做前半，一个"全开"的 VM 也能
// 全绿。这一族的负对照就是分别打这两半（`libs-mask-ignored` 打后半、
// `libs-external-overpruned` 打前半）。
// ============================================================
static void check_libs_external(embed::State& st) {
  const auto r = st.run(R"LUA(
-- 允许的：存在**且能用**
assert(type(print) == "function" and type(pcall) == "function")
assert(type(select) == "function" and type(setmetatable) == "function")
assert(type(tostring) == "function" and type(next) == "function")
assert(table.concat({1, 2, 3}, ",") == "1,2,3")
assert(string.rep("ab", 2) == "abab")
assert(math.floor(2.5) == 2.0)
assert(utf8.char(65) == "A")
assert(type(coroutine.create) == "function")
-- 禁止的：四处逃逸口都不在（理由见 libs::Lib::External 的注释）
--
-- **必须用 `rawget(_G, ...)`，不能写 `io == nil`**：严格档下"不在名单里的名字"
-- 是 parse error（ADR-0011），所以 `io == nil` 连编译都过不去——这正是 strict
-- 想要的（名字不在名单里通常是笔误，而不是"我故意探测它不在"）。探测缺席的
-- 唯一合法写法是把名字当**字符串**查。
assert(rawget(_G, "io") == nil, "io 不该在外部档里")
assert(rawget(_G, "os") == nil, "os 不该在外部档里")
assert(rawget(_G, "debug") == nil, "debug 不该在外部档里")
assert(rawget(_G, "package") == nil, "package 不该在外部档里")
-- `require` 由 package 提供 ⇒ package 不在时它必须也不在。
-- **这一条单独钉**：它是"删了 package 表但留下 require"这类半吊子实现的漏点，
-- 而 require 能加载任意模块，等于把整个白名单绕过去。
assert(rawget(_G, "require") == nil, "require 不该在外部档里")
-- `Load` 位缺席时，base 里的读盘/执行入口也不许注册。
assert(rawget(_G, "dofile") == nil, "dofile 不该在外部档里")
assert(rawget(_G, "loadfile") == nil, "loadfile 不该在外部档里")
assert(rawget(_G, "load") == nil, "load 不该在外部档里")
print("libs external ok")
)LUA", "@libs_external");
  if (!r.ok) std::fprintf(stderr, "libs external: %s\n", r.message.c_str());
  expect(r.ok, "外部档：白名单库在**且能用**，四处逃逸口（含 require）都不在");

  // 严格模式下直接引用 `dofile` 必须是 parse 期的未声明全局（不只是运行时
  // 为 nil）；非严格模式则确认它们真的是 nil，而不是"看不见但存在"。
  const auto strict_load = st.run("return dofile", "@libs_external_load_strict");
  expect(!strict_load.ok,
         "外部档：严格模式下 dofile 报未声明全局（Load 位缺席）");
  st.set_strict(false);
  const auto compat_load = st.run_values(
      "return dofile == nil and loadfile == nil and load == nil",
      "@libs_external_load_compat");
  st.set_strict(true);
  expect(compat_load.outcome.ok && !compat_load.values.empty() &&
             compat_load.values[0].as_bool().value_or(false),
         "外部档：非严格模式下 dofile/loadfile/load 均为 nil");

  // 显式 `External | Load` 必须恢复这三个入口（装配位是正交的，不是硬砍）。
  embed::State with_load(
      embed::operator|(embed::external_lib(), embed::Lib::Load));
  const auto restored = with_load.run(
      "assert(type(dofile) == 'function' and type(loadfile) == 'function' "
      "and type(load) == 'function')", "@libs_external_load_restored");
  if (!restored.ok)
    std::fprintf(stderr, "libs external|load: %s\n", restored.message.c_str());
  expect(restored.ok, "外部档 | Load：可显式恢复 dofile/loadfile/load");
}

/// 引擎档的**对照**：同一批名字必须全在。没有这一格，"白名单"与"什么都没开"
/// 在外部档的断言上完全同形。
static void check_libs_all(embed::State& st) {
  const auto r = st.run(R"LUA(
assert(type(io) == "table" and type(os) == "table")
assert(type(debug) == "table" and type(package) == "table")
assert(type(require) == "function")
assert(table.concat({1, 2, 3}, ",") == "1,2,3")
print("libs all ok")
)LUA", "@libs_all");
  if (!r.ok) std::fprintf(stderr, "libs all: %s\n", r.message.c_str());
  expect(r.ok, "引擎档对照：io/os/debug/package/require 全在");
}

static bool read_file(const char* path, std::string& out) {
  std::FILE* f = std::fopen(path, "rb");
  if (f == nullptr) {
    std::fprintf(stderr, "ffi_host: 打不开 %s\n", path);
    return false;
  }
  char buf[4096];
  for (std::size_t n = std::fread(buf, 1, sizeof buf, f); n;
       n = std::fread(buf, 1, sizeof buf, f))
    out.append(buf, n);
  std::fclose(f);
  return true;
}

/// 读一个文件并跑它。`--run` 用。
static int run_file(embed::State& st, const char* path) {
  std::string src;
  if (!read_file(path, src)) return 1;
  const embed::Outcome o = st.run(src, std::string("@") + path);
  if (!o.ok) {
    std::fprintf(stderr, "ffi_host: %s\n", o.message.c_str());
    return 1;
  }
  return 0;
}

/// **M7 验收项**：外部样例脚本在**四件硬隔离同时在场**下跑通
/// （ADR-0008 档位节：白名单库 / 严格全局 / 内存上限 / 每帧指令预算）。
///
/// 四件里前两件由装配方式决定（`Lib::External` + 解析器默认严格档），后两件是
/// 宿主给的配额。**配额值不写死**，而是先量一遍再乘二：
///   ① 无帽 + 超大预算跑一遍 ⇒ 拿到这份脚本的真实用量 `used` 与指令数 `ins`；
///   ② 设 `2×used` / `2×ins` 再跑一遍 ⇒ 必须在配额之内跑通。
/// 写死的道理在这里尤其站不住：脚本会长、库会长、基线会涨，而**一个宽到测不出
/// 东西的帽与一个没有帽，在输出上完全一样**（git:AGENTS.md §4 记过三次腐化）。
static int run_external_acceptance(embed::State& st, const char* path) {
  // **这行文案必须机器可验**：它写着"严格全局"，而 embed 曾经根本没开
  // （2026-11-17 实测 `foo = 1` 在 CLI 报错、在 embed 通过）。现在默认档就是
  // 严格，这里再断言一次，防止哪天有人"顺手"把默认改回宽松而文案照旧。
  if (!st.strict()) {
    std::fprintf(stderr,
                 "ffi_host: 外部档必须是严格全局（ADR-0011），当前是宽松档\n");
    return 1;
  }
  std::string src;
  if (!read_file(path, src)) return 1;
  const std::string name = std::string("@") + path;
  // ① 量。预算给一个**测不出上限**的值（它只用来数，不用来限）。
  st.set_memory_limit(0);
  st.set_budget(std::int64_t{1} << 40);
  const auto probe = st.run(src, name);
  const std::size_t used = st.memory_used();
  const std::int64_t ins = st.budget_used();
  st.set_budget(-1);
  if (!probe.ok) {
    std::fprintf(stderr, "ffi_host: 量基线那一遍就失败了：%s\n",
                 probe.message.c_str());
    return 1;
  }
  // ② 四件同时在场再跑一遍。
  const std::size_t cap = used * 2;
  const std::int64_t budget = ins * 2;
  st.set_memory_limit(cap);
  st.set_budget(budget);
  const auto r = st.run(src, name);
  st.set_budget(-1);
  const bool under = st.memory_used() <= st.memory_limit();
  st.set_memory_limit(0);
  std::fprintf(stderr,
               "ffi_host: 四件隔离——白名单库 + 严格全局 + 帽 %zuB（实测用量 "
               "%zuB）+ 预算 %lld 条指令（实测 %lld 条）\n",
               cap, used, static_cast<long long>(budget),
               static_cast<long long>(ins));
  if (!r.ok) {
    std::fprintf(stderr, "ffi_host: 四件隔离下跑不通：%s\n", r.message.c_str());
    return 1;
  }
  if (!under) {
    std::fprintf(stderr, "ffi_host: 用量越过了帽（%zu > %zu）\n",
                 st.memory_used(), cap);
    return 1;
  }
  std::printf("libs external ok\n");
  return 0;
}

// ============================================================
// 堆上限（ADR-0008 档位节第四件硬隔离：宿主可设的内存上限）
//
// 判据从宿主侧打：帽是宿主给的，脚本没有 API 能碰它。
// **三件必须同时成立**才算这条机制不是装饰：
//   ① 帽够时照常跑（不然"设帽就报错"也能过其余格）；
//   ② 帽紧时**停下**且报 over_memory（不是崩、不是挂着）；
//   ③ 帽紧到"要回收才够"时**真的走了紧急回收重试**（gc_retry_count 涨）。
// 缺 ③ 的话，"一超就报错"的实现能让 ①② 全绿，而它把本可以成功的分配判死。
// ============================================================
static void check_memory(embed::State& st) {
  st.set_memory_limit(0);
  const std::size_t base = st.memory_used();
  const embed::Idle before = st.idle();

  // ① 帽关着 ⇒ 大分配照常
  {
    const auto r = st.run(
        "local t = {} for i = 1, 200000 do t[i] = i end return #t",
        "@mem_off");
    expect(r.ok && !r.over_memory, "① 帽关着：大分配照常");
  }
  // ② 帽够 ⇒ 正常跑，且用量确实在帽下
  {
    st.set_memory_limit(base + 64u * 1024u * 1024u);
    const auto r = st.run(
        "local t = {} for i = 1, 100000 do t[i] = i end return #t",
        "@mem_ok");
    const bool under = st.memory_used() <= st.memory_limit();
    st.set_memory_limit(0);
    expect(r.ok && !r.over_memory && under,
           "② 帽够：正常跑完，且用量没超过帽");
  }
  // ③ 帽紧 + 无界增长 ⇒ 停下、报 over_memory、回到静止态、用量不越帽
  {
    st.set_memory_limit(base + 256u * 1024u);
    // **有界**分配（50 万项 ≈ 8MB）：帽被摘掉时这一格只是"成功"，不会把机器
    // 吃掉——负对照必须便宜，"变异之后机器 OOM"不是可接受的代价。
    const auto r = st.run(
        "local t = {} for i = 1, 500000 do t[i] = i end return #t",
        "@mem_grow");
    const bool under = st.memory_used() <= st.memory_limit();
    const embed::Idle q = st.idle();
    st.set_memory_limit(0);
    // 静止态跟**入口**比，不跟 0 比：宿主可能在一次 run 之前就有对象在栈上
    // （引擎把句柄压进去再跑脚本），钉死 0 会把那种正常用法判成脏帧。
    expect(!r.ok && r.over_memory && under && q.frames == before.frames &&
               q.top == before.top,
           "③ 帽紧：停下并报 over_memory，用量没越帽，静止态干净");
  }
  // ④ ③ 之后把帽放开 ⇒ 同一台 VM 还能正常用（清理有没有做干净）
  {
    st.set_memory_limit(0);
    const auto r = st.run("local x = 0 for i = 1, 1000 do x = x + i end return x",
                          "@mem_after");
    expect(r.ok && st.memory_used() < base + 8u * 1024u * 1024u,
           "④ 上限失败之后 VM 还能用（没留下泄漏）");
  }
  // ⑤ **OOM 可以被 pcall 接住**（参考语义），且接住之后 VM 仍然可用。
  //    与指令预算刻意不同：预算接住 = 永久挂死，内存接住只是"每次分配都失败"，
  //    内存本身仍然有界。这条是"两件为什么要分开设计"的判据。
  {
    st.set_memory_limit(base + 256u * 1024u);
    const auto r = st.run(
        "local ok = pcall(function ()\n"
        "  local t = {} for i = 1, 500000 do t[i] = i end return #t\n"
        "end)\n"
        "if ok then error('OOM 不该被当成成功') end\n"
        "return 1",
        "@mem_pcall");
    st.set_memory_limit(0);
    expect(r.ok, "⑤ OOM 能被 pcall 接住（与指令预算刻意不同），之后仍可用");
  }
  // ⑥ **帽紧但活着**：必须观察到"紧急回收救回了一次分配"。
  //    帽**不能写死**，也不能照基线按比例铺——脚本要的内存与基线不是一个量级
  //    （实测：基线 60KB，这份脚本要 ~320KB，所以 `base + base/2` 六档全太紧，
  //    第一版就是这么判红的）。照 `memcap.py` 的办法：先**二分出**"这份脚本
  //    能跑完的最小帽"，再在它附近密扫——重试只发生在那个窗口里。
  {
    const char* kChurn =
        "local function churn()\n"
        "  local t = {}\n"
        "  for i = 1, 20000 do t[i] = i end\n"
        "  return #t\n"
        "end\n"
        "local a = churn()\n"
        "local b = churn()\n"     // 第一次的表此时已不可达：帽紧就得先回收
        "local c = churn()\n"
        "return a + b + c";
    auto passes_at = [&](std::size_t cap) {
      st.set_memory_limit(cap);
      const auto r = st.run(kChurn, "@mem_churn");
      st.set_memory_limit(0);
      return r.ok;
    };
    // 二分：lo 一定不过，hi 一定能过
    std::size_t lo = 1, hi = base;
    while (!passes_at(hi)) {
      lo = hi;
      hi += hi / 2 + 4096;
      if (hi > (std::size_t{1} << 30)) break;
    }
    while (lo + 1 < hi) {
      const std::size_t mid = lo + (hi - lo) / 2;
      if (passes_at(mid)) hi = mid; else lo = mid;
    }
    // hi = 能跑完的最小帽。**重试窗口就在它附近**：再宽松一点就不用回收了，
    // 再紧一点就跑不完。密扫这一段（步长按现量的 hi 算，不写死）。
    const std::size_t before = st.gc_retry_count();
    bool saw = false;
    std::size_t hit = 0;
    const std::size_t step = hi / 400 ? hi / 400 : 256;
    for (std::size_t k = 0; k < 60 && !saw; k++) {
      const std::size_t cap = hi + k * step;
      st.set_memory_limit(cap);
      const auto r = st.run(kChurn, "@mem_churn");
      st.set_memory_limit(0);
      if (!r.ok) continue;
      if (st.gc_retry_count() > before) { saw = true; hit = cap; }
    }
    expect(saw, "⑥ 帽紧到要回收才够时，真的走了紧急回收重试（不是一超就报错）");
    if (saw)
      std::fprintf(stderr,
                   "ffi_host: ⑥ 最小可跑帽=%zu，在 %zu 处观察到重试（基线 %zu）\n",
                   hi, hit, base);
  }
  // ⑦ **帽设得低于当前用量**：宿主的错误配置，必须干净地报 not enough memory，
  //    不是崩溃、不是死循环。这条防的是"上限只在增长时检查，于是设低了就
  //    卡在半死状态"。
  {
    st.set_memory_limit(base / 2);
    const auto r = st.run("local t = {} for i = 1, 100 do t[i] = i end",
                          "@mem_toolow");
    st.set_memory_limit(0);
    expect(!r.ok && r.over_memory, "⑦ 帽低于当前用量：干净报错，不崩");
  }
  st.set_memory_limit(0);
}

int main(int argc, char** argv) {
  // **先解析 `--libs=` 再构造 State**：库的装配发生在构造函数里，之后改不了。
  // 这也正是"档位是装配参数、不是运行期开关"的体现——一个已经跑起来的 VM
  // 不该能把 io 库变没（那会让刚写好的句柄悬空）。
  embed::Lib which = embed::Lib::All;
  bool external = false;
  std::size_t mem_limit = 0;
  for (int i = 1; i < argc; i++) {
    const std::string_view a(argv[i]);
    if (a == "--libs=external") {
      which = embed::external_lib();
      external = true;
    } else if (a == "--libs=all") {
      which = embed::Lib::All;
      external = false;
    } else if (a.starts_with("--mem=")) {
      // 堆上限（字节）。**外部档的验收就靠它**：四件隔离要同时在场才算数。
      mem_limit = static_cast<std::size_t>(
          std::strtoull(std::string(a.substr(6)).c_str(), nullptr, 10));
    }
  }
  embed::State st(which);   // 装配 + 选定档位的标准库都在里面
  if (mem_limit != 0) st.set_memory_limit(mem_limit);

  st.Scalar<Entity>("entity");   // 类型必须在用到它之前注册
  st.Extern("make_entity", &make_entity);
  st.Extern("entity_value", &entity_value);
  st.Extern("same_entity", &same_entity);
  st.Extern("next_entity", &next_entity);
  st.Borrowable<Transform>("Transform").Field<&Transform::x>();
  st.Extern("transform_of", &transform_of);
  st.Extern("pos_x", &pos_x);
  st.Extern("set_pos_x", &set_pos_x);
  st.Extern("compact_pool", &compact_pool, {.invalidates_borrows = true});
  st.Extern("rebind", &rebind, {.invalidates_borrows = true});
  st.Extern("noop_touch", &noop_touch);
  // 带上下文的重载（docs/规范-宿主回调与extern上下文.md §4）：脚本看到 `bump_a()`，宿主拿到 `Counter&`。
  // 两个 extern 共享 a、b 是另一个对象——判据在 check_call 的 ⑩。
  st.Extern("bump_a", g_counter_a, &bump);
  st.Extern("bump_a_by", g_counter_a, &bump_by);
  st.Extern("read_a", g_counter_a, &read_counter);
  st.Extern("bump_b", g_counter_b, &bump);
  st.Extern("read_b", g_counter_b, &read_counter);
  // 重入判据的探针：extern 里回调宿主入口（check_call 的 ⑦）。
  st.Extern("try_reenter", &try_reenter);
  st.Extern("reenter_msg", &reenter_msg);
  st.Extern("note_close", &note_close);  // 预算判据 ⑤ 的记账
  st.Extern("boom", &boom);
  st.Extern("boom_invalidating", &boom_invalidating,
            {.invalidates_borrows = true});
  st.Extern("noop_boom", &noop_boom);
  // 顺序承重：Body 的 pos 字段类型是 Vec3，注册 Body 时 Vec3 必须已经注册
  // （否则 registered_id 当场炸——这是刻意的，静默当成未知类型等于
  // `b.pos` 返回一个没有身份的值）。
  st.Aggregate<Vec3>("Vec3")
      .Field<&Vec3::x>()
      .Field<&Vec3::y>()
      .Field<&Vec3::z>();
  st.Borrowable<Body>("Body")
      .Field<&Body::pos>()
      .Field<&Body::hp>()
      .Field<&Body::shots>()
      .Field<&Body::alive>();
  st.Method<&Body::hp_plus>("Body", "hp_plus");
  st.Extern("body_of", &body_of);
  st.Extern("make_vec3", &make_vec3);
  st.Extern("vec3_len2", &vec3_len2);
  st.Extern("vec3_scale", &vec3_scale);
  st.Scalar<Tag>("tag");
  st.Extern("make_tag", &make_tag);
  st.Extern("tag_value", &tag_value);
  st.OwnedType<Widget>("Widget");
  st.Extern("widget", &widget_new);
  st.Extern("widget_destroyed", &widget_destroyed);
  st.Method<&Widget::inc>("Widget", "inc");
  st.Method<&Widget::get>("Widget", "get");
  st.Close<Widget>("Widget");
  st.Extern("add", &add);
  st.Extern("scale", &scale);
  st.Extern("is_positive", &is_positive);
  st.Extern("flip", &flip);
  st.Extern("slen", &slen);
  st.Extern("greet", &greet);
  st.Extern("poke", &poke);
  st.Scalar<Err>("err");
  st.Scalar<Other>("other");
  st.Extern("maybe", &maybe);
  st.Extern("nf1", &nf1);
  st.Extern("nf2", &nf2);
  st.Extern("fail_with", &fail_with);
  st.Extern("other_fail", &other_fail);
  st.Extern("maybe_void", &maybe_void);
  st.Extern("vec3_try", &vec3_try);
  st.Extern("transform_try", &transform_try);
  st.Extern("err_code", &err_code);
  st.Extern("other_code", &other_code);
  st.Extern("err_at", &err_at);
  st.Extern("other_at", &other_at);

  // `--dump-contract`：把注册表打成 JSON 就走人。**注册表就是唯一真相源**，
  // 所以清单必须由注册它的这个进程当场生成，而不是由工具去 grep 源码数
  // `Extern(` 有几处——后者是一份会漂移的手抄名单（git:AGENTS.md §4）。
  // 消费方：`tools/fficontract.py`（校验清单 + 扫脚本调用点）。
  //
  // `--run FILE`：跑一份**外部**脚本。M7 的验收项写的是"外部样例脚本跑通"，
  // 而 ffi_host 其余的块都是内联字符串——内联样例证明不了"仓库外的文件在窄
  // 接口下够用"这件事。
  for (int i = 1; i < argc; i++) {
    const std::string_view arg(argv[i]);
    if (arg == "--dump-contract") {
      std::fputs(st.dump_contract().c_str(), stdout);
      std::fputc('\n', stdout);
      return 0;
    }
    if (arg == "--run" && i + 1 < argc) {
      const char* path = argv[++i];
      // **顺序承重**：先验白名单，再跑脚本。反过来就变成"脚本跑通了，而 io
      // 也还在"——那句话说明不了外部档的任何事。
      if (external) {
        check_libs_external(st);
        // 外部档的 `--run` 就是 M7 的验收：四件隔离同时在场。
        return run_external_acceptance(st, path);
      }
      return run_file(st, path);
    }
  }

  if (external) {
    // 外部档的独立入口（不带 --run）：只验白名单本身。
    check_libs_external(st);
    return g_fail == 0 ? 0 : 1;
  }

  // 引擎档的对照格。**必须与外部档那格成对**：只验"禁止的不在"，一个"什么都没
  // 开"的空 VM 也全绿；只验"允许的在"，一个"全开"的 VM 也全绿。
  check_libs_all(st);
  //
  // **外部档仍然用独立进程验**。历史上这里是因为 `state::current_vm` 线程局
  // 单例（同进程第二台 State 会把第一台顶掉）；2026-11-08 已改为 Collector 显式
  // ctx，同线程多台 State 由 `spikes/m7/multivm_host.cpp` + negctl `vm-ctx-not-set`
  // 守住。但外部档的验收本身是"另一套装配 + 另一批库 + 环境/CLI 参数"，独立进程
  // 的隔离更接近真实外部用户，也顺带保住"判据必须真的有人跑它"——第一版把判据挂
  // 在命令行开关上，而探针跑的是无参 `ffi_host`，于是那格**没有任何网会跑**。

  if (run_chunk(st, kScript, "@ffi_host") != 0) return 1;
  // 第二个 chunk = "下一帧"。宿主返回过一次之后，上一帧存下来的借用句柄
  // 必须已经过期（epoch 推进）。这是借用 epoch 唯一能被验到的形状——同一个
  // chunk 里造不出"回到宿主再进来"。
  if (run_chunk(st, kStaleScript, "@ffi_stale") != 0) return 1;
  if (run_chunk(st, kFields, "@ffi_fields") != 0) return 1;
  if (run_chunk(st, kContractB, "@ffi_contract_b") != 0) return 1;

  // 第五个 chunk + **必须回到静止态**。这条判据直接钉在被修的东西上：实测没有
  // 边界 catch 时，宿主异常穿过 VM 之后调用帧从 0 涨到 3、栈顶不回零，而
  // **下一个 chunk 照样能跑**（脏帧的代价是延迟发作的：错误位置、GC 标根、
  // `<close>` 不跑）。所以"没崩"不是判据，"回到静止值"才是。
  if (run_chunk(st, kResult, "@ffi_result") != 0) return 1;
  if (run_chunk(st, kResultCross, "@ffi_result_x") != 0) return 1;

  const embed::Idle before = st.idle();
  // **这里必须自己接住逃逸的异常**，否则摘掉边界之后进程直接 std::terminate：
  // 探针照样变红，但红的理由是"没人接异常"，而不是登记的那条"留下脏帧"。
  // 本仓的规矩是"抓到了"还要"按登记的道理抓到"（git:AGENTS.md §5）。接住之后先查
  // 帧表与栈顶，让脏帧的证据先打出来，再报逃逸。
  bool escaped = false;
  int rc = 0;
  try {
    rc = run_chunk(st, kHostErr, "@ffi_err");
  } catch (const std::exception& e) {
    escaped = true;
    std::fprintf(stderr, "ffi_host: 宿主异常穿到了宿主侧：%s\n", e.what());
  } catch (...) {
    escaped = true;
    std::fprintf(stderr, "ffi_host: 宿主异常穿到了宿主侧（非 std::exception）\n");
  }
  const embed::Idle after = st.idle();
  if (after.frames != before.frames) {
    std::fprintf(stderr, "ffi_host: 宿主异常之后调用帧没清空：%zu → %zu\n",
                 before.frames, after.frames);
    return 1;
  }
  if (after.top != before.top) {
    std::fprintf(stderr, "ffi_host: 宿主异常之后栈顶没收回：%d → %d\n",
                 before.top, after.top);
    return 1;
  }
  if (escaped) return 1;  // 静止态没变却逃逸了：边界没接住，也是红
  if (rc != 0) return 1;

  // ---- 严格全局（ADR-0011）：embedding 与 CLI 同一档 ----
  check_strict(st);
  // ---- 文件头校验策略 ----
  check_header_policy(st);
  // ---- 受控 Lua import(id) ----
  check_module_import();
#ifdef LUACPP_HAVE_TEST_NATIVE_MOD
  // ---- 阶段 4：受控 native shared library 加载 ----
  check_native_import();
#endif
  // ---- 每帧指令预算（ADR-0008 第三件硬隔离）----
  check_budget(st);
  // ---- 宿主回调句柄 + extern 上下文（docs/规范-宿主回调与extern上下文.md）----
  check_call(st);
  // ---- 堆上限（ADR-0008 第四件硬隔离）----
  check_memory(st);
  // **超限之后必须回到静止态**。这是"退出后引擎状态谁收拾"的判据：宿主下一帧
  // 还要进同一个 State，脏帧的代价是延迟发作的（错误位置指错函数、GC 把死栈
  // 槽当根）。摘掉 `State::run` 里 BudgetAbort 那段清理，这一格会红——
  // 而且**前十格全绿**，因为"下一个 chunk 照样能跑"。
  const embed::Idle quiet = st.idle();
  expect(quiet.frames == before.frames && quiet.top == before.top,
         "⑪ 超限之后宿主侧回到静止态（帧数与栈顶都收回）");
  if (g_fail != 0) {
    std::fprintf(stderr, "ffi_host: 指令预算判据 %d 格失败\n", g_fail);
    return 1;
  }
  std::printf("ffi_host: instruction budget ok\n");
  return 0;
}
